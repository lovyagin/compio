#include "bench_internal.hpp"

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>

#include "compio/btree.hpp"
#include "compio/compio_file.hpp"
#include "compio/file.hpp"
#include "compio/tree_types.hpp"

#define BENCH_COMPIO_FILENAME "bench"

struct compio_state {
    compio_archive *archive = nullptr;
    compio_file *file = nullptr;
    std::string path;
};

/**
 * Expand the flat benchmark configuration into compio's native structure.
 * Starting from library defaults keeps newly added compio fields safe when the
 * benchmark config was created by an older caller.
 */
static void compio_native_config(const bench_engine_config *config,
                                 compio_config *native) {
    compio_build_default_config(native);
    if (config == nullptr) {
        return;
    }
    const bench_compio_config &c = config->config.compio;

    /* Compression group. */
    native->compressor = c.compressor;
    native->compression_threads = c.compression_threads;

    /* Allocation group. */
    native->allocation_strategy = c.allocation_strategy;
    native->fill_holes_with_zeros = c.fill_holes_with_zeros;
    native->fragmentation_threshold = c.fragmentation_threshold;
    native->max_files = c.max_files;

    /* Batch group: sequential writes grouped into one WAL transaction; 0
     * disables it. Automatic batches do not publish the header; without WAL
     * batching has no durability effect. */
    native->auto_batch_size = c.auto_batch_size;

    /* Integrity group. */
    native->checksum_type = c.checksum_type;

    /* B-tree and block layout group. */
    native->b_tree_degree = c.b_tree_degree;
    native->block_size = c.block_size;
    native->block_size__minimum = c.block_size__minimum;
    native->block_size__maximum = c.block_size__maximum;

    /* Cache group. */
    native->cache_size__nodes = c.cache_size__nodes;
    native->cache_size__blocks = c.cache_size__blocks;

    /* WAL group. The switch comes first; the rest applies only when WAL is on. */
    native->enable_wal = c.enable_wal;
    native->wal_max_size_bytes = c.wal_max_size_bytes;
    native->wal_sync_mode = c.wal_sync_mode;
}

/**
 * Native compio engine.
 *
 * compio exposes logical sizes and allocator fragmentation publicly, but not a
 * ready-made "compressed payload vs metadata" split. The state function below
 * walks the benchmark file's B-tree entries and reads only the fixed block
 * headers (not the compressed payload) to sum payload bytes. Metadata is then
 * estimated as file size - payload - allocator free space. That remainder
 * contains headers, index nodes, allocator state and block headers.
 */
static int compio_seek_to(compio_file *file, uint64_t position) {
    return compio_seek(file, position, COMPIO_SEEK_SET) == COMPIO_SUCCESS
               ? BENCH_OK
               : BENCH_IO_ERROR;
}

static void compio_close_state(compio_state *state) {
    if (state == nullptr) {
        return;
    }
    if (state->file != nullptr) {
        compio_close_file(state->file);
        state->file = nullptr;
    }
    if (state->archive != nullptr) {
        compio_close_archive(state->archive);
        state->archive = nullptr;
    }
    delete state;
}

static void *compio_open_state(const char *path,
                               const bench_engine_config *config,
                               const char *mode) {
    compio_config native;
    compio_native_config(config, &native);
    compio_archive *archive = compio_open_archive(path, mode, &native);
    if (archive == nullptr) {
        return nullptr;
    }

    compio_file *file = compio_open_file(BENCH_COMPIO_FILENAME, archive);
    if (file == nullptr) {
        compio_close_archive(archive);
        return nullptr;
    }

    compio_state *state = new (std::nothrow) compio_state();
    if (state == nullptr) {
        compio_close_file(file);
        compio_close_archive(archive);
        errno = ENOMEM;
        return nullptr;
    }
    state->archive = archive;
    state->file = file;
    state->path = path;
    return state;
}

static void *compio_create(const char *path,
                           const bench_engine_config *config) {
    return compio_open_state(path, config, "w+");
}

static void *compio_open(const char *path, const bench_engine_config *config) {
    return compio_open_state(path, config, "r+");
}

static void compio_close(void *engine_state) {
    compio_close_state(static_cast<compio_state *>(engine_state));
}

static int compio_rewind(void *engine_state) {
    compio_state *state = static_cast<compio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    return compio_seek(state->file, 0, COMPIO_SEEK_SET) == COMPIO_SUCCESS
               ? BENCH_OK
               : BENCH_IO_ERROR;
}

