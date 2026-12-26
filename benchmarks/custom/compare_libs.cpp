// Random access over compressed data: compio against stdio, Seekable Zstd and zran.
//
// Builds a container from the first --file-mb MiB of --data with one library, then measures
// sequential read speed, random read speed and, where the library can modify data in place,
// random overwrites and the same read speeds after them. Every read is verified against the
// payload. Output is one CSV row; --header prints the header first.
//
// Memory is the largest resident size during a phase (from opening the container to closing it) less
// the size before it, so the payload and the program itself do not count. Pages of the container in
// the page cache of the system do not count either. Linux only, -1 elsewhere.
//
// Libraries (see benchmarks/evaluation/fetch_baselines.sh for the two that are not part of
// this repository; they are built in only when their sources have been fetched):
//   stdio          plain file, no compression, modifies in place
//   compio         this library, modifies in place; --compressor=lz4|zstd|zlib|none
//   zstd-seekable  Zstandard seekable format, read only; one frame per --block bytes
//   zran           gzip with an access-point index (zlib's zran.c), read only; --span bytes
//
// Usage: compare_libs --lib=NAME --data=PATH [--file-mb=256] [--dir=PATH] [--block=16384]
//                     [--reads=20000] [--read-size=4096] [--writes=5000] [--write-size=4096]
//                     [--compressor=zstd] [--level=N] [--span=1048576] [--wal=1] [--seed=1]
//                     [--pattern=uniform|hot] [--switch=1] [--header]
//                     [--cache-blocks=N] [--threads=N]   compio only: blocks in the cache, compression threads
//
// --pattern=hot reads with the access profile of the optimal-usage experiment: the size of a read is
// gamma distributed (shape 2, scale 4096, at most 128 KiB), the offset is uniform inside a hot
// region of 128 KiB, and the region moves to a random place every --switch reads.

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __GLIBC__
#include <malloc.h>
#endif

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <vector>

#include <zlib.h>

#include "compio.h"

#ifdef HAVE_ZSTD_SEEKABLE
#include "zstd_seekable.h"
#endif
#ifdef HAVE_ZRAN
extern "C" {
#include "zran.h"
}
#endif

namespace {

using clock_type = std::chrono::steady_clock;

double seconds_since(clock_type::time_point start) {
    return std::chrono::duration<double>(clock_type::now() - start).count();
}

std::map<std::string, std::string> g_opts;

std::string text(const std::string &key, const std::string &fallback) {
    const auto it = g_opts.find(key);
    return it == g_opts.end() ? fallback : it->second;
}

int64_t number(const std::string &key, int64_t fallback) {
    const auto it = g_opts.find(key);
    return it == g_opts.end() ? fallback : strtoll(it->second.c_str(), nullptr, 10);
}

uint64_t file_size_of(const std::string &path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 ? static_cast<uint64_t>(st.st_size) : 0;
}

// Growth of the resident size at its peak since the object was made.
class memory_meter {
public:
    memory_meter() {
#ifdef __GLIBC__
        malloc_trim(0); // what earlier phases freed must not hide what this one takes
#endif
        if (FILE *file = fopen("/proc/self/clear_refs", "w")) {
            const bool written = fputs("5", file) >= 0; // resets the peak
            if (fclose(file) == 0 && written) before_ = status("VmRSS:");
        }
    }
    double peak_mib() const {
        const long peak = status("VmHWM:");
        return before_ < 0 || peak < 0 ? -1 : static_cast<double>(std::max(0L, peak - before_)) / 1024;
    }

private:
    static long status(const char *key) {
        FILE *file = fopen("/proc/self/status", "r");
        if (!file) return -1;
        char line[256];
        long kib = -1;
        while (kib < 0 && fgets(line, sizeof(line), file)) {
            if (strncmp(line, key, strlen(key)) == 0) kib = strtol(line + strlen(key), nullptr, 10);
        }
        fclose(file);
        return kib;
    }
    long before_ = -1;
};

// One backend: how to build the container and how to read or modify it.
struct backend {
    virtual ~backend() = default;
    virtual bool build(const std::vector<uint8_t> &payload) = 0;
    virtual bool open_for_read() = 0;
    virtual void close_read() = 0;
    virtual uint64_t read_at(uint64_t offset, uint8_t *buffer, uint64_t size) = 0;
    virtual uint64_t sequential_read(uint8_t *buffer, uint64_t size, uint64_t offset) {
        return read_at(offset, buffer, size);
    }
    virtual bool can_modify() const { return false; }
    virtual bool open_for_write() { return false; }
    virtual void write_at(uint64_t, const uint8_t *, uint64_t) {}
    virtual void close_write() {}
    virtual uint64_t container_bytes() = 0;
    virtual uint64_t index_bytes() { return 0; }
};

struct stdio_backend : backend {
    std::string path;
    FILE *file = nullptr;
    explicit stdio_backend(const std::string &p) : path(p) {}
    bool build(const std::vector<uint8_t> &payload) override {
        FILE *out = fopen(path.c_str(), "wb");
        if (!out) return false;
        fwrite(payload.data(), 1, payload.size(), out);
        fclose(out);
        return true;
    }
    bool open_for_read() override { return (file = fopen(path.c_str(), "rb")) != nullptr; }
    void close_read() override { if (file) fclose(file); file = nullptr; }
    uint64_t read_at(uint64_t offset, uint8_t *buffer, uint64_t size) override {
        fseeko(file, static_cast<off_t>(offset), SEEK_SET);
        return fread(buffer, 1, size, file);
    }
    bool can_modify() const override { return true; }
    bool open_for_write() override { return (file = fopen(path.c_str(), "r+b")) != nullptr; }
    void write_at(uint64_t offset, const uint8_t *buffer, uint64_t size) override {
        fseeko(file, static_cast<off_t>(offset), SEEK_SET);
        fwrite(buffer, 1, size, file);
    }
    void close_write() override { if (file) fclose(file); file = nullptr; }
    uint64_t container_bytes() override { return file_size_of(path); }
};

struct compio_backend : backend {
    std::string path;
    compio_config cfg;
    compio_archive *archive = nullptr;
    compio_file *file = nullptr;

