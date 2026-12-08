#include "bench_internal.hpp"

#include <cerrno>
#include <cstdio>
#include <new>
#include <string>

struct stdio_state {
    FILE *file = nullptr;
    std::string path;
    uint64_t logical_bytes = 0;
    bool writable = false;
};

/**
 * Plain stdio container.
 *
 * This engine is deliberately simple: it is the uncompressed baseline. Insert
 * and delete are emulated by rewriting the file through a temporary file.
 */
static bool stdio_seek(stdio_state *state, uint64_t position) {
    if (state == nullptr || state->file == nullptr ||
        position > static_cast<uint64_t>(INT64_MAX)) {
        return false;
    }
    return !fseeko(state->file, static_cast<off_t>(position), SEEK_SET);
}

static bool stdio_file_size(FILE *file, uint64_t *size) {
    if (file == nullptr || size == nullptr || fseeko(file, 0, SEEK_END)) {
        return false;
    }
    const off_t end = ftello(file);
    if (end < 0 || fseeko(file, 0, SEEK_SET)) {
        return false;
    }
    *size = static_cast<uint64_t>(end);
    return true;
}

static bool stdio_copy_range(FILE *source, FILE *destination, uint64_t offset,
                             uint64_t size) {
    if (source == nullptr || destination == nullptr ||
        offset > static_cast<uint64_t>(INT64_MAX)) {
        return false;
    }
    if (fseeko(source, static_cast<off_t>(offset), SEEK_SET)) {
        return false;
    }

    uint8_t buffer[65536];
    while (size > 0) {
        const uint64_t chunk = size < sizeof(buffer) ? size : sizeof(buffer);
        if (std::fread(buffer, 1, static_cast<size_t>(chunk), source) !=
            static_cast<size_t>(chunk)) {
            return false;
        }
        if (std::fwrite(buffer, 1, static_cast<size_t>(chunk), destination) !=
            static_cast<size_t>(chunk)) {
            return false;
        }
        size -= chunk;
    }
    return true;
}

static bool stdio_write_all(FILE *file, const void *buffer, uint64_t size) {
    if (file == nullptr || (size > 0 && buffer == nullptr)) {
        return false;
    }

    constexpr uint64_t chunk_size = 64 * 1024;
    const uint8_t *bytes = static_cast<const uint8_t *>(buffer);
    uint64_t written = 0;
    while (written < size) {
        const uint64_t chunk = size - written < chunk_size
                                   ? size - written
                                   : chunk_size;
        if (std::fwrite(bytes + written, 1, static_cast<size_t>(chunk), file) !=
            static_cast<size_t>(chunk)) {
            return false;
        }
        written += chunk;
    }
    return true;
}

static int stdio_finish_rewrite(stdio_state *state, FILE *temporary,
                                const std::string &temporary_path,
                                uint64_t logical_bytes, uint64_t processed,
                                uint64_t *out_processed) {
    if (std::fflush(temporary) || std::fclose(temporary)) {
        std::remove(temporary_path.c_str());
        return BENCH_IO_ERROR;
    }
    if (state->file != nullptr) {
        std::fclose(state->file);
        state->file = nullptr;
    }
    if (std::rename(temporary_path.c_str(), state->path.c_str())) {
        state->file = std::fopen(state->path.c_str(),
                                 state->writable ? "r+b" : "rb");
        std::remove(temporary_path.c_str());
        return BENCH_IO_ERROR;
    }
    state->file = std::fopen(state->path.c_str(),
                             state->writable ? "r+b" : "rb");
    if (state->file == nullptr) {
        return BENCH_IO_ERROR;
    }
    state->logical_bytes = logical_bytes;
    *out_processed = processed;
    return BENCH_OK;
}

static void *stdio_open_state(const char *path, const char *mode) {
    FILE *file = std::fopen(path, mode);
    if (file == nullptr) {
        return nullptr;
    }
    uint64_t logical_bytes = 0;
    if (!stdio_file_size(file, &logical_bytes)) {
        std::fclose(file);
        return nullptr;
    }

    stdio_state *state = new (std::nothrow) stdio_state();
    if (state == nullptr) {
        std::fclose(file);
        errno = ENOMEM;
        return nullptr;
    }
    state->file = file;
    state->path = path;
    state->logical_bytes = logical_bytes;
    state->writable = true;
    return state;
}

