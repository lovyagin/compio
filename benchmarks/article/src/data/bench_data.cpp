#include "bench.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <new>
#include <random>
#include <string>
#include <utility>
#include <vector>

struct data_file {
    std::string path;
    bench_data_kind kind = BENCH_DATA_GOOD;
    FILE *file = nullptr;
    uint64_t size = 0;
    uint64_t offset = 0;
};

struct bench_data_source {
    std::vector<data_file> files;
    std::vector<size_t> by_kind[3];
    double probability[4]{};
    double total_probability = 0.0;
    std::mt19937_64 rng;
};

static uint64_t splitmix64(uint64_t value) {
    value += 0x9e3779b97f4a7c15ULL;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ULL;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebULL;
    return value ^ (value >> 31);
}

uint64_t bench_derive_seed(uint64_t base_seed, unsigned stream) {
    return splitmix64(base_seed + stream);
}

void bench_data_set_init(bench_data_set *set) {
    if (set != nullptr) {
        std::memset(set, 0, sizeof(*set));
    }
}

int bench_data_set_add(bench_data_set *set, const char *path,
                       bench_data_kind kind) {
    if (set == nullptr || path == nullptr || path[0] == '\0' ||
        kind < BENCH_DATA_GOOD || kind > BENCH_DATA_INCOMPRESSIBLE) {
        return BENCH_INVALID_ARGUMENT;
    }
    if (set->count >= BENCH_DATA_MAX_FILES) {
        return BENCH_NO_MEMORY;
    }
    set->paths[set->count] = path;
    set->kinds[set->count] = kind;
    ++set->count;
    return BENCH_OK;
}

static void close_files(bench_data_source *source) {
    if (source == nullptr) {
        return;
    }
    for (data_file &file : source->files) {
        if (file.file != nullptr) {
            std::fclose(file.file);
            file.file = nullptr;
        }
    }
}

bench_data_source *bench_data_source_create(const bench_data_set *set,
                                            const bench_data_probabilities *p,
                                            uint64_t seed) {
    if (set == nullptr || p == nullptr) {
        return nullptr;
    }

    const double probabilities[4] = {
        p->good, p->bad, p->incompressible, p->zeros};
    double total = 0.0;
    for (double probability : probabilities) {
        if (!(probability >= 0.0)) {
            return nullptr;
        }
        total += probability;
    }
    if (!(total > 0.0)) {
        return nullptr;
    }

    bench_data_source *source = new (std::nothrow) bench_data_source();
    if (source == nullptr) {
        return nullptr;
    }
    source->rng.seed(seed);
    source->total_probability = total;
    std::copy(probabilities, probabilities + 4, source->probability);

    for (size_t i = 0; i < set->count; ++i) {
        const char *path = set->paths[i];
        if (path == nullptr || path[0] == '\0' ||
            set->kinds[i] < BENCH_DATA_GOOD ||
            set->kinds[i] > BENCH_DATA_INCOMPRESSIBLE) {
            bench_data_source_destroy(source);
            return nullptr;
        }

        data_file file;
        file.path = path;
        file.kind = set->kinds[i];
        file.file = std::fopen(path, "rb");
        if (file.file == nullptr ||
            fseeko(file.file, 0, SEEK_END) ||
            ftello(file.file) <= 0) {
            close_files(source);
            if (file.file != nullptr) {
                std::fclose(file.file);
            }
            delete source;
            return nullptr;
        }
        file.size = static_cast<uint64_t>(ftello(file.file));
        file.offset = 0;
        if (fseeko(file.file, 0, SEEK_SET)) {
            std::fclose(file.file);
            close_files(source);
            delete source;
            return nullptr;
        }

        source->by_kind[file.kind].push_back(source->files.size());
        source->files.push_back(std::move(file));
    }

    for (size_t kind = 0; kind < 3; ++kind) {
        if (source->probability[kind] > 0.0 &&
            source->by_kind[kind].empty()) {
            bench_data_source_destroy(source);
            return nullptr;
        }
    }
    return source;
}

void bench_data_source_destroy(bench_data_source *source) {
    if (source == nullptr) {
        return;
    }
    close_files(source);
    delete source;
}

static size_t choose_class(bench_data_source *source) {
    std::uniform_real_distribution<double> distribution(
        0.0, source->total_probability);
    double value = distribution(source->rng);
    for (size_t kind = 0; kind < 4; ++kind) {
        value -= source->probability[kind];
        if (value <= 0.0) {
            return kind;
        }
    }
    return 3;
}

static int fill_from_file(bench_data_source *source, size_t file_index,
                          uint8_t *buffer, uint64_t size) {
    if (file_index >= source->files.size()) {
        return BENCH_INVALID_ARGUMENT;
    }
    data_file &file = source->files[file_index];
    while (size > 0) {
        if (file.offset >= file.size) {
            file.offset = 0;
        }
        const uint64_t available = file.size - file.offset;
        const uint64_t chunk = std::min<uint64_t>(size, available);
        if (fseeko(file.file, static_cast<off_t>(file.offset), SEEK_SET) ||
            std::fread(buffer, 1, static_cast<size_t>(chunk), file.file) !=
                static_cast<size_t>(chunk)) {
            return BENCH_IO_ERROR;
        }
        buffer += chunk;
        size -= chunk;
        file.offset += chunk;
    }
    return BENCH_OK;
}

uint64_t bench_data_source_size(const bench_data_source *source) {
    if (source == nullptr) {
        return 0;
    }
    uint64_t total = 0;
    for (const data_file &file : source->files) {
        total += file.size;
    }
    return total;
}

int bench_data_source_fill(bench_data_source *source, void *buffer,
                           uint64_t size) {
    if (size == 0) {
        return BENCH_OK;
    }
    if (source == nullptr || buffer == nullptr) {
        return BENCH_INVALID_ARGUMENT;
    }

    const size_t kind = choose_class(source);
    uint8_t *bytes = static_cast<uint8_t *>(buffer);
    if (kind == 3) {
        std::memset(bytes, 0, static_cast<size_t>(size));
        return BENCH_OK;
    }

    const std::vector<size_t> &matches = source->by_kind[kind];
    if (matches.empty()) {
        return BENCH_INVALID_ARGUMENT;
    }
    std::uniform_int_distribution<size_t> distribution(0, matches.size() - 1);
    return fill_from_file(source, matches[distribution(source->rng)], bytes,
                          size);
}
