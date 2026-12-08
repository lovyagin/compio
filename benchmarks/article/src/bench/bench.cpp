#include "bench_internal.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <new>

#include <sys/stat.h>
#include <sys/types.h>

const bench_engine_ops *bench_engine_ops_for(bench_engine engine) {
    switch (engine) {
    case BENCH_ENGINE_COMPIO:
        return &bench_compio_ops;
    case BENCH_ENGINE_STDIO:
        return &bench_stdio_ops;
    case BENCH_ENGINE_ZRAN:
        return &bench_zran_ops;
    case BENCH_ENGINE_SEEKABLE_ZSTD:
        return &bench_seekable_zstd_ops;
    }
    return nullptr;
}

const char *bench_engine_name(bench_engine engine) {
    switch (engine) {
    case BENCH_ENGINE_COMPIO:
        return "compio";
    case BENCH_ENGINE_STDIO:
        return "stdio";
    case BENCH_ENGINE_ZRAN:
        return "zran";
    case BENCH_ENGINE_SEEKABLE_ZSTD:
        return "seekable-zstd";
    }
    return "?";
}

const char *bench_operation_name(bench_operation operation) {
    switch (operation) {
    case BENCH_OP_WRITE:
        return "write";
    case BENCH_OP_READ:
        return "read";
    case BENCH_OP_OVERWRITE_AT:
        return "overwrite-at";
    case BENCH_OP_READ_AT:
        return "read-at";
    case BENCH_OP_INSERT_AT:
        return "insert-at";
    case BENCH_OP_DELETE_AT:
        return "delete-at";
    case BENCH_OP_RANDOM_AT:
        return "random-at";
    }
    return "?";
}

int bench_operation_uses_data(bench_operation operation) {
    return operation == BENCH_OP_WRITE ||
           operation == BENCH_OP_OVERWRITE_AT ||
           operation == BENCH_OP_INSERT_AT ||
           operation == BENCH_OP_RANDOM_AT;
}

void bench_compio_config_default(bench_compio_config *config) {
    if (config == nullptr) {
        return;
    }
    compio_config native;
    compio_build_default_config(&native);
    config->compressor = native.compressor;
    config->compression_threads = native.compression_threads;
    config->b_tree_degree = native.b_tree_degree;
    config->block_size = native.block_size;
    config->block_size__minimum = native.block_size__minimum;
    config->block_size__maximum = native.block_size__maximum;
    config->cache_size__nodes = native.cache_size__nodes;
    config->cache_size__blocks = native.cache_size__blocks;
    config->allocation_strategy = native.allocation_strategy;
    config->fill_holes_with_zeros = native.fill_holes_with_zeros;
    config->fragmentation_threshold = native.fragmentation_threshold;
    config->max_files = native.max_files;
    config->wal_max_size_bytes = native.wal_max_size_bytes;
    config->checksum_type = native.checksum_type;
    config->wal_sync_mode = native.wal_sync_mode;
    config->auto_batch_size = native.auto_batch_size;
    config->enable_wal = native.enable_wal;
}