/** Read a little-endian uint64_t from a byte buffer. */
static uint64_t read_le64(const uint8_t *data) {
    uint64_t value = 0;
    for (int i = 0; i < 8; ++i) {
        value |= static_cast<uint64_t>(data[i]) << (i * 8);
    }
    return value;
}

/**
 * Sum block payload bytes by reading only the fixed header of every block that
 * belongs to the benchmark file. The on-disk layout is:
 *   signature(1), codec(4), size(8), original_size(8), src_key(16), checksums(8)
 * `size` is the compressed payload length (or the original length for stored
 * blocks). We intentionally avoid storage_block::read_from() because it loads
 * the whole payload into memory.
 */
static bool compio_scan_payload(compio_state *state, uint64_t *payload_bytes,
                                uint64_t *block_metadata_bytes) {
    *payload_bytes = 0;
    *block_metadata_bytes = 0;
    if (state->archive == nullptr || state->archive->file == nullptr ||
        state->archive->index == nullptr || state->file == nullptr) {
        return false;
    }

    const compio::tree_key key_min{state->file->hash, 0};
    const compio::tree_key key_max{state->file->hash, UINT64_MAX};
    auto blocks = state->archive->index->get_range(key_min, key_max);
    if (!blocks.has_value()) {
        return false;
    }

    FILE *file = state->archive->file;
    const off_t saved_position = ftello(file);
    if (saved_position < 0) {
        return false;
    }

    bool ok = true;
    for (const auto &entry : *blocks) {
        const uint64_t address = entry.second.addr;
        uint8_t header[STORAGE_BLOCK_METASIZE];
        if (fseeko(file, static_cast<off_t>(address), SEEK_SET)) {
            ok = false;
            break;
        }
        if (std::fread(header, 1, sizeof(header), file) != sizeof(header)) {
            ok = false;
            break;
        }

        const uint8_t signature = header[0];
        if (signature != compio::storage_block::signature &&
            signature != compio::storage_block::signature_crc32c) {
            ok = false;
            break;
        }
        *payload_bytes += read_le64(header + 5);
        *block_metadata_bytes += STORAGE_BLOCK_METASIZE;
    }

    if (fseeko(file, saved_position, SEEK_SET)) {
        ok = false;
    }
    return ok;
}

