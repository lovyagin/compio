// golden_archive <directory> <prefix> [features]: writes the archives of tests/golden with the library it is linked to.
// Uses only calls that every version since the first format with feature flags has.
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "compio.h"

namespace {

std::vector<unsigned char> text(unsigned seed, size_t size) {
    std::vector<unsigned char> data(size);
    for (size_t i = 0; i < size; ++i) data[i] = static_cast<unsigned char>('a' + (i * seed / 7 + i / 50) % 23);
    return data;
}

void require(bool done) {
    if (!done) std::exit(1);
}

void copy(const std::string &from, const std::string &to) {
    FILE *in = std::fopen(from.c_str(), "rb"), *out = std::fopen(to.c_str(), "wb");
    require(in && out);
    for (int c; (c = std::fgetc(in)) != EOF;) std::fputc(c, out);
    std::fclose(in);
    require(std::fclose(out) == 0);
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 3) return 2;
    const char *const codecs[] = {"dummy", "zlib", "lz4", "zstd", "brotli"};
    for (int codec = 0; codec < 5; ++codec) {
        compio_config config;
        compio_build_default_config(&config);
        config.block_size = 512;
        config.block_size__minimum = 128;
        config.block_size__maximum = 1024;
        config.b_tree_degree = 3;
        config.wal_sync_mode = COMPIO_WAL_SYNC_ALWAYS;
        config.auto_batch_size = 0;
        compio_build_compressor_by_type(&config.compressor, static_cast<compio_compression_type>(codec + 1));
#ifdef COMPIO_GOLDEN_FEATURES
        config.deduplicate = true;
        config.compression_goal = COMPIO_GOAL_SMALL;
        config.byte_shuffle = true;
        if (codec > 0) break;
#endif
        const std::string base = std::string(argv[1]) + "/" + argv[2] + "_" + codecs[codec];
        compio_archive *archive = compio_open_archive(base.c_str(), "w", &config);
        require(archive != nullptr);
        compio_file *file = compio_open_file("edited", archive);
        std::vector<unsigned char> data = text(3, 6000);
        require(compio_write(data.data(), data.size(), file) == data.size());
        compio_seek(file, 2000, COMPIO_SEEK_SET);
        data = text(5, 700);
        require(compio_insert(data.data(), data.size(), file) == data.size());
        compio_seek(file, 100, COMPIO_SEEK_SET);
        require(compio_erase(900, file) == 900);
        compio_close_file(file);
        file = compio_open_file("numbers", archive);
        std::vector<unsigned char> numbers(600 * sizeof(double));
        for (size_t i = 0; i < 600; ++i) {
            const double value = 1.0 / static_cast<double>(i + 3);
            uint64_t bits;
            std::memcpy(&bits, &value, sizeof(bits));
            for (size_t b = 0; b < sizeof(bits); ++b) numbers[i * sizeof(bits) + b] = static_cast<unsigned char>(bits >> (8 * b));
        }
        for (int i = 0; i < 2; ++i) require(compio_write(numbers.data(), numbers.size(), file) == numbers.size());
        compio_close_file(file);
        file = compio_open_file("removed", archive);
        require(compio_write("gone", 4, file) == 4);
        compio_close_file(file);
        compio_flush(archive);
        // Only the journal has the rest.
        file = compio_open_file("late", archive);
        data = text(11, 1500);
        require(compio_write(data.data(), data.size(), file) == data.size());
        compio_close_file(file);
        require(compio_remove_file(archive, "removed") == 0);
        copy(base, base + "_killed");
        copy(base + ".wal", base + "_killed.wal");
        require(compio_close_archive(archive) == 0);
        std::remove((base + ".wal").c_str());
    }
    return 0;
}
