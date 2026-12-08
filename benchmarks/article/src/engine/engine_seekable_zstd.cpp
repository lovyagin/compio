#include "bench_internal.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <vector>

#include "zstd_seekable.h"

struct seekable_zstd_state {
    std::string path;
    FILE *writer = nullptr;
    FILE *reader = nullptr;
    ZSTD_seekable_CStream *cstream = nullptr;
    ZSTD_seekable *seekable = nullptr;
    std::vector<char> out_buffer;
    uint64_t write_logical_bytes = 0;
    uint64_t read_cursor = 0;
    int compression_level = 1;
    int checksum_flag = 0;
    unsigned max_frame_size = 16 * 1024;
    bool writing = false;
};

/**
 * zstd seekable-format engine.
 *
 * Writing uses ZSTD_seekable_CStream with a fixed maximum frame size. Reading
 * uses ZSTD_seekable_decompress, which only decompresses the frame containing
 * the requested offset (plus the seek table lookup).
 */
static int seekable_zstd_ensure_reader(seekable_zstd_state *state);

static void seekable_zstd_close_compressor(seekable_zstd_state *state) {
    if (state->cstream != nullptr) {
        ZSTD_seekable_freeCStream(state->cstream);
        state->cstream = nullptr;
    }
}

static void seekable_zstd_close_reader(seekable_zstd_state *state) {
    if (state->seekable != nullptr) {
        ZSTD_seekable_free(state->seekable);
        state->seekable = nullptr;
    }
    if (state->reader != nullptr) {
        std::fclose(state->reader);
        state->reader = nullptr;
    }
}

static seekable_zstd_state *seekable_zstd_new_state(
    const char *path, const bench_engine_config *config) {
    int level = 1;
    int checksum = 0;
    unsigned frame_size = 16 * 1024;
    if (config != nullptr) {
        level = config->config.seekable_zstd.compression_level;
        checksum = config->config.seekable_zstd.checksum_flag;
        frame_size = config->config.seekable_zstd.max_frame_size;
    }

    seekable_zstd_state *state = new (std::nothrow) seekable_zstd_state();
    if (state == nullptr) {
        errno = ENOMEM;
        return nullptr;
    }
    state->path = path;
    state->compression_level = level;
    state->checksum_flag = checksum;
    state->max_frame_size = frame_size;
    return state;
}

static void *seekable_zstd_create(const char *path,
                                  const bench_engine_config *config) {
    seekable_zstd_state *state = seekable_zstd_new_state(path, config);
    if (state == nullptr) {
        return nullptr;
    }

    state->writer = std::fopen(path, "wb");
    if (state->writer == nullptr) {
        delete state;
        return nullptr;
    }
    state->cstream = ZSTD_seekable_createCStream();
    if (state->cstream == nullptr) {
        std::fclose(state->writer);
        delete state;
        errno = ENOMEM;
        return nullptr;
    }
    const size_t init_rc = ZSTD_seekable_initCStream(
        state->cstream, state->compression_level, state->checksum_flag,
        state->max_frame_size);
    if (ZSTD_isError(init_rc)) {
        seekable_zstd_close_compressor(state);
        std::fclose(state->writer);
        delete state;
        errno = EINVAL;
        return nullptr;
    }

    try {
        state->out_buffer.resize(ZSTD_CStreamOutSize());
    } catch (const std::bad_alloc &) {
        seekable_zstd_close_compressor(state);
        std::fclose(state->writer);
        delete state;
        errno = ENOMEM;
        return nullptr;
    }
    state->writing = true;
    return state;
}

static void *seekable_zstd_open(const char *path,
                                const bench_engine_config *config) {
    seekable_zstd_state *state = seekable_zstd_new_state(path, config);
    if (state == nullptr) {
        return nullptr;
    }
    if (seekable_zstd_ensure_reader(state) != BENCH_OK) {
        seekable_zstd_close_reader(state);
        delete state;
        return nullptr;
    }
    return state;
}