    compio_backend(const std::string &p, const std::string &compressor, int block, bool wal) : path(p) {
        compio_build_default_config(&cfg);
        cfg.max_files = 4;
        cfg.block_size = block;
        cfg.enable_wal = wal;
        cfg.cache_size__blocks = static_cast<int>(number("cache-blocks", cfg.cache_size__blocks));
        cfg.compression_threads = static_cast<int>(number("threads", cfg.compression_threads));
        if (compressor == "lz4") compio_build_lz4_compressor(&cfg.compressor);
        else if (compressor == "zlib") compio_build_zlib_compressor(&cfg.compressor);
        else if (compressor == "none") compio_build_dummy_compressor(&cfg.compressor);
        else compio_build_zstd_compressor(&cfg.compressor);
    }
    bool open_as(const char *mode) {
        archive = compio_open_archive(path.c_str(), mode, &cfg);
        file = archive ? compio_open_file("data", archive) : nullptr;
        return file != nullptr;
    }
    void close_all() {
        if (file) compio_close_file(file);
        if (archive) compio_close_archive(archive);
        file = nullptr;
        archive = nullptr;
    }
    bool build(const std::vector<uint8_t> &payload) override {
        remove(path.c_str());
        remove((path + ".wal").c_str());
        if (!open_as("w")) return false;
        uint64_t done = 0;
        while (done < payload.size()) {
            const uint64_t n = std::min<uint64_t>(1 << 20, payload.size() - done);
            if (compio_write(payload.data() + done, n, file) != n) return false;
            done += n;
        }
        compio_flush(archive);
        close_all();
        return true;
    }
    bool open_for_read() override { return open_as("r"); }
    void close_read() override { close_all(); }
    uint64_t read_at(uint64_t offset, uint8_t *buffer, uint64_t size) override {
        compio_seek(file, static_cast<int64_t>(offset), COMPIO_SEEK_SET);
        return compio_read(buffer, size, file);
    }
    bool can_modify() const override { return true; }
    bool open_for_write() override { return open_as("r+"); }
    void write_at(uint64_t offset, const uint8_t *buffer, uint64_t size) override {
        compio_seek(file, static_cast<int64_t>(offset), COMPIO_SEEK_SET);
        compio_write(buffer, size, file);
    }
    void close_write() override { close_all(); }
    uint64_t container_bytes() override { return file_size_of(path); }
};

#ifdef HAVE_ZSTD_SEEKABLE
struct zstd_seekable_backend : backend {
    std::string path;
    int level;
    unsigned frame;
    FILE *file = nullptr;
    ZSTD_seekable *seekable = nullptr;
    zstd_seekable_backend(const std::string &p, int l, unsigned f) : path(p), level(l), frame(f) {}
    bool build(const std::vector<uint8_t> &payload) override {
        FILE *out = fopen(path.c_str(), "wb");
        if (!out) return false;
        ZSTD_seekable_CStream *cs = ZSTD_seekable_createCStream();
        ZSTD_seekable_initCStream(cs, level, 1, frame);
        std::vector<uint8_t> buffer(1 << 20);
        uint64_t done = 0;
        while (done < payload.size()) {
            ZSTD_inBuffer in = {payload.data() + done, std::min<size_t>(1 << 20, payload.size() - done), 0};
            while (in.pos < in.size) {
                ZSTD_outBuffer o = {buffer.data(), buffer.size(), 0};
                if (ZSTD_isError(ZSTD_seekable_compressStream(cs, &o, &in))) return false;
                fwrite(buffer.data(), 1, o.pos, out);
            }
            done += in.size;
        }
        size_t left;
        do {
            ZSTD_outBuffer o = {buffer.data(), buffer.size(), 0};
            left = ZSTD_seekable_endStream(cs, &o);
            fwrite(buffer.data(), 1, o.pos, out);
        } while (left > 0 && !ZSTD_isError(left));
        ZSTD_seekable_freeCStream(cs);
        fclose(out);
        return true;
    }
    bool open_for_read() override {
        file = fopen(path.c_str(), "rb");
        seekable = ZSTD_seekable_create();
        return file && !ZSTD_isError(ZSTD_seekable_initFile(seekable, file));
    }
    void close_read() override {
        if (seekable) ZSTD_seekable_free(seekable);
        if (file) fclose(file);
        seekable = nullptr;
        file = nullptr;
    }
    uint64_t read_at(uint64_t offset, uint8_t *buffer, uint64_t size) override {
        const size_t n = ZSTD_seekable_decompress(seekable, buffer, size, offset);
        return ZSTD_isError(n) ? 0 : n;
    }
    uint64_t container_bytes() override { return file_size_of(path); }
};
#endif

#ifdef HAVE_ZRAN
struct zran_backend : backend {
    std::string path;
    int level;
    off_t span;
    FILE *file = nullptr;
    gzFile gz = nullptr;
    deflate_index *index = nullptr;
    uint64_t index_size = 0;
    zran_backend(const std::string &p, int l, off_t s) : path(p), level(l), span(s) {}
    bool build(const std::vector<uint8_t> &payload) override {
        const std::string mode = "wb" + std::to_string(level);
        gzFile out = gzopen(path.c_str(), mode.c_str());
        if (!out) return false;
        uint64_t done = 0;
        while (done < payload.size()) {
            const unsigned n = static_cast<unsigned>(std::min<uint64_t>(1 << 20, payload.size() - done));
            if (gzwrite(out, payload.data() + done, n) != static_cast<int>(n)) return false;
            done += n;
        }
        gzclose(out);
        // The index is part of the cost of random access: build it now and count its size.
        FILE *in = fopen(path.c_str(), "rb");
        if (!in) return false;
        deflate_index *built = nullptr;
        const int points = deflate_index_build(in, span, &built);
        fclose(in);
        if (points < 1) return false;
        index_size = static_cast<uint64_t>(points) * (32768 + sizeof(void *) * 3);
        deflate_index_free(built);
        return true;
    }
    bool open_for_read() override {
        file = fopen(path.c_str(), "rb");
        return file && deflate_index_build(file, span, &index) >= 1;
    }
    void close_read() override {
        if (index) deflate_index_free(index);
        if (file) fclose(file);
        index = nullptr;
        file = nullptr;
    }
    uint64_t read_at(uint64_t offset, uint8_t *buffer, uint64_t size) override {
        const ptrdiff_t n = deflate_index_extract(file, index, static_cast<off_t>(offset), buffer, size);
        return n < 0 ? 0 : static_cast<uint64_t>(n);
    }
    // Reading the whole file front to back needs no index: plain gzip streaming.
    uint64_t sequential_read(uint8_t *buffer, uint64_t size, uint64_t offset) override {
        if (offset == 0) {
            if (gz) gzclose(gz);
            gz = gzopen(path.c_str(), "rb");
        }
        const int n = gzread(gz, buffer, static_cast<unsigned>(size));
        return n < 0 ? 0 : static_cast<uint64_t>(n);
    }
    uint64_t container_bytes() override { return file_size_of(path); }
    uint64_t index_bytes() override { return index_size; }
};
#endif

bool verify(const std::vector<uint8_t> &payload, uint64_t offset, const uint8_t *got, uint64_t size) {
    return memcmp(payload.data() + offset, got, size) == 0;
}

struct read_speeds {
    double sequential_mib_s;
    double random_ops_s;
    double memory_mib;
};

// Drops the clean pages of a file from the page cache, so that the next read goes to the disk.
// Needs no privileges, unlike writing to /proc/sys/vm/drop_caches.
void drop_page_cache(const std::string &path) {
    const int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return;
#ifdef __linux__
    fdatasync(fd);
    posix_fadvise(fd, 0, 0, POSIX_FADV_DONTNEED);
#else
    fsync(fd); // no portable way to evict the pages: the cold figures are warm there
#endif
    close(fd);
}

struct access_pattern {
    bool hot = false;
    uint64_t switch_every = 1;
    static constexpr uint64_t region = 128 << 10;
    std::mt19937_64 rng;
    std::gamma_distribution<double> gamma{2.0, 4096.0};
    uint64_t region_start = 0, left = 0;