static int compio_sync(void *engine_state) {
    compio_state *state = static_cast<compio_state *>(engine_state);
    if (state == nullptr || state->archive == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    compio_flush(state->archive);
    return BENCH_OK;
}

static int compio_get_state(void *engine_state, bench_engine_state *out) {
    compio_state *state = static_cast<compio_state *>(engine_state);
    if (state == nullptr || state->archive == nullptr || state->file == nullptr ||
        out == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }

    /* compio_sync() has already flushed: a second flush here would publish the space the
     * first one released and compact it outside the timed interval. */

    uint64_t archive_bytes = 0;
    uint64_t disk_bytes = 0;
    if (!bench_file_sizes(state->path.c_str(), &archive_bytes, &disk_bytes)) {
        return BENCH_IO_ERROR;
    }

    out->uncompressed_bytes = compio_get_size(state->file);
    out->archive_bytes = archive_bytes;
    out->disk_bytes = disk_bytes;
    out->cache_hit_ratio =
        state->archive->block_reader != nullptr
            ? state->archive->block_reader->get_cache_hit_probability()
            : 0.0;

    out->free_bytes = 0;
    uint64_t payload_bytes = 0;
    uint64_t block_metadata_bytes = 0;
    if (!compio_scan_payload(state, &payload_bytes, &block_metadata_bytes)) {
        /* Fallback: never fail a benchmark just because a metric scan failed. */
        out->compressed_bytes = archive_bytes;
        out->metadata_bytes = 0;
        return BENCH_OK;
    }

    compio_fragmentation_stats fragmentation{};
    const bool have_fragmentation =
        compio_get_fragmentation_stats(state->archive, &fragmentation) ==
        COMPIO_SUCCESS;

    uint64_t metadata_bytes = block_metadata_bytes;
    if (have_fragmentation) {
        out->free_bytes =
            static_cast<uint64_t>(fragmentation.total_free_bytes);
        if (archive_bytes >= payload_bytes + out->free_bytes) {
            metadata_bytes =
                archive_bytes - payload_bytes - out->free_bytes;
        }
    }

    out->compressed_bytes = payload_bytes;
    out->metadata_bytes = metadata_bytes;
    return BENCH_OK;
}

int compio_write_current(void *engine_state, uint64_t size, int64_t position,
                        void *buffer, uint64_t *processed) {
    (void)position;
    compio_state *state = static_cast<compio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (size == 0) {
        return BENCH_OK;
    }
    if (compio_write(buffer, size, state->file) != size) {
        return BENCH_IO_ERROR;
    }
    *processed = size;
    return BENCH_OK;
}
int compio_read_current(void *engine_state, uint64_t size, int64_t position,
                           void *buffer, uint64_t *processed) {
    (void)position;
    compio_state *state = static_cast<compio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (size == 0) {
        return BENCH_OK;
    }
    if (compio_read(buffer, size, state->file) != size) {
        return BENCH_IO_ERROR;
    }
    *processed = size;
    return BENCH_OK;
}
int compio_overwrite_at(void *engine_state, uint64_t size, int64_t position,
                        void *buffer, uint64_t *processed) {
    compio_state *state = static_cast<compio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (compio_seek_to(state->file, static_cast<uint64_t>(position)) !=
        BENCH_OK) {
        return BENCH_IO_ERROR;
    }
    if (size == 0) {
        return BENCH_OK;
    }
    if (compio_write(buffer, size, state->file) != size) {
        return BENCH_IO_ERROR;
    }
    *processed = size;
    return BENCH_OK;
}
int compio_read_at(void *engine_state, uint64_t size, int64_t position,
                   void *buffer, uint64_t *processed) {
    compio_state *state = static_cast<compio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (compio_seek_to(state->file, static_cast<uint64_t>(position)) !=
        BENCH_OK) {
        return BENCH_IO_ERROR;
    }
    if (size == 0) {
        return BENCH_OK;
    }
    if (compio_read(buffer, size, state->file) != size) {
        return BENCH_IO_ERROR;
    }
    *processed = size;
    return BENCH_OK;
}
int compio_insert_at(void *engine_state, uint64_t size, int64_t position,
                     void *buffer, uint64_t *processed) {
    compio_state *state = static_cast<compio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (compio_seek_to(state->file, static_cast<uint64_t>(position)) !=
        BENCH_OK) {
        return BENCH_IO_ERROR;
    }
    if (size == 0) {
        return BENCH_OK;
    }
    if (compio_insert(buffer, size, state->file) != size) {
        return BENCH_IO_ERROR;
    }
    *processed = size;
    return BENCH_OK;
}
int compio_delete_at(void *engine_state, uint64_t size, int64_t position,
                     void *buffer, uint64_t *processed) {
    (void)buffer;
    compio_state *state = static_cast<compio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (compio_seek_to(state->file, static_cast<uint64_t>(position)) !=
        BENCH_OK) {
        return BENCH_IO_ERROR;
    }
    if (size == 0) {
        return BENCH_OK;
    }
    if (compio_erase(size, state->file) != size) {
        return BENCH_IO_ERROR;
    }
    *processed = size;
    return BENCH_OK;
}

static int compio_op(void *engine_state, bench_operation operation,
                     uint64_t size, int64_t position, void *buffer,
                     uint64_t *processed) {
    switch (operation) {
    case BENCH_OP_WRITE:
        return compio_write_current(engine_state, size, position, buffer,
                                   processed);
    case BENCH_OP_READ:
        return compio_read_current(engine_state, size, position, buffer,
                                      processed);
    case BENCH_OP_OVERWRITE_AT:
        return compio_overwrite_at(engine_state, size, position, buffer,
                                   processed);
    case BENCH_OP_READ_AT:
        return compio_read_at(engine_state, size, position, buffer, processed);
    case BENCH_OP_INSERT_AT:
        return compio_insert_at(engine_state, size, position, buffer, processed);
    case BENCH_OP_DELETE_AT:
        return compio_delete_at(engine_state, size, position, buffer, processed);
    }
    return BENCH_INVALID_ARGUMENT;
}

const bench_engine_ops bench_compio_ops = {
    compio_create,
    compio_open,
    compio_close,
    compio_op,
    compio_rewind,
    compio_get_state,
    compio_sync,
};