static void seekable_zstd_close(void *engine_state) {
    seekable_zstd_state *state =
        static_cast<seekable_zstd_state *>(engine_state);
    if (state == nullptr) {
        return;
    }

    /*
     * A seekable archive is only readable after endStream() has written the
     * seek table. Closing a writer therefore finalizes the stream first. The
     * return value is ignored because close() has no way to report it; callers
     * that care can call bench_archive_rewind() or bench_archive_get_state()
     * before closing and check the result.
     */
    if (state->writing && state->writer != nullptr && state->cstream != nullptr) {
        (void)seekable_zstd_ensure_reader(state);
    }

    seekable_zstd_close_reader(state);
    if (state->writer != nullptr) {
        std::fclose(state->writer);
    }
    seekable_zstd_close_compressor(state);
    delete state;
}

/**
 * Finish the seekable stream (writes the seek table), then open it for reading.
 * This is the point where append becomes unsupported.
 */
static int seekable_zstd_ensure_reader(seekable_zstd_state *state) {
    if (state->seekable != nullptr) {
        return BENCH_OK;
    }

    if (state->writer != nullptr && state->cstream != nullptr) {
        size_t remaining = 0;
        do {
            ZSTD_outBuffer output{state->out_buffer.data(),
                                  state->out_buffer.size(), 0};
            remaining = ZSTD_seekable_endStream(state->cstream, &output);
            if (ZSTD_isError(remaining)) {
                return BENCH_IO_ERROR;
            }
            if (output.pos > 0 &&
                std::fwrite(output.dst, 1, output.pos, state->writer) !=
                    output.pos) {
                return BENCH_IO_ERROR;
            }
        } while (remaining);

        if (std::fflush(state->writer)) {
            return BENCH_IO_ERROR;
        }
        std::fclose(state->writer);
        state->writer = nullptr;
        seekable_zstd_close_compressor(state);
        state->writing = false;
    }

    if (state->reader == nullptr) {
        state->reader = std::fopen(state->path.c_str(), "rb");
        if (state->reader == nullptr) {
            return BENCH_IO_ERROR;
        }
    }
    state->seekable = ZSTD_seekable_create();
    if (state->seekable == nullptr) {
        return BENCH_NO_MEMORY;
    }
    const size_t rc = ZSTD_seekable_initFile(state->seekable, state->reader);
    if (ZSTD_isError(rc)) {
        seekable_zstd_close_reader(state);
        return BENCH_IO_ERROR;
    }
    return BENCH_OK;
}

