// compio_stress <scenario> [--seed=N] [--seconds=N] [--seeds=N] [--dir=PATH] [--verbose]
//
// Random work of one kind, checked against a model. A seed always means the same work, so a
// failure is repeated with `--seed=<reported> --seeds=1`; the files it left are kept.
#include "stress.hpp"

#include <cerrno>
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>

namespace stress {

static uint64_t current_seed = 0;

void fail(const char *format, ...) {
    const int error = errno;
    faults::disarm();
    std::printf("FAIL seed %llu: ", static_cast<unsigned long long>(current_seed));
    va_list arguments;
    va_start(arguments, format);
    std::vprintf(format, arguments);
    va_end(arguments);
    std::printf(" (errno %d)\n", error);
    std::fflush(stdout);
    std::_Exit(1);
}

bytes random_bytes(generator &r, size_t size) {
    bytes data(size);
    switch (r() % 5) {
    case 0:
        for (auto &byte : data) byte = static_cast<uint8_t>(r());
        break;
    case 1: // zeros
        break;
    case 2: // numbers with noise in the low bytes
        for (size_t i = 0; i < size; ++i) data[i] = static_cast<uint8_t>(i % 8 < 3 ? r() : i % 8 == 3 ? i / 64 : 0x40);
        break;
    default:
        for (size_t i = 0; i < size;) {
            static const char *const words[] = {"alpha ", "beta ", "gamma ", "delta "};
            for (const char *c = words[r() % 4]; *c && i < size; ++c) data[i++] = static_cast<uint8_t>(*c);
        }
    }
    return data;
}

compio_config random_config(generator &r) {
    compio_config config;
    compio_build_default_config(&config);
    config.enable_wal = !one_in(r, 3);
    config.wal_sync_mode = static_cast<compio_wal_sync_mode>(below(r, 3));
    config.block_size = 128 << below(r, 7);
    config.block_size__minimum = std::max(1, static_cast<int>(config.block_size) / (1 << below(r, 4)));
    config.block_size__maximum = config.block_size * static_cast<int>(2 + below(r, 3));
    config.b_tree_degree = 2 + static_cast<int>(below(r, 12));
    config.cache_size__blocks = static_cast<int>(below(r, 40));
    config.cache_size__nodes = 4 + static_cast<int>(below(r, 40));
    config.compression_threads = 1 + static_cast<int>(below(r, 4));
    config.allocation_strategy = static_cast<compio_allocation_strategy>(below(r, 4));
    config.fragmentation_threshold = static_cast<uint8_t>(below(r, 101));
    config.defrag_step_bytes = one_in(r, 3) ? 1 + below(r, 20000) : 0;
    config.fill_holes_with_zeros = one_in(r, 2);
    config.wal_max_size_bytes = one_in(r, 2) ? 1 + below(r, 30000) : 0;
    config.auto_batch_size = one_in(r, 2) ? static_cast<int>(below(r, 20)) : 0;
    config.checksum_type = static_cast<compio_checksum_type>(below(r, 2));
    config.allow_compressor_change = true;
    config.reserved_space_threshold = static_cast<uint8_t>(one_in(r, 2) ? below(r, 60) : 0);
    config.deduplicate = one_in(r, 3);
    if (one_in(r, 3)) {
        config.compression_goal = static_cast<compio_compression_goal>(1 + below(r, 3));
        config.byte_shuffle = one_in(r, 2);
    }
    compio_build_compressor_by_type(&config.compressor, static_cast<compio_compression_type>(1 + below(r, 5)));
    return config;
}

void model_write(bytes &model, size_t at, const bytes &data) {
    if (data.empty()) return;
    if (model.size() < at + data.size()) model.resize(at + data.size());
    std::copy(data.begin(), data.end(), model.begin() + static_cast<ptrdiff_t>(at));
}

void model_insert(bytes &model, size_t at, const bytes &data) {
    model.insert(model.begin() + static_cast<ptrdiff_t>(at), data.begin(), data.end());
}

void model_erase(bytes &model, size_t at, size_t size) {
    model.erase(model.begin() + static_cast<ptrdiff_t>(at), model.begin() + static_cast<ptrdiff_t>(at + size));
}

void remove_archive(const std::string &path) {
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
    std::filesystem::remove(path + ".wal", ignored);
}

static void copy_file(const std::string &from, const std::string &to) {
    // std::filesystem::copy_file may refuse a file that is open for writing on Windows.
    FILE *in = std::fopen(from.c_str(), "rb");
    if (!in) return;
    FILE *out = std::fopen(to.c_str(), "wb");
    REQUIRE(out);
    static thread_local char buffer[1 << 16];
    for (size_t size; (size = std::fread(buffer, 1, sizeof(buffer), in)) > 0;) {
        REQUIRE(std::fwrite(buffer, 1, size, out) == size);
    }
    std::fclose(in);
    REQUIRE(std::fclose(out) == 0);
}

void copy_archive(const std::string &from, const std::string &to) {
    remove_archive(to);
    copy_file(from, to);
    copy_file(from + ".wal", to + ".wal");
}

bytes contents(compio_file *file) {
    bytes data(compio_get_size(file) + 1);
    REQUIRE(compio_seek(file, 0, COMPIO_SEEK_SET) == 0);
    REQUIRE(compio_read(data.data(), data.size(), file) == data.size() - 1);
    data.pop_back();
    return data;
}

bytes contents(compio_archive *archive, const std::string &name) {
    compio_file *file = compio_open_file(name.c_str(), archive);
    REQUIRE(file);
    bytes data = contents(file);
    REQUIRE(compio_close_file(file) == 0);
    return data;
}

} // namespace stress