static void *stdio_create(const char *path, const bench_engine_config *config) {
    (void)config;
    return stdio_open_state(path, "w+b");
}

static void *stdio_open(const char *path, const bench_engine_config *config) {
    (void)config;
    return stdio_open_state(path, "r+b");
}

static void stdio_close(void *engine_state) {
    stdio_state *state = static_cast<stdio_state *>(engine_state);
    if (state == nullptr) {
        return;
    }
    if (state->file != nullptr) {
        std::fclose(state->file);
    }
    delete state;
}

static int stdio_rewind(void *engine_state) {
    stdio_state *state = static_cast<stdio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    return stdio_seek(state, 0) ? BENCH_OK : BENCH_IO_ERROR;
}

static int stdio_get_state(void *engine_state, bench_engine_state *out) {
    stdio_state *state = static_cast<stdio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || out == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    if (std::fflush(state->file)) {
        return BENCH_IO_ERROR;
    }

    uint64_t archive_bytes = 0;
    uint64_t disk_bytes = 0;
    if (!bench_file_sizes(state->path.c_str(), &archive_bytes, &disk_bytes)) {
        return BENCH_IO_ERROR;
    }

    out->uncompressed_bytes = archive_bytes;
    out->compressed_bytes = archive_bytes;
    out->metadata_bytes = 0;
    out->archive_bytes = archive_bytes;
    out->disk_bytes = disk_bytes;
    return BENCH_OK;
}