static int seekable_zstd_rewind(void *engine_state) {
    seekable_zstd_state *state =
        static_cast<seekable_zstd_state *>(engine_state);
    if (state == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    const int rc = seekable_zstd_ensure_reader(state);
    if (rc != BENCH_OK) {
        return rc;
    }
    state->read_cursor = 0;
    return BENCH_OK;
}

static int seekable_zstd_get_state(void *engine_state,
                                   bench_engine_state *out) {
    seekable_zstd_state *state =
        static_cast<seekable_zstd_state *>(engine_state);
    if (state == nullptr || out == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }

    uint64_t archive_bytes = 0;
    uint64_t disk_bytes = 0;

    if (state->writing && state->writer != nullptr) {
        if (std::fflush(state->writer)) {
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

    const int rc = seekable_zstd_ensure_reader(state);
    if (rc != BENCH_OK) {
        return rc;
    }
    if (!bench_file_sizes(state->path.c_str(), &archive_bytes, &disk_bytes)) {
        return BENCH_IO_ERROR;
    }
    out->archive_bytes = archive_bytes;
    out->disk_bytes = disk_bytes;

    const unsigned frames = ZSTD_seekable_getNumFrames(state->seekable);
    uint64_t compressed_bytes = 0;
    uint64_t uncompressed_bytes = 0;
    for (unsigned i = 0; i < frames; ++i) {
        const size_t compressed =
            ZSTD_seekable_getFrameCompressedSize(state->seekable, i);
        const size_t uncompressed =
            ZSTD_seekable_getFrameDecompressedSize(state->seekable, i);
        if (ZSTD_isError(compressed) || ZSTD_isError(uncompressed)) {
            /* Best effort: fall back to the whole file if the frame table is
             * unusual, rather than failing the state query. */
            out->uncompressed_bytes = state->write_logical_bytes;
            out->compressed_bytes = archive_bytes;
            out->metadata_bytes = 0;
            return BENCH_OK;
        }
        compressed_bytes += compressed;
        uncompressed_bytes += uncompressed;
    }

    out->uncompressed_bytes = uncompressed_bytes;
    out->compressed_bytes = compressed_bytes;
    out->metadata_bytes =
        archive_bytes >= compressed_bytes ? archive_bytes - compressed_bytes : 0;
    return BENCH_OK;
}

static int seekable_zstd_write_all(seekable_zstd_state *state,
                                   const void *buffer, uint64_t size) {
    ZSTD_inBuffer input{buffer, static_cast<size_t>(size), 0};
    while (input.pos < input.size) {
        ZSTD_outBuffer output{state->out_buffer.data(),
                              state->out_buffer.size(), 0};
        const size_t rc = ZSTD_seekable_compressStream(state->cstream, &output,
                                                        &input);
        if (ZSTD_isError(rc)) {
            return BENCH_IO_ERROR;
        }
        if (output.pos > 0 &&
            std::fwrite(output.dst, 1, output.pos, state->writer) != output.pos) {
            return BENCH_IO_ERROR;
        }
    }
    return BENCH_OK;
}

int seekable_zstd_write_current(void *engine_state, uint64_t size,
                               int64_t position, void *buffer,
                               uint64_t *processed) {
    (void)position;
    seekable_zstd_state *state =
        static_cast<seekable_zstd_state *>(engine_state);
    if (state == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (!state->writing || state->writer == nullptr ||
        state->cstream == nullptr) {
        return BENCH_UNSUPPORTED;
    }
    if (size == 0) {
        return BENCH_OK;
    }
    const int rc = seekable_zstd_write_all(state, buffer, size);
    if (rc != BENCH_OK) {
        return rc;
    }
    state->write_logical_bytes += size;
    *processed = size;
    return BENCH_OK;
}
static int seekable_zstd_read_at_position(seekable_zstd_state *state,
                                          int64_t position, uint64_t size,
                                          void *buffer, uint64_t *processed) {
    if (state == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    const int rc = seekable_zstd_ensure_reader(state);
    if (rc != BENCH_OK) {
        return rc;
    }
    if (size == 0) {
        return BENCH_OK;
    }
    const size_t got = ZSTD_seekable_decompress(
        state->seekable, buffer, static_cast<size_t>(size),
        static_cast<unsigned long long>(position));
    if (ZSTD_isError(got) || got != size) {
        return BENCH_IO_ERROR;
    }
    *processed = size;
    return BENCH_OK;
}
int seekable_zstd_read_current(void *engine_state, uint64_t size,
                               int64_t position, void *buffer,
                               uint64_t *processed) {
    (void)position;
    seekable_zstd_state *state =
        static_cast<seekable_zstd_state *>(engine_state);
    const int rc = seekable_zstd_read_at_position(
        state, static_cast<int64_t>(state->read_cursor), size, buffer,
        processed);
    if (rc == BENCH_OK && state != nullptr) {
        state->read_cursor += size;
    }
    return rc;
}
int seekable_zstd_read_at(void *engine_state, uint64_t size, int64_t position,
                          void *buffer, uint64_t *processed) {
    return seekable_zstd_read_at_position(
        static_cast<seekable_zstd_state *>(engine_state), position, size,
        buffer, processed);
}

static int seekable_zstd_op(void *engine_state, bench_operation operation,
                            uint64_t size, int64_t position, void *buffer,
                            uint64_t *processed) {
    switch (operation) {
    case BENCH_OP_WRITE:
        return seekable_zstd_write_current(engine_state, size, position, buffer,
                                          processed);
    case BENCH_OP_READ:
        return seekable_zstd_read_current(engine_state, size, position, buffer,
                                          processed);
    case BENCH_OP_READ_AT:
        return seekable_zstd_read_at(engine_state, size, position, buffer,
                                     processed);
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


const bench_engine_ops bench_seekable_zstd_ops = {
    seekable_zstd_create,
    seekable_zstd_open,
    seekable_zstd_close,
    seekable_zstd_op,
    seekable_zstd_rewind,
    seekable_zstd_get_state,
    nullptr,
};