int main(int argc, char **argv) {
    struct scenario {
        const char *name;
        void (*run)(const std::string &, uint64_t);
    };
    static const scenario scenarios[] = {
        {"operations", stress::operations}, {"threads", stress::threads},
        {"damage", stress::damage},         {"failures", stress::failures},
        {"failures_in_threads", stress::failures_in_threads}, {"large", stress::large},
    };
    const scenario *chosen = nullptr;
    for (const auto &s : scenarios) {
        if (argc > 1 && std::strcmp(argv[1], s.name) == 0) chosen = &s;
    }
    uint64_t seed = 1, seeds = UINT64_MAX, seconds = 10;
    bool verbose = false;
    std::string directory;
    for (int i = 2; i < argc; ++i) {
        const std::string option = argv[i];
        const auto value = [&](const char *name) -> const char * {
            return option.rfind(name, 0) == 0 ? option.c_str() + std::strlen(name) : nullptr;
        };
        if (const char *v = value("--seed=")) seed = std::strtoull(v, nullptr, 10);
        else if (const char *v2 = value("--seeds=")) seeds = std::strtoull(v2, nullptr, 10), seconds = UINT32_MAX;
        else if (const char *v3 = value("--seconds=")) seconds = std::strtoull(v3, nullptr, 10);
        else if (const char *v4 = value("--dir=")) directory = v4;
        else if (option == "--verbose") verbose = true; // names the seed of a crash
        else chosen = nullptr;
    }
    if (!chosen) {
        std::printf("usage: compio_stress <scenario> [--seed=N] [--seconds=N] [--seeds=N] [--dir=PATH] [--verbose]\nscenarios:");
        for (const auto &s : scenarios) std::printf(" %s", s.name);
        std::printf("\n");
        return 2;
    }
    if (directory.empty()) directory = std::filesystem::temp_directory_path().string();
    const auto start = std::chrono::steady_clock::now();
    const std::string path = directory + "/compio_stress_" + chosen->name + "_" + std::to_string(seed) + "_" +
                             std::to_string(start.time_since_epoch().count());
    faults::test_thread();
    uint64_t done = 0;
    for (; done < seeds && std::chrono::steady_clock::now() - start < std::chrono::seconds(seconds); ++done) {
        stress::current_seed = seed + done;
        if (verbose) {
            std::printf("seed %llu\n", static_cast<unsigned long long>(seed + done));
            std::fflush(stdout);
        }
        chosen->run(path, seed + done);
        stress::remove_archive(path);
    }
    std::printf("ok: %s, seeds %llu..%llu\n", chosen->name, static_cast<unsigned long long>(seed),
                static_cast<unsigned long long>(seed + done - 1));
    return 0;
}