    // Offset and size of the next read inside a payload of the given length.
    void next(uint64_t length, uint64_t fixed_size, uint64_t *offset, uint64_t *size) {
        if (!hot) {
            *size = fixed_size;
            *offset = rng() % (length - fixed_size);
            return;
        }
        if (left == 0) {
            region_start = rng() % (length - region);
            left = switch_every;
        }
        left--;
        *size = std::clamp<uint64_t>(static_cast<uint64_t>(gamma(rng)), 1, region);
        *offset = region_start + rng() % (region - *size + 1);
    }
};

bool g_hot = false;
uint64_t g_switch = 1;

bool measure_reads(backend &b, const std::string &path, bool cold, const std::vector<uint8_t> &payload, int reads, uint64_t read_size,
                   uint64_t seed, read_speeds *out) {
    if (cold) drop_page_cache(path);
    std::vector<uint8_t> buffer(1 << 20);
    const memory_meter memory;
    if (!b.open_for_read()) return false;

    auto start = clock_type::now();
    uint64_t done = 0;
    while (done < payload.size()) {
        const uint64_t want = std::min<uint64_t>(buffer.size(), payload.size() - done);
        const uint64_t n = b.sequential_read(buffer.data(), want, done);
        if (n == 0 || !verify(payload, done, buffer.data(), n)) {
            fprintf(stderr, "sequential read mismatch at %llu\n", static_cast<unsigned long long>(done));
            b.close_read();
            return false;
        }
        done += n;
    }
    out->sequential_mib_s = static_cast<double>(done) / (1 << 20) / seconds_since(start);
    if (cold) {
        b.close_read();
        drop_page_cache(path);
        if (!b.open_for_read()) return false;
    }

    access_pattern pattern;
    pattern.rng.seed(seed);
    pattern.hot = g_hot;
    pattern.switch_every = g_switch;
    start = clock_type::now();
    for (int i = 0; i < reads; i++) {
        uint64_t offset = 0, size = 0;
        pattern.next(payload.size(), read_size, &offset, &size);
        const uint64_t n = b.read_at(offset, buffer.data(), size);
        if (n != size || !verify(payload, offset, buffer.data(), n)) {
            fprintf(stderr, "random read mismatch at %llu\n", static_cast<unsigned long long>(offset));
            b.close_read();
            return false;
        }
    }
    out->random_ops_s = reads / seconds_since(start);
    out->memory_mib = memory.peak_mib();
    b.close_read();
    return true;
}

} // namespace