int bench_compio_config_set_compressor(bench_compio_config *config,
                                       compio_compression_type type,
                                       int level) {
    if (config == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    switch (type) {
    case COMPIO_COMPRESS_DUMMY:
        compio_build_dummy_compressor(&config->compressor);
        return BENCH_OK;
    case COMPIO_COMPRESS_ZLIB:
        compio_build_zlib_compressor_with_level(&config->compressor, level);
        return BENCH_OK;
    case COMPIO_COMPRESS_LZ4:
        compio_build_lz4_compressor_with_level(&config->compressor, level);
        return BENCH_OK;
    case COMPIO_COMPRESS_ZSTD:
        compio_build_zstd_compressor_with_level(&config->compressor, level);
        return BENCH_OK;
    case COMPIO_COMPRESS_BROTLI:
        compio_build_brotli_compressor_with_level(&config->compressor, level);
        return BENCH_OK;
    case COMPIO_COMPRESS_CUSTOM:
        return BENCH_UNSUPPORTED;
    }
    return BENCH_INVALID_ARGUMENT;
}

void bench_stdio_config_default(bench_stdio_config *config) {
    if (config == nullptr) {
        return;
    }
    config->reserved = 0;
}

void bench_zran_config_default(bench_zran_config *config) {
    if (config == nullptr) {
        return;
    }
    config->compression_level = -1; /* Z_DEFAULT_COMPRESSION */
    config->access_point_interval = 16 * 1024;
}

void bench_seekable_zstd_config_default(bench_seekable_zstd_config *config) {
    if (config == nullptr) {
        return;
    }
    config->compression_level = 1;
    config->checksum_flag = 0;
    config->max_frame_size = 16 * 1024;
}

void bench_engine_config_default(bench_engine engine,
                                 bench_engine_config *config) {
    if (config == nullptr) {
        return;
    }
    std::memset(config, 0, sizeof(*config));
    config->name = bench_engine_name(engine);
    config->engine = engine;
    switch (engine) {
    case BENCH_ENGINE_COMPIO:
        bench_compio_config_default(&config->config.compio);
        break;
    case BENCH_ENGINE_STDIO:
        bench_stdio_config_default(&config->config.stdio);
        break;
    case BENCH_ENGINE_ZRAN:
        bench_zran_config_default(&config->config.zran);
        break;
    case BENCH_ENGINE_SEEKABLE_ZSTD:
        bench_seekable_zstd_config_default(&config->config.seekable_zstd);
        break;
    }
}

void bench_engine_config_init(bench_engine_config *config, bench_engine engine) {
    bench_engine_config_default(engine, config);
}

static bench_archive *make_archive(const char *path, bench_engine engine,
                                   const bench_engine_config *config) {
    if (path == nullptr || path[0] == '\0') {
        errno = EINVAL;
        return nullptr;
    }
    const bench_engine_ops *ops = bench_engine_ops_for(engine);
    if (ops == nullptr) {
        errno = EINVAL;
        return nullptr;
    }

    bench_engine_config effective{};
    if (config != nullptr) {
        effective = *config;
    } else {
        bench_engine_config_default(engine, &effective);
    }

    void *engine_state = ops->create(path, &effective);
    if (engine_state == nullptr) {
        return nullptr;
    }

    try {
        bench_archive *archive = new bench_archive();
        archive->engine = engine;
        archive->path = path;
        archive->config = effective;
        archive->ops = ops;
        archive->engine_state = engine_state;
        archive->io_read_bytes = 0;
        archive->io_written_bytes = 0;
        archive->start_time = std::chrono::steady_clock::now();
        return archive;
    } catch (const std::bad_alloc &) {
        ops->close(engine_state);
        errno = ENOMEM;
        return nullptr;
    }
}

bench_archive *bench_archive_create(const char *path, bench_engine engine,
                                    const bench_engine_config *config) {
    return make_archive(path, engine, config);
}

int bench_archive_rewind(bench_archive *archive) {
    if (archive == nullptr || archive->ops == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    return archive->ops->rewind(archive->engine_state);
}

int bench_archive_reopen(bench_archive *archive) {
    if (archive == nullptr || archive->ops == nullptr ||
        archive->ops->open == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    archive->ops->close(archive->engine_state);
    archive->engine_state =
        archive->ops->open(archive->path.c_str(), &archive->config);
    if (archive->engine_state == nullptr) {
        return bench_status_from_errno();
    }
    return BENCH_OK;
}

int bench_archive_get_state(bench_archive *archive, bench_archive_state *state) {
    if (archive == nullptr || state == nullptr || archive->ops == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    std::memset(state, 0, sizeof(*state));

    /*
     * The engine's final flush is part of the measured work; metric scans are
     * not. Engines with sync() flush there and the timer is sampled before
     * get_state(); for the others it is sampled after get_state().
     */
    int rc = BENCH_OK;
    if (archive->ops->sync != nullptr) {
        rc = archive->ops->sync(archive->engine_state);
        if (rc != BENCH_OK) {
            return rc;
        }
    }
    auto now = std::chrono::steady_clock::now();
    bench_engine_state engine_state{};
    rc = archive->ops->get_state(archive->engine_state, &engine_state);
    if (rc != BENCH_OK) {
        return rc;
    }
    if (archive->ops->sync == nullptr) {
        now = std::chrono::steady_clock::now();
    }

    state->io_read_bytes = archive->io_read_bytes;
    state->io_written_bytes = archive->io_written_bytes;
    state->uncompressed_bytes = engine_state.uncompressed_bytes;
    state->compressed_bytes = engine_state.compressed_bytes;
    state->metadata_bytes = engine_state.metadata_bytes;
    state->archive_bytes = engine_state.archive_bytes;
    state->disk_bytes = engine_state.disk_bytes;
    state->free_bytes = engine_state.free_bytes;
    state->cache_hit_ratio = engine_state.cache_hit_ratio;
    state->sparse_hole_bytes =
        state->archive_bytes > state->disk_bytes
            ? state->archive_bytes - state->disk_bytes
            : 0;
    state->elapsed_seconds =
        std::chrono::duration<double>(now - archive->start_time).count();
    return BENCH_OK;
}

void bench_archive_reset_timer(bench_archive *archive) {
    if (archive != nullptr) {
        archive->start_time = std::chrono::steady_clock::now();
    }
}

int bench_op(bench_archive *archive, bench_engine engine,
             bench_operation operation, bench_data_size size,
             bench_file_position position, void *buffer) {
    if (archive == nullptr || archive->ops == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    if (engine != archive->engine) {
        return BENCH_INVALID_ARGUMENT;
    }
    if (position < 0) {
        return BENCH_INVALID_ARGUMENT;
    }
    if (size > 0 && buffer == nullptr && operation != BENCH_OP_DELETE_AT) {
        return BENCH_INVALID_ARGUMENT;
    }

    uint64_t processed = 0;
    int rc = archive->ops->op(archive->engine_state, operation, size, position,
                              buffer, &processed);
    if (rc != BENCH_OK) {
        return rc;
    }

    switch (operation) {
    case BENCH_OP_WRITE:
    case BENCH_OP_OVERWRITE_AT:
    case BENCH_OP_INSERT_AT:
    case BENCH_OP_DELETE_AT:
        archive->io_written_bytes += processed;
        break;
    case BENCH_OP_READ:
    case BENCH_OP_READ_AT:
        archive->io_read_bytes += processed;
        break;
    }
    return BENCH_OK;
}

static int remove_one(const char *path) {
    if (path == nullptr) {
        return BENCH_OK;
    }
    if (std::remove(path) == 0 || errno == ENOENT) {
        return BENCH_OK;
    }
    return bench_status_from_errno();
}

int bench_archive_delete(bench_archive *archive) {
    if (archive == nullptr) {
        return BENCH_OK;
    }

    const std::string path = archive->path;
    bench_archive_close(archive);

    int rc = remove_one(path.c_str());
    const std::string wal_path = path + ".wal";
    const int wal_rc = remove_one(wal_path.c_str());
    if (rc == BENCH_OK) {
        rc = wal_rc;
    }
    return rc;
}

int bench_archive_close(bench_archive *archive) {
    if (archive == nullptr) {
        return BENCH_OK;
    }
    if (archive->ops != nullptr && archive->engine_state != nullptr) {
        archive->ops->close(archive->engine_state);
    }
    delete archive;
    return BENCH_OK;
}

bool bench_file_sizes(const char *path, uint64_t *archive_bytes,
                      uint64_t *disk_bytes) {
    if (archive_bytes != nullptr) {
        *archive_bytes = 0;
    }
    if (disk_bytes != nullptr) {
        *disk_bytes = 0;
    }
    if (path == nullptr) {
        return false;
    }

#ifdef _WIN32
    struct _stat64 st;
    if (_stat64(path, &st)) {
        return false;
    }
    if (archive_bytes != nullptr) {
        *archive_bytes = static_cast<uint64_t>(st.st_size);
    }
    if (disk_bytes != nullptr) {
        *disk_bytes = static_cast<uint64_t>(st.st_size);
    }
#else
    struct stat st;
    if (stat(path, &st)) {
        return false;
    }
    if (archive_bytes != nullptr) {
        *archive_bytes = static_cast<uint64_t>(st.st_size);
    }
    if (disk_bytes != nullptr) {
        *disk_bytes = static_cast<uint64_t>(st.st_blocks) * 512ULL;
    }
#endif
    return true;
}

int bench_status_from_errno() {
    switch (errno) {
    case 0:
        return BENCH_OK;
    case EINVAL:
    case ENAMETOOLONG:
    case EOVERFLOW:
        return BENCH_INVALID_ARGUMENT;
    case ENOMEM:
        return BENCH_NO_MEMORY;
    default:
        return BENCH_IO_ERROR;
    }
}
