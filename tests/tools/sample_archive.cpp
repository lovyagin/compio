// Writes the archives that the scripts beside it read: sample_archive <path> <compression type> <0|1: all block features>
// The process ends without closing the archive, so a journal is left beside it.
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <vector>

#include "compio.h"

int main(int argc, char **argv) {
    if (argc < 4) return 2;
    compio_config config;
    compio_build_default_config(&config);
    config.block_size = 1024;
    config.block_size__minimum = 256;
    config.block_size__maximum = 4096;
    config.b_tree_degree = 3;
    config.compression_threads = 1;
    if (compio_build_compressor_by_type(&config.compressor, static_cast<compio_compression_type>(atoi(argv[2]))) != 0) return 1;
    if (atoi(argv[3]) != 0) {
        config.compression_goal = COMPIO_GOAL_SMALL;
        config.byte_shuffle = true;
        config.deduplicate = true;
    }
    compio_archive *archive = compio_open_archive(argv[1], "w", &config);
    if (!archive) return 1;

    // Files of the given names, each holding its own name, in an archive that is closed.
    if (argc > 4) {
        for (int i = 4; i < argc; ++i) {
            compio_file *file = compio_open_file(argv[i], archive);
            const size_t size = strlen(argv[i]);
            if (!file || compio_write(argv[i], size, file) != size) return 1;
            compio_close_file(file);
        }
        return compio_close_archive(archive) == 0 ? 0 : 1;
    }
    std::vector<uint8_t> numbers;
    for (uint64_t i = 0; i < 4000; ++i) {
        const uint64_t value = i * i * 77 + i * 1000003;
        for (int shift = 0; shift < 64; shift += 8) numbers.push_back(static_cast<uint8_t>(value >> shift));
    }
    bool ok = true;
    for (const char *name : {"one", "two", "three"}) {
        compio_file *file = compio_open_file(name, archive);
        ok = ok && file && compio_write(numbers.data(), numbers.size(), file) == numbers.size() &&
             compio_seek(file, 777, COMPIO_SEEK_SET) == 0 && compio_insert("abc", 3, file) == 3 &&
             compio_erase(500, file) == 500;
        compio_close_file(file);
        compio_flush(archive);
    }
    // Moves blocks that are stored already, only the index tells their new positions.
    compio_file *moved = compio_open_file("one", archive);
    ok = ok && moved && compio_insert("defg", 4, moved) == 4;
    compio_close_file(moved);
    compio_flush(archive);

    compio_file *file = compio_open_file("four", archive);
    ok = ok && file && compio_write(numbers.data(), 900, file) == 900;
    _exit(ok ? 0 : 1);
}
