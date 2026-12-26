#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "compio/compio_file.hpp"
#include "compio.h"

namespace fs = std::filesystem;

namespace {

bool same_file(const fs::path &a, const fs::path &b) {
    std::error_code ec;
    return fs::equivalent(a, b, ec) && !ec;
}

// Where a file of the archive goes, checked against what must not be overwritten.
class destinations {
public:
    destinations(std::string prefix, bool is_directory, std::string archive)
        : prefix_(std::move(prefix)), is_directory_(is_directory), archive_(std::move(archive)) {}

    fs::path claim(const std::string &name) {
        const fs::path relative = fs::path(name).lexically_normal();
        if (relative.has_root_path() || std::find(relative.begin(), relative.end(), "..") != relative.end()) {
            throw std::runtime_error("the name leads out of the output directory");
        }
        if (!relative.has_filename() || relative == ".") throw std::runtime_error("the name is not a file name");

        const fs::path target = is_directory_ ? fs::path(prefix_) / relative : fs::path(prefix_ + relative.string());
        if (same_file(target, archive_) || same_file(target, archive_ + ".wal")) {
            throw std::runtime_error("it would overwrite the archive");
        }
        // Two names may lead to one path, and some file systems do not tell cases apart.
        std::string key = target.string();
        std::transform(key.begin(), key.end(), key.begin(),
                       [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
        auto &similar = written_[key];
        for (const fs::path &earlier : similar) {
            if (earlier == target || same_file(earlier, target)) throw std::runtime_error("it would overwrite an earlier file");
        }
        similar.push_back(target);
        return target;
    }

private:
    std::string prefix_;
    bool is_directory_;
    std::string archive_;
    std::map<std::string, std::vector<fs::path>> written_;
};

struct archive_closer {
    void operator()(compio_archive *archive) const { compio_close_archive(archive); }
};
struct file_closer {
    void operator()(compio_file *file) const { compio_close_file(file); }
};

void extract(compio_archive *archive, const std::string &name, uint64_t size, const fs::path &target) {
    const std::unique_ptr<compio_file, file_closer> file(compio_open_file(name.c_str(), archive));
    if (!file) throw std::runtime_error("cannot be opened");
    if (target.has_parent_path()) {
        std::error_code ec;
        fs::create_directories(target.parent_path(), ec);
        if (ec) throw std::runtime_error("failed to create directory " + target.parent_path().string());
    }
    std::unique_ptr<FILE, int (*)(FILE *)> out(fopen(target.string().c_str(), "wb"), fclose);
    if (!out) throw std::runtime_error("failed to open output file " + target.string() + ": " + strerror(errno));

    // Use 1MB buffer to avoid huge allocations
    constexpr uint64_t buffer_size = 1024 * 1024;
    const auto buffer = std::make_unique<uint8_t[]>(buffer_size);
    for (uint64_t remaining = size; remaining > 0;) {
        const uint64_t portion = std::min(buffer_size, remaining);
        if (compio_read(buffer.get(), portion, file.get()) != portion) {
            throw std::runtime_error("failed to read, " + target.string() + " is incomplete");
        }
        if (fwrite(buffer.get(), 1, portion, out.get()) != portion) {
            throw std::runtime_error("failed to write " + target.string());
        }
        remaining -= portion;
    }
    // What is still buffered can fail to reach a full disk.
    if (fclose(out.release()) != 0) throw std::runtime_error("failed to write " + target.string());
}

void print_usage(const char *prog_name) {
    printf("Usage: %s <archive_path> <output>\n", prog_name);
    printf("Extract all files from a compio archive (streaming, low memory).\n\n");
    printf("Arguments:\n");
    printf("  archive_path  Path to the compio archive to read\n");
    printf("  output        Destination for extracted files. Interpreted as:\n");
    printf("                  - a directory, if it ends with a path separator\n");
    printf("                    (e.g. 'out/'); files keep their archived names;\n");
    printf("                  - a filename prefix otherwise (e.g. 'out_'); each\n");
    printf("                    file is written as <prefix><name>.\n\n");
    printf("Options:\n");
    printf("  -h, --help    Show this help and exit\n\n");
    printf("Notes:\n");
    printf("  Reads in 1 MiB chunks, so memory use is independent of file size.\n");
    printf("  A file that cannot be written safely is skipped: an absolute name or one with\n");
    printf("  a '..' component, a name that leads to the path of an earlier file, or to\n");
    printf("  the archive itself. A damaged file is reported too. The other files are\n");
    printf("  extracted, and the exit code is 1.\n");
    printf("  For recovering a corrupted archive whose metadata is damaged, use\n");
    printf("  compio_repair instead.\n");
}

int unpack(int argc, char **argv) {
    if (argc != 3) {
        print_usage(argv[0]);
        return 1;
    }

    // A prefix that ends with a separator is a directory.
    const std::string prefix = argv[2];
    const bool is_directory = !prefix.empty() && (prefix.back() == fs::path::preferred_separator || prefix.back() == '/');

    compio_config config;
    compio_build_default_config(&config);
    // Take the parameters of the archive, whatever it was written with.
    config.allow_compressor_change = true;
    config.block_size = 0;
    config.b_tree_degree = 0;

    errno = 0;
    const std::unique_ptr<compio_archive, archive_closer> archive(compio_open_archive(argv[1], "r", &config));
    if (!archive) {
        if (errno == EROFS) {
            throw std::runtime_error("the journal of the archive holds changes that are not in it yet: "
                                     "open the archive for writing once to apply them");
        }
        throw std::runtime_error(std::string("failed to open archive: ") + strerror(errno));
    }
    const auto &files = archive->header->ftable.files;
    if (files.empty()) throw std::runtime_error("archive has no files");

    if (is_directory) {
        std::error_code ec;
        fs::create_directories(prefix, ec);
        if (ec) throw std::runtime_error("failed to create directory " + prefix);
    }

    destinations paths(prefix, is_directory, argv[1]);
    size_t failed = 0;
    for (const auto &f : files) {
        printf("reading file %s\n", f.name.c_str());
        printf("size = %" PRIu64 "\n", f.size);
        try {
            extract(archive.get(), f.name, f.size, paths.claim(f.name));
        } catch (const std::exception &e) {
            fprintf(stderr, "error: file '%s': %s\n", f.name.c_str(), e.what());
            ++failed;
        }
    }
    if (failed != 0) fprintf(stderr, "error: %zu of %zu files were not extracted\n", failed, files.size());
    return failed == 0 ? 0 : 1;
}

} // namespace

int main(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "-h" || arg == "--help") {
            print_usage(argv[0]);
            return 0;
        }
    }

    try {
        return unpack(argc, argv);
    } catch (const std::exception &e) {
        fprintf(stderr, "error: %s\n", e.what());
        return 1;
    }
}
