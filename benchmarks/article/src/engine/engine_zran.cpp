#include "bench_internal.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>

extern "C" {
#include "zran.h"
}

struct zran_state {
    std::string path;
    FILE *reader = nullptr;
    gzFile writer = nullptr;
    deflate_index *index = nullptr;
    uint64_t write_logical_bytes = 0;
    uint64_t read_cursor = 0;
    uint64_t access_point_interval = 16 * 1024;
    uint64_t bytes_since_flush = 0;
    int compression_level = -1;
    bool writing = false;
};

/**
 * gzip + zran engine.
 *
 * Writing uses zlib's gzFile interface. Every access_point_interval bytes of
 * uncompressed input we insert a Z_FULL_FLUSH so the resulting gzip stream has
 * good random-access points for zran. The index itself is not stored in the
 * archive; it is rebuilt lazily when the archive is first read.
 */
static uint64_t zran_interval(const bench_engine_config *config) {
    if (config == nullptr || config->config.zran.access_point_interval == 0) {
        return 16 * 1024;
    }
    return config->config.zran.access_point_interval;
}

static int zran_level(const bench_engine_config *config) {
    return config == nullptr ? -1 : config->config.zran.compression_level;
}

static void zran_free_index(zran_state *state) {
    if (state->index != nullptr) {
        deflate_index_free(state->index);
        state->index = nullptr;
    }
}

static zran_state *zran_new_state(const char *path,
                                  const bench_engine_config *config) {
    zran_state *state = new (std::nothrow) zran_state();
    if (state == nullptr) {
        errno = ENOMEM;
        return nullptr;
    }
    state->path = path;
    state->access_point_interval = zran_interval(config);
    state->compression_level = zran_level(config);
    return state;
}

static void *zran_create(const char *path,
                         const bench_engine_config *config) {
    zran_state *state = zran_new_state(path, config);
    if (state == nullptr) {
        return nullptr;
    }

    char mode[16];
    if (state->compression_level < 0) {
        std::snprintf(mode, sizeof(mode), "wb");
    } else {
        std::snprintf(mode, sizeof(mode), "wb%d", state->compression_level);
    }

    state->writer = gzopen(path, mode);
    if (state->writer == nullptr) {
        delete state;
        return nullptr;
    }
    state->writing = true;
    return state;
}

static void *zran_open(const char *path, const bench_engine_config *config) {
    zran_state *state = zran_new_state(path, config);
    if (state == nullptr) {
        return nullptr;
    }
    state->reader = std::fopen(path, "rb");
    if (state->reader == nullptr) {
        delete state;
        return nullptr;
    }
    return state;
}

static void zran_close(void *engine_state) {
    zran_state *state = static_cast<zran_state *>(engine_state);
    if (state == nullptr) {
        return;
    }
    zran_free_index(state);
    if (state->writer != nullptr) {
        gzclose(state->writer);
    }
    if (state->reader != nullptr) {
        std::fclose(state->reader);
    }
    delete state;
}

/**
 * Finalize a streaming writer (if needed) and build the zran index once.
 * Building scans the whole compressed stream, so it is intentionally lazy.
 */
int zran_ensure_index(zran_state *state) {
    if (state->index != nullptr) {
        return BENCH_OK;
    }

    if (state->writer != nullptr) {
        if (gzclose(state->writer) != Z_OK) {
            state->writer = nullptr;
            return BENCH_IO_ERROR;
        }
        state->writer = nullptr;
        state->writing = false;
    }
    if (state->reader == nullptr) {
        state->reader = std::fopen(state->path.c_str(), "rb");
        if (state->reader == nullptr) {
            return BENCH_IO_ERROR;
        }
    }

    deflate_index *built = nullptr;
    const off_t span = static_cast<off_t>(state->access_point_interval);
    const int points = deflate_index_build(state->reader, span, &built);
    if (points <= 0 || built == nullptr) {
        return BENCH_IO_ERROR;
    }
    state->index = built;
    return BENCH_OK;
}