int main(int argc, char **argv) {
    bool header = false;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        const size_t eq = arg.find('=');
        if (arg == "--header") {
            header = true;
        } else if (arg.rfind("--", 0) == 0 && eq != std::string::npos) {
            g_opts[arg.substr(2, eq - 2)] = arg.substr(eq + 1);
        } else {
            fprintf(stderr, "unrecognised argument: %s\n", argv[i]);
            return 2;
        }
    }
    if (header) {
        printf("lib,compressor,file_mb,block,container_bytes,index_bytes,ratio,build_mib_s,seq_read_mib_s,"
               "rand_read_ops_s,overwrite_ops_s,seq_read_after_mib_s,rand_read_after_ops_s,cold,pattern,switch,"
               "cache_blocks,build_memory_mib,read_memory_mib,overwrite_memory_mib\n");
        if (g_opts.empty()) return 0;
    }

    const std::string lib = text("lib", "");
    const std::string dir = text("dir", "/var/tmp");
    const std::string compressor = text("compressor", "zstd");
    const int block = static_cast<int>(number("block", 16384));
    const uint64_t file_size = static_cast<uint64_t>(number("file-mb", 256)) << 20;
    const int reads = static_cast<int>(number("reads", 20000));
    const uint64_t read_size = static_cast<uint64_t>(number("read-size", 4096));
    const int writes = static_cast<int>(number("writes", 5000));
    const uint64_t write_size = static_cast<uint64_t>(number("write-size", 4096));
    const uint64_t seed = static_cast<uint64_t>(number("seed", 1));
    const std::string path = dir + "/compare_libs." + lib;
    const bool cold = number("cold", 0) != 0;
    g_hot = text("pattern", "uniform") == "hot";
    g_switch = std::max<uint64_t>(1, static_cast<uint64_t>(number("switch", 1)));

    std::vector<uint8_t> payload;
    {
        FILE *in = fopen(text("data", "").c_str(), "rb");
        if (!in) {
            fprintf(stderr, "cannot open --data\n");
            return 2;
        }
        payload.resize(file_size);
        payload.resize(fread(payload.data(), 1, file_size, in));
        fclose(in);
    }
    if (payload.size() < (1u << 20)) {
        fprintf(stderr, "payload is shorter than 1 MiB\n");
        return 2;
    }

    std::unique_ptr<backend> b;
    if (lib == "stdio") {
        b = std::make_unique<stdio_backend>(path);
    } else if (lib == "compio") {
        b = std::make_unique<compio_backend>(path, compressor, block, number("wal", 1) != 0);
#ifdef HAVE_ZSTD_SEEKABLE
    } else if (lib == "zstd-seekable") {
        b = std::make_unique<zstd_seekable_backend>(path, static_cast<int>(number("level", 5)),
                                                    static_cast<unsigned>(block));
#endif
#ifdef HAVE_ZRAN
    } else if (lib == "zran") {
        b = std::make_unique<zran_backend>(path, static_cast<int>(number("level", 6)),
                                           static_cast<off_t>(number("span", 1 << 20)));
#endif
    } else {
        fprintf(stderr, "unknown or not built in library: %s\n", lib.c_str());
        return 2;
    }

    const memory_meter build_memory;
    const auto build_start = clock_type::now();
    if (!b->build(payload)) {
        fprintf(stderr, "build failed\n");
        return 1;
    }
    const double build_speed = static_cast<double>(payload.size()) / (1 << 20) / seconds_since(build_start);
    const double build_memory_mib = build_memory.peak_mib();
    const uint64_t container = b->container_bytes();

    read_speeds before{};
    if (!measure_reads(*b, path, cold, payload, reads, read_size, seed, &before)) return 1;

    double overwrite_ops = -1, seq_after = -1, rand_after = -1, overwrite_memory_mib = -1;
    if (b->can_modify()) {
        std::vector<uint8_t> modified = payload;
        std::mt19937_64 rng(seed + 1);
        std::vector<uint8_t> noise(write_size);
        const memory_meter overwrite_memory;
        if (!b->open_for_write()) return 1;
        const auto start = clock_type::now();
        for (int i = 0; i < writes; i++) {
            const uint64_t offset = rng() % (payload.size() - write_size);
            for (auto &byte : noise) byte = static_cast<uint8_t>(rng());
            memcpy(modified.data() + offset, noise.data(), write_size);
            b->write_at(offset, noise.data(), write_size);
        }
        b->close_write();
        overwrite_ops = writes / seconds_since(start);
        overwrite_memory_mib = overwrite_memory.peak_mib();
        read_speeds after{};
        if (!measure_reads(*b, path, cold, modified, reads, read_size, seed, &after)) return 1;
        seq_after = after.sequential_mib_s;
        rand_after = after.random_ops_s;
    }

    printf("%s,%s,%llu,%d,%llu,%llu,%.4f,%.1f,%.1f,%.0f,%.0f,%.1f,%.0f,%d,%s,%llu,%lld,%.1f,%.1f,%.1f\n", lib.c_str(),
           lib == "compio" ? compressor.c_str() : (lib == "stdio" ? "none" : (lib == "zran" ? "zlib" : "zstd")),
           static_cast<unsigned long long>(payload.size() >> 20), block,
           static_cast<unsigned long long>(container), static_cast<unsigned long long>(b->index_bytes()),
           static_cast<double>(container + b->index_bytes()) / payload.size(), build_speed,
           before.sequential_mib_s, before.random_ops_s, overwrite_ops, seq_after, rand_after, cold ? 1 : 0, g_hot ? "hot" : "uniform",
           static_cast<unsigned long long>(g_hot ? g_switch : 0), static_cast<long long>(number("cache-blocks", 0)),
           build_memory_mib, before.memory_mib, overwrite_memory_mib);

    remove(path.c_str());
    remove((path + ".wal").c_str());
    return 0;
}