int stdio_write_current(void *engine_state, uint64_t size, int64_t position,
                       void *buffer, uint64_t *processed) {
    (void)position;
    stdio_state *state = static_cast<stdio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (!state->writable) {
        return BENCH_UNSUPPORTED;
    }
    if (size > 0 &&
        std::fwrite(buffer, 1, static_cast<size_t>(size), state->file) !=
            static_cast<size_t>(size)) {
        return BENCH_IO_ERROR;
    }
    const off_t end = ftello(state->file);
    if (end < 0) {
        return BENCH_IO_ERROR;
    }
    if (static_cast<uint64_t>(end) > state->logical_bytes) {
        state->logical_bytes = static_cast<uint64_t>(end);
    }
    *processed = size;
    return BENCH_OK;
}
int stdio_read_current(void *engine_state, uint64_t size, int64_t position,
                          void *buffer, uint64_t *processed) {
    (void)position;
    stdio_state *state = static_cast<stdio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (size > 0 &&
        std::fread(buffer, 1, static_cast<size_t>(size), state->file) !=
            static_cast<size_t>(size)) {
        return BENCH_IO_ERROR;
    }
    *processed = size;
    return BENCH_OK;
}
int stdio_overwrite_at(void *engine_state, uint64_t size, int64_t position,
                       void *buffer, uint64_t *processed) {
    stdio_state *state = static_cast<stdio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (!state->writable) {
        return BENCH_UNSUPPORTED;
    }
    if (!stdio_seek(state, static_cast<uint64_t>(position))) {
        return BENCH_IO_ERROR;
    }
    if (size > 0 &&
        std::fwrite(buffer, 1, static_cast<size_t>(size), state->file) !=
            static_cast<size_t>(size)) {
        return BENCH_IO_ERROR;
    }
    const uint64_t end = static_cast<uint64_t>(position) + size;
    if (end > state->logical_bytes) {
        state->logical_bytes = end;
    }
    *processed = size;
    return BENCH_OK;
}
int stdio_read_at(void *engine_state, uint64_t size, int64_t position,
                  void *buffer, uint64_t *processed) {
    stdio_state *state = static_cast<stdio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (!stdio_seek(state, static_cast<uint64_t>(position))) {
        return BENCH_IO_ERROR;
    }
    if (size > 0 &&
        std::fread(buffer, 1, static_cast<size_t>(size), state->file) !=
            static_cast<size_t>(size)) {
        return BENCH_IO_ERROR;
    }
    *processed = size;
    return BENCH_OK;
}
int stdio_insert_at(void *engine_state, uint64_t size, int64_t position,
                    void *buffer, uint64_t *processed) {
    stdio_state *state = static_cast<stdio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (!state->writable) {
        return BENCH_UNSUPPORTED;
    }
    if (position < 0) {
        return BENCH_INVALID_ARGUMENT;
    }
    const uint64_t offset = static_cast<uint64_t>(position);
    if (offset > state->logical_bytes ||
        size > UINT64_MAX - state->logical_bytes) {
        return BENCH_INVALID_ARGUMENT;
    }
    if (size == 0) {
        return BENCH_OK;
    }
    if (std::fflush(state->file)) {
        return BENCH_IO_ERROR;
    }

    const std::string temporary_path = state->path + ".tmp";
    FILE *temporary = std::fopen(temporary_path.c_str(), "w+b");
    if (temporary == nullptr) {
        return BENCH_IO_ERROR;
    }
    if (!stdio_copy_range(state->file, temporary, 0, offset) ||
        !stdio_write_all(temporary, buffer, size) ||
        !stdio_copy_range(state->file, temporary, offset,
                          state->logical_bytes - offset)) {
        std::fclose(temporary);
        std::remove(temporary_path.c_str());
        return BENCH_IO_ERROR;
    }
    return stdio_finish_rewrite(state, temporary, temporary_path,
                                state->logical_bytes + size, size, processed);
}
int stdio_delete_at(void *engine_state, uint64_t size, int64_t position,
                    void *buffer, uint64_t *processed) {
    (void)buffer;
    stdio_state *state = static_cast<stdio_state *>(engine_state);
    if (state == nullptr || state->file == nullptr || processed == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }
    *processed = 0;
    if (!state->writable) {
        return BENCH_UNSUPPORTED;
    }
    if (position < 0) {
        return BENCH_INVALID_ARGUMENT;
    }
    const uint64_t offset = static_cast<uint64_t>(position);
    if (offset > state->logical_bytes) {
        return BENCH_INVALID_ARGUMENT;
    }
    uint64_t removed = size;
    if (removed > state->logical_bytes - offset) {
        removed = state->logical_bytes - offset;
    }
    if (!removed) {
        return BENCH_OK;
    }
    if (std::fflush(state->file)) {
        return BENCH_IO_ERROR;
    }

    const std::string temporary_path = state->path + ".tmp";
    FILE *temporary = std::fopen(temporary_path.c_str(), "w+b");
    if (temporary == nullptr) {
        return BENCH_IO_ERROR;
    }
    if (!stdio_copy_range(state->file, temporary, 0, offset) ||
        !stdio_copy_range(state->file, temporary, offset + removed,
                          state->logical_bytes - offset - removed)) {
        std::fclose(temporary);
        std::remove(temporary_path.c_str());
        return BENCH_IO_ERROR;
    }
    return stdio_finish_rewrite(state, temporary, temporary_path,
                                state->logical_bytes - removed, removed,
                                processed);
}

static int stdio_op(void *engine_state, bench_operation operation,
                    uint64_t size, int64_t position, void *buffer,
                    uint64_t *processed) {
    switch (operation) {
    case BENCH_OP_WRITE:
        return stdio_write_current(engine_state, size, position, buffer,
                                  processed);
    case BENCH_OP_READ:
        return stdio_read_current(engine_state, size, position, buffer,
                                     processed);
    case BENCH_OP_OVERWRITE_AT:
        return stdio_overwrite_at(engine_state, size, position, buffer,
                                  processed);
    case BENCH_OP_READ_AT:
        return stdio_read_at(engine_state, size, position, buffer, processed);
    case BENCH_OP_INSERT_AT:
        return stdio_insert_at(engine_state, size, position, buffer, processed);
    case BENCH_OP_DELETE_AT:
        return stdio_delete_at(engine_state, size, position, buffer, processed);
    }
    return BENCH_INVALID_ARGUMENT;
}

const bench_engine_ops bench_stdio_ops = {
    stdio_create,
    stdio_open,
    stdio_close,
    stdio_op,
    stdio_rewind,
    stdio_get_state,
    nullptr,
};