static int zran_rewind(void *engine_state) {
    zran_state *state = static_cast<zran_state *>(engine_state);
    if (state == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    const int rc = zran_ensure_index(state);
    if (rc != BENCH_OK) {
        return rc;
    }
    state->read_cursor = 0;
    return BENCH_OK;
}

static int zran_get_state(void *engine_state, bench_engine_state *out) {
    zran_state *state = static_cast<zran_state *>(engine_state);
    if (state == nullptr || out == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }

    uint64_t archive_bytes = 0;
    uint64_t disk_bytes = 0;

    if (state->writing && state->writer != nullptr) {
        /* Make the gzip file reflect all data appended so far. */
        if (gzflush(state->writer, Z_FULL_FLUSH) != Z_OK) {
            return BENCH_IO_ERROR;
        }
        if (!bench_file_sizes(state->path.c_str(), &archive_bytes,
                              &disk_bytes)) {
            return BENCH_IO_ERROR;
        }
        out->uncompressed_bytes = state->write_logical_bytes;
        out->compressed_bytes = archive_bytes;
        out->metadata_bytes = 0;
        out->archive_bytes = archive_bytes;
        out->disk_bytes = disk_bytes;
        return BENCH_OK;
    }

    const int rc = zran_ensure_index(state);
    if (rc != BENCH_OK) {
        return rc;
    }
    if (!bench_file_sizes(state->path.c_str(), &archive_bytes, &disk_bytes)) {
        return BENCH_IO_ERROR;
    }
    out->uncompressed_bytes = static_cast<uint64_t>(state->index->length);
    out->compressed_bytes = archive_bytes;
    out->archive_bytes = archive_bytes;
    out->disk_bytes = disk_bytes;
    /*
     * zran's access-point index lives in RAM, not in the archive, so it is not
     * counted as on-disk metadata. This keeps compressed + metadata meaningful
     * for archive size comparisons.
     */
    out->metadata_bytes = 0;
    return BENCH_OK;
}

static int zran_write_all(gzFile writer, const void *buffer, uint64_t size) {
    const uint8_t *bytes = static_cast<const uint8_t *>(buffer);
    while (size > 0) {
        const unsigned chunk =
            size > (1U << 30) ? (1U << 30) : static_cast<unsigned>(size);
        const int written = gzwrite(writer, bytes, chunk);
        if (written <= 0 || static_cast<unsigned>(written) != chunk) {
            return BENCH_IO_ERROR;
        }
        bytes += chunk;
        size -= chunk;
    }
    return BENCH_OK;
}

int zran_write_current(void *engine_state, uint64_t size, int64_t position,
                      void *buffer, uint64_t *processed) {
    (void)position;
    zran_state *state = static_cast<zran_state *>(engine_state);
    if (state == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (!state->writing || state->writer == nullptr) {
        return BENCH_UNSUPPORTED;
    }
    if (size == 0) {
        return BENCH_OK;
    }
    const int rc = zran_write_all(state->writer, buffer, size);
    if (rc != BENCH_OK) {
        return rc;
    }
    state->write_logical_bytes += size;
    state->bytes_since_flush += size;

    /*
     * A full flush starts a fresh deflate block and gives zran a useful
     * access point. It costs some ratio, so do it only at the configured
     * interval rather than after every append.
     */
    if (state->bytes_since_flush >= state->access_point_interval) {
        if (gzflush(state->writer, Z_FULL_FLUSH) != Z_OK) {
            return BENCH_IO_ERROR;
        }
        state->bytes_since_flush = 0;
    }
    *processed = size;
    return BENCH_OK;
}
static int zran_read_at_position(zran_state *state, int64_t position,
                                 uint64_t size, void *buffer,
                                 uint64_t *processed) {
    if (state == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    const int rc = zran_ensure_index(state);
    if (rc != BENCH_OK) {
        return rc;
    }
    if (size == 0) {
        return BENCH_OK;
    }
    const ptrdiff_t got = deflate_index_extract(
        state->reader, state->index, static_cast<off_t>(position),
        static_cast<unsigned char *>(buffer), static_cast<size_t>(size));
    if (got < 0 || static_cast<uint64_t>(got) != size) {
        return BENCH_IO_ERROR;
    }
    *processed = size;
    return BENCH_OK;
}
int zran_read_current(void *engine_state, uint64_t size, int64_t position,
                      void *buffer, uint64_t *processed) {
    (void)position;
    zran_state *state = static_cast<zran_state *>(engine_state);
    const int rc = zran_read_at_position(
        state, static_cast<int64_t>(state->read_cursor), size, buffer,
        processed);
    if (rc == BENCH_OK && state != nullptr) {
        state->read_cursor += size;
    }
    return rc;
}
int zran_read_at(void *engine_state, uint64_t size, int64_t position,
                 void *buffer, uint64_t *processed) {
    return zran_read_at_position(static_cast<zran_state *>(engine_state),
                                 position, size, buffer, processed);
}

static int zran_op(void *engine_state, bench_operation operation,
                   uint64_t size, int64_t position, void *buffer,
                   uint64_t *processed) {
    switch (operation) {
    case BENCH_OP_WRITE:
        return zran_write_current(engine_state, size, position, buffer,
                                  processed);
    case BENCH_OP_READ:
        return zran_read_current(engine_state, size, position, buffer,
                                 processed);
    case BENCH_OP_READ_AT:
        return zran_read_at(engine_state, size, position, buffer, processed);
    case BENCH_OP_OVERWRITE_AT:
    case BENCH_OP_INSERT_AT:
    case BENCH_OP_DELETE_AT:
        break;
    }
    if (processed != nullptr) {
        *processed = 0;
    }
    return BENCH_UNSUPPORTED;
}


const bench_engine_ops bench_zran_ops = {
    zran_create,
    zran_open,
    zran_close,
    zran_op,
    zran_rewind,
    zran_get_state,
    nullptr,
};
