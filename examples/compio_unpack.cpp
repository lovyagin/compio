// Minimal example: open a healthy archive and extract every file into a
// directory, streaming in fixed-size chunks. For the full-featured CLI (prefix
// mode, traversal guards, help) see util/unpack.cpp.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>

#include "compio.h"
#include "compio/compio_file.hpp"

namespace fs = std::filesystem;

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "Usage: %s <archive_path> <output_dir>\n", argv[0]);
        return 1;
    }

    fs::create_directories(argv[2]);

    compio_config config;
    compio_build_default_config(&config);
    // Take the parameters of the archive, whatever it was written with.
    config.allow_compressor_change = true;
    config.block_size = 0;
    config.b_tree_degree = 0;

    compio_archive *archive = compio_open_archive(argv[1], "r", &config);
    if (!archive) {
        fprintf(stderr, "failed to open archive '%s'\n", argv[1]);
        return 1;
    }

    const auto *ftable = &archive->header->ftable;
    constexpr size_t buffer_size = 64 * 1024;
    auto buffer = std::make_unique<uint8_t[]>(buffer_size);

    int failed = 0;
    for (const auto &f : ftable->files) {
        // A name can lead out of the directory: "../x" or "/x".
        const fs::path name = fs::path(f.name).lexically_normal();
        if (name.has_root_path() || name.empty() || *name.begin() == "..") {
            fprintf(stderr, "skip '%s': unsafe name\n", f.name.c_str());
            failed++;
            continue;
        }
        compio_file *file = compio_open_file(f.name.c_str(), archive);
        if (!file) {
            fprintf(stderr, "skip '%s': cannot open\n", f.name.c_str());
            failed++;
            continue;
        }

        const fs::path out = fs::path(argv[2]) / name;
        std::error_code error;
        fs::create_directories(out.parent_path(), error);
        FILE *out_file = fopen(out.string().c_str(), "wb");
        uint64_t remaining = f.size;
        bool ok = out_file != nullptr;
        if (out_file) {
            while (remaining > 0) {
                size_t n = std::min<uint64_t>(buffer_size, remaining);
                if (compio_read(buffer.get(), n, file) != n || fwrite(buffer.get(), 1, n, out_file) != n) break;
                remaining -= n;
            }
            ok = fclose(out_file) == 0 && remaining == 0;
        }
        if (ok) {
            printf("extracted %s (%llu bytes)\n", f.name.c_str(),
                   static_cast<unsigned long long>(f.size));
        } else {
            fprintf(stderr, "failed to extract '%s'\n", f.name.c_str());
            failed++;
        }
        compio_close_file(file);
    }

    compio_close_archive(archive);
    return failed ? 1 : 0;
}
