// Power loss simulation.
//
// The archive and its journal are written through link-time wrappers that log every change
// the library hands to the kernel: writes, truncations, punched holes, created files, and
// every fsync. After a power cut the disk holds everything a completed fsync covered and an
// arbitrary part of what came later: any sector may have been written back or not, in any
// order. The tool runs a random workload, cuts the power at many points of the log, builds
// disk images that such a cut may leave, opens each with the library and compares the
// contents with a reference model:
//   - the archive opens and holds the state after some operation, never a mixture;
//   - that state is not older than the last one the library promised to keep: any operation
//     that returned with COMPIO_WAL_SYNC_ALWAYS, otherwise the last completed compio_flush,
//     transaction commit or close;
//   - a transaction is there as a whole or not at all;
//   - the recovered archive takes new writes, compacts and reopens.
// Some recoveries are logged as well and interrupted by a second power cut. At every cut the
// tool also kills only the process, which keeps the page cache, and cuts the power while the
// next process recovers the archive: what the first one had not synced can still be lost then.
//
// A sector that was being written holds its old or its new contents, as databases assume; only
// a header slot is also tried as unreadable, because the other slot is there for that case.
// Not covered: a drive that reports a flush it did not do, and sectors that decay later.
//
// Usage: power_loss [--key=value ...]
//   --seeds=N        workloads to run (default 20)
//   --seed=N         first seed; one seed is one workload with its own settings (default 1)
//   --ops=N          operations of a workload (default 40)
//   --cuts=N         points of the log to cut at, 0 = after every change (default 150)
//   --images=N       images per cut (default 8)
//   --sync=NAME      always | normal | off | nowal | any (default any: depends on the seed)
//   --fault=NAME     none | no-data-sync | no-journal-sync | no-directory-sync | late-data
//                    drop one kind of fsync from the log, to check that the tool notices
//   --dir=PATH       directory for the images (default: system temp dir)
//   --verbose=0|1    print the settings of every workload (default 0)
//
// Exit code: 0 no image failed, 1 an image failed, 2 setup error or a gap in the log.

#include <dirent.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio_ext.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "compio.h"
#include "compio/compio_file.hpp"

namespace {

using bytes = std::vector<uint8_t>;
constexpr uint64_t sector = 512;
constexpr uint64_t header_slots = 8192; // both, at the start of the archive

// ---------------------------------------------------------------------------------------
// The log

enum class change { write, truncate, punch, create, sync, sync_directory };

struct event {
    change kind;
    int file = -1;
    uint64_t pos = 0;  // of a write or a hole, the new size of a truncation
    uint64_t size = 0; // of a hole
    bytes data;
};

// What is on the disk for certain, and the files themselves as the process sees them.
struct disk {
    struct entry {
        bool exists = false;
        bytes data;
    };
    std::vector<entry> files;
};

enum class fault { none, no_data_sync, no_journal_sync, no_directory_sync, late_data };

class recorder {
public:
    struct stream {
        int file;
        bool append;
        std::deque<std::pair<uint64_t, bytes>> buffered; // given to stdio, not yet to the kernel
        uint64_t buffered_size = 0;
    };

    void start(const std::string &directory, std::vector<std::string> names, fault injected) {
        std::lock_guard<std::mutex> lock(mutex);
        dir = directory;
        paths.clear();
        for (const auto &name : names) paths.push_back(dir + "/" + name);
        events.clear();
        streams.clear();
        live.files.assign(paths.size(), {});
        for (size_t i = 0; i < paths.size(); ++i) {
            live.files[i].exists = std::filesystem::exists(paths[i]);
            if (live.files[i].exists) live.files[i].data = read_file(paths[i]);
        }
        base = live;
        drop = injected;
        active = true;
    }

    void stop() {
        std::lock_guard<std::mutex> lock(mutex);
        settle_all();
        active = false;
        streams.clear();
    }

    // The process dies: what stdio still buffers is gone, what the kernel has stays.
    void forget_streams() {
        std::lock_guard<std::mutex> lock(mutex);
        settle_all();
        streams.clear();
    }

    size_t position() {
        std::lock_guard<std::mutex> lock(mutex);
        settle_all();
        return events.size();
    }

    // The log has to explain the files completely, or images built from it mean nothing.
    std::string mismatch() {
        std::lock_guard<std::mutex> lock(mutex);
        settle_all();
        for (size_t i = 0; i < paths.size(); ++i) {
            const bool exists = std::filesystem::exists(paths[i]);
            if (exists != live.files[i].exists) return paths[i] + ": existence differs";
            if (exists && read_file(paths[i]) != live.files[i].data) return paths[i] + ": contents differ";
        }
        return {};
    }

    static bytes read_file(const std::string &path);

    // Called by the wrappers, with the mutex held.
    int file_of(const std::string &path) const {
        const auto found = std::find(paths.begin(), paths.end(), path);
        return found == paths.end() ? -1 : static_cast<int>(found - paths.begin());
    }
    stream *stream_of(FILE *f) {
        const auto found = streams.find(f);
        return found == streams.end() ? nullptr : &found->second;
    }
    int file_of(int fd) const {
        for (const auto &[f, s] : streams) {
            if (fileno(f) == fd) return s.file;
        }
        return -1;
    }

    void log(event e) {
        disk::entry &entry = live.files[static_cast<size_t>(std::max(e.file, 0))];
        switch (e.kind) {
        case change::write:
            if (entry.data.size() < e.pos + e.data.size()) entry.data.resize(e.pos + e.data.size());
            std::copy(e.data.begin(), e.data.end(), entry.data.begin() + static_cast<std::ptrdiff_t>(e.pos));
            break;
        case change::truncate: entry.data.resize(e.pos); break;
        case change::punch: {
            const uint64_t end = std::min<uint64_t>(entry.data.size(), e.pos + e.size);
            for (uint64_t i = e.pos; i < end; ++i) entry.data[i] = 0;
            break;
        }
        case change::create: entry.exists = true; break;
        case change::sync:
            if (drop == fault::no_data_sync && e.file == 0) return;
            if (drop == fault::no_journal_sync && e.file == 1) return;
            break;
        case change::sync_directory:
            if (drop == fault::no_directory_sync) return;
            break;
        }
        // The header published before the data it refers to is on the disk.
        if (drop == fault::late_data && e.kind == change::sync && e.file == 0 && (++data_syncs % 2) == 1) return;
        events.push_back(std::move(e));
    }

    // Moves to the log what stdio has passed on to the kernel by now.
    void settle(FILE *f, stream &s) {
        const uint64_t pending = __fpending(f);
        while (s.buffered_size > pending) {
            auto &[pos, data] = s.buffered.front();
            const uint64_t take = std::min<uint64_t>(data.size(), s.buffered_size - pending);
            event e{change::write, s.file, s.append ? live.files[static_cast<size_t>(s.file)].data.size() : pos, 0, {}};
            e.data.assign(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(take));
            s.buffered_size -= take;
            if (take == data.size()) {
                s.buffered.pop_front();
            } else {
                data.erase(data.begin(), data.begin() + static_cast<std::ptrdiff_t>(take));
                pos += take;
            }
            log(std::move(e));
        }
    }
    void settle_all() {
        for (auto &[f, s] : streams) settle(f, s);
    }

    std::mutex mutex;
    bool active = false;
    std::string dir;
    std::vector<std::string> paths;
    std::vector<event> events;
    std::unordered_map<FILE *, stream> streams;
    disk live;
    disk base;
    fault drop = fault::none;
    uint64_t data_syncs = 0;
};

recorder rec;

} // namespace

extern "C" {
FILE *__real_fopen(const char *, const char *);
int __real_fclose(FILE *);
size_t __real_fwrite(const void *, size_t, size_t, FILE *);
int __real_fflush(FILE *);
int __real_fseeko(FILE *, off_t, int);
int __real_fsync(int);
int __real_ftruncate(int, off_t);
int __real_fallocate(int, int, off_t, off_t);

FILE *__wrap_fopen(const char *path, const char *mode) {
    std::lock_guard<std::mutex> lock(rec.mutex);
    const int file = rec.active ? rec.file_of(std::string(path)) : -1;
    FILE *f = __real_fopen(path, mode);
    if (file < 0 || !f) return f;
    rec.settle_all();
    const auto &entry = rec.live.files[static_cast<size_t>(file)];
    if (!entry.exists) rec.log({change::create, file, 0, 0, {}});
    else if (mode[0] == 'w' && !entry.data.empty()) rec.log({change::truncate, file, 0, 0, {}});
    rec.streams[f] = {file, mode[0] == 'a', {}, 0};
    return f;
}

int __wrap_fclose(FILE *f) {
    std::lock_guard<std::mutex> lock(rec.mutex);
    if (rec.stream_of(f)) {
        __real_fflush(f);
        rec.settle(f, *rec.stream_of(f));
        rec.streams.erase(f);
    }
    return __real_fclose(f);
}

size_t __wrap_fwrite(const void *data, size_t size, size_t count, FILE *f) {
    std::lock_guard<std::mutex> lock(rec.mutex);
    recorder::stream *s = rec.stream_of(f);
    if (!s) return __real_fwrite(data, size, count, f);
    rec.settle(f, *s);
    const off_t pos = s->append ? 0 : ftello(f);
    const size_t written = __real_fwrite(data, size, count, f);
    if (written != 0 && size != 0) {
        const auto *from = static_cast<const uint8_t *>(data);
        s->buffered.emplace_back(static_cast<uint64_t>(pos), bytes(from, from + written * size));
        s->buffered_size += written * size;
        rec.settle(f, *s);
    }
    return written;
}

int __wrap_fflush(FILE *f) {
    std::lock_guard<std::mutex> lock(rec.mutex);
    const int result = __real_fflush(f);
    if (f && rec.stream_of(f)) rec.settle(f, *rec.stream_of(f));
    return result;
}

int __wrap_fseeko(FILE *f, off_t offset, int whence) {
    std::lock_guard<std::mutex> lock(rec.mutex);
    const int result = __real_fseeko(f, offset, whence);
    if (rec.stream_of(f)) rec.settle(f, *rec.stream_of(f));
    return result;
}

int __wrap_fsync(int fd) {
    std::lock_guard<std::mutex> lock(rec.mutex);
    if (rec.active) {
        rec.settle_all();
        const int file = rec.file_of(fd);
        struct stat st;
        if (file >= 0) rec.log({change::sync, file, 0, 0, {}});
        else if (fstat(fd, &st) == 0 && S_ISDIR(st.st_mode)) rec.log({change::sync_directory, -1, 0, 0, {}});
        return 0; // the images decide what is durable; the disk under them does not matter
    }
    return 0;
}

int __wrap_ftruncate(int fd, off_t size) {
    std::lock_guard<std::mutex> lock(rec.mutex);
    rec.settle_all();
    const int result = __real_ftruncate(fd, size);
    const int file = rec.active ? rec.file_of(fd) : -1;
    if (file >= 0 && result == 0) rec.log({change::truncate, file, static_cast<uint64_t>(size), 0, {}});
    return result;
}

int __wrap_fallocate(int fd, int mode, off_t offset, off_t size) {
    std::lock_guard<std::mutex> lock(rec.mutex);
    rec.settle_all();
    const int result = __real_fallocate(fd, mode, offset, size);
    const int file = rec.active ? rec.file_of(fd) : -1;
    if (file >= 0 && result == 0) {
        rec.log({change::punch, file, static_cast<uint64_t>(offset), static_cast<uint64_t>(size), {}});
    }
    return result;
}
}

namespace {

bytes recorder::read_file(const std::string &path) {
    bytes data;
    if (FILE *f = __real_fopen(path.c_str(), "rb")) {
        struct stat st;
        if (fstat(fileno(f), &st) == 0) data.resize(static_cast<size_t>(st.st_size));
        if (!data.empty() && fread(data.data(), 1, data.size(), f) != data.size()) data.clear();
        __real_fclose(f);
    }
    return data;
}

void write_file(const std::string &path, const bytes &data) {
    FILE *f = __real_fopen(path.c_str(), "wb");
    if (!f) throw std::runtime_error("cannot write " + path);
    const bool ok = data.empty() || __real_fwrite(data.data(), 1, data.size(), f) == data.size();
    if (__real_fclose(f) != 0 || !ok) throw std::runtime_error("cannot write " + path);
}

// ---------------------------------------------------------------------------------------
// Images

// Which of the changes since the last fsync the disk got.
enum class loss {
    everything,     // none of them
    nothing,        // all of them
    sectors,        // each sector of each write by a coin
    writes,         // each write by a coin
    one_write,      // all but one
    all_but_one,    // only one
    older,          // only the later ones
    archive,        // the journal got everything, the archive nothing
    journal,        // the other way round
    garbage,        // as sectors; space of a grown file that was not written holds old data of other files
    torn_header,    // as sectors; the header slot that was being written is unreadable
    count
};

// Changes that survive a sync of their file.
struct pending_log {
    disk durable;
    std::vector<std::vector<const event *>> changes; // per file, since its last fsync
    std::vector<bool> created;                       // but the directory was not synced
};

pending_log replay(const disk &base, const std::vector<event> &events, size_t cut) {
    pending_log log{base, std::vector<std::vector<const event *>>(base.files.size()), std::vector<bool>(base.files.size())};
    auto apply_all = [&](size_t file) {
        bytes &data = log.durable.files[file].data;
        for (const event *e : log.changes[file]) {
            if (e->kind == change::write) {
                if (data.size() < e->pos + e->data.size()) data.resize(e->pos + e->data.size());
                std::copy(e->data.begin(), e->data.end(), data.begin() + static_cast<std::ptrdiff_t>(e->pos));
            } else if (e->kind == change::truncate) {
                data.resize(e->pos);
            } else {
                const uint64_t end = std::min<uint64_t>(data.size(), e->pos + e->size);
                for (uint64_t i = e->pos; i < end; ++i) data[i] = 0;
            }
        }
        log.changes[file].clear();
    };
    for (size_t i = 0; i < cut; ++i) {
        const event &e = events[i];
        switch (e.kind) {
        case change::create:
            log.durable.files[static_cast<size_t>(e.file)].exists = true;
            log.created[static_cast<size_t>(e.file)] = true;
            break;
        case change::sync: apply_all(static_cast<size_t>(e.file)); break;
        case change::sync_directory: log.created.assign(log.created.size(), false); break;
        default: log.changes[static_cast<size_t>(e.file)].push_back(&e);
        }
    }
    return log;
}

disk make_image(const pending_log &log, loss kind, std::mt19937_64 &rng) {
    disk image = log.durable;
    for (size_t file = 0; file < image.files.size(); ++file) {
        disk::entry &entry = image.files[file];
        if (!entry.exists) continue;
        const auto &changes = log.changes[file];
        loss how = kind;
        if (kind == loss::archive) how = file == 0 ? loss::everything : loss::nothing;
        if (kind == loss::journal) how = file == 0 ? loss::nothing : loss::everything;
        const bool whole = how == loss::nothing;
        const bool none = how == loss::everything;
        // The directory entry is one more change that may be lost.
        if (log.created[file] && (none || (!whole && rng() % 4 == 0))) {
            entry.exists = false;
            entry.data.clear();
            continue;
        }
        const size_t n = changes.size();
        const size_t chosen = n ? rng() % n : 0;
        auto survives = [&](size_t i, bool per_sector) {
            switch (how) {
            case loss::everything: return false;
            case loss::nothing: return true;
            case loss::one_write: return i != chosen;
            case loss::all_but_one: return i == chosen;
            case loss::older: return i >= chosen;
            case loss::writes: return per_sector || rng() % 2 == 0;
            default: return !per_sector || rng() % 2 == 0;
            }
        };
        // File sizes and freed space are journaled by a file system in order: the first `meta` hold.
        size_t meta = whole ? n : none ? 0 : rng() % 2 ? n : rng() % (n + 1);
        if (how == loss::older || how == loss::one_write) meta = n;
        uint64_t size = entry.data.size();
        uint64_t unreachable = UINT64_MAX; // written after a truncation that was lost
        const uint64_t was = size;
        std::vector<bool> filled; // sectors past the old end that got data
        for (size_t i = 0; i < n; ++i) {
            const event &e = *changes[i];
            if (e.kind == change::truncate) {
                if (i < meta) {
                    if (e.pos < entry.data.size()) entry.data.resize(e.pos);
                    entry.data.resize(std::max<uint64_t>(entry.data.size(), e.pos));
                    size = e.pos;
                } else {
                    unreachable = std::min(unreachable, e.pos);
                }
                continue;
            }
            const uint64_t end = e.pos + (e.kind == change::write ? e.data.size() : e.size);
            if (e.kind == change::punch) {
                if (i >= meta) continue;
                for (uint64_t k = e.pos; k < std::min<uint64_t>(end, entry.data.size()); ++k) entry.data[k] = 0;
                continue;
            }
            if (i < meta) size = std::max(size, end);
            if (entry.data.size() < end) entry.data.resize(end);
            if (!survives(i, false)) continue;
            for (uint64_t at = e.pos; at < end;) {
                const uint64_t next = std::min(end, (at / sector + 1) * sector);
                if (at < unreachable && survives(i, true)) {
                    std::copy(e.data.begin() + static_cast<std::ptrdiff_t>(at - e.pos),
                              e.data.begin() + static_cast<std::ptrdiff_t>(next - e.pos),
                              entry.data.begin() + static_cast<std::ptrdiff_t>(at));
                    if (at >= was) {
                        filled.resize(std::max<size_t>(filled.size(), at / sector + 1));
                        filled[at / sector] = true;
                    }
                }
                at = next;
            }
        }
        entry.data.resize(size);
        if (kind == loss::torn_header && file == 0) {
            for (const event *e : changes) {
                if (e->kind != change::write || e->pos >= header_slots) continue;
                const uint64_t from = e->pos / sector * sector;
                for (uint64_t at = from; at < std::min(size, from + sector); ++at) entry.data[at] = static_cast<uint8_t>(rng());
            }
        }
        if (kind == loss::garbage) {
            for (uint64_t at = was; at < size; ++at) {
                if (at / sector >= filled.size() || !filled[at / sector]) entry.data[at] = static_cast<uint8_t>(rng());
            }
        }
    }
    return image;
}

// ---------------------------------------------------------------------------------------
// The model and the workload

uint64_t hash_bytes(const void *data, size_t size, uint64_t h) {
    const auto *p = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < size; ++i) h = (h ^ p[i]) * 0x100000001b3ULL;
    return h;
}

using contents = std::map<std::string, bytes>;

uint64_t hash_of(const contents &files) {
    uint64_t h = 0xcbf29ce484222325ULL;
    for (const auto &[name, data] : files) {
        const uint64_t size = data.size();
        h = hash_bytes(name.data(), name.size() + 1, h);
        h = hash_bytes(&size, sizeof(size), h);
        h = hash_bytes(data.data(), data.size(), h);
    }
    return h;
}

// Text, now and then the same text again, or rows of numbers: what the ways to store a block differ in.
bytes payload(size_t size, std::mt19937_64 &rng) {
    const uint64_t kind = rng() % 6;
    if (kind == 0) {
        bytes rows(size);
        for (size_t i = 0; i < size; ++i) rows[i] = static_cast<uint8_t>(i % 8 < 3 ? rng() : i % 8 == 3 ? i / 64 : 0x40);
        return rows;
    }
    std::mt19937_64 repeated(rng() % 3);
    std::mt19937_64 &source = kind == 1 ? repeated : rng;
    static const char *const words[] = {"alpha ", "beta ", "gamma ", "delta ", "epsilon ", "zeta ", "eta ", "theta "};
    bytes out;
    while (out.size() < size) {
        for (const char *c = words[source() % 8]; *c; ++c) out.push_back(static_cast<uint8_t>(*c));
        if (source() % 3 == 0) out.push_back(static_cast<uint8_t>(source()));
    }
    out.resize(size);
    return out;
}

struct settings {
    compio_config config;
    std::string text;
    bool every_operation_is_durable;
};

settings make_settings(uint64_t seed, const std::string &sync) {
    std::mt19937_64 rng(seed * 7919);
    settings s{};
    compio_build_default_config(&s.config);
    static const char *const modes[] = {"always", "normal", "off", "nowal"};
    const std::string mode = sync == "any" ? modes[seed % 4] : sync;
    s.config.enable_wal = mode != "nowal";
    s.config.wal_sync_mode = mode == "always" ? COMPIO_WAL_SYNC_ALWAYS : mode == "off" ? COMPIO_WAL_SYNC_OFF : COMPIO_WAL_SYNC_NORMAL;
    s.config.block_size = 512 << (rng() % 4);
    s.config.block_size__minimum = s.config.block_size / 4;
    s.config.block_size__maximum = s.config.block_size * 2;
    s.config.b_tree_degree = rng() % 2 ? 2 : 4;
    s.config.max_files = 16;
    s.config.cache_size__blocks = rng() % 2 ? 4 : 64;
    s.config.cache_size__nodes = rng() % 2 ? 8 : 256;
    s.config.compression_threads = 1; // a killed process would leave its threads behind
    static const compio_compression_type codecs[] = {COMPIO_COMPRESS_DUMMY, COMPIO_COMPRESS_LZ4, COMPIO_COMPRESS_ZSTD};
    const auto codec = codecs[rng() % 3];
    compio_build_compressor_by_type(&s.config.compressor, codec);
    static const uint8_t thresholds[] = {1, 10, 30, 100};
    s.config.fragmentation_threshold = thresholds[rng() % 4];
    s.config.defrag_step_bytes = rng() % 3 == 0 ? 4096 : 0;
    s.config.fill_holes_with_zeros = rng() % 2 == 0;
    s.config.allocation_strategy = static_cast<compio_allocation_strategy>(rng() % 4);
    s.config.wal_max_size_bytes = rng() % 2 ? 8192 : 64 << 20;
    // Operations of an automatic batch become durable together, so they are off where each one counts.
    if (mode == "always" || rng() % 2) s.config.auto_batch_size = 0;
#ifdef POWER_LOSS_CONFIG
    POWER_LOSS_CONFIG
#endif
    s.every_operation_is_durable = mode == "always";
    char text[256];
    snprintf(text, sizeof(text), "sync=%s block=%d degree=%d codec=%d frag=%d step=%d holes=%d alloc=%d wal_max=%d batch=%d", mode.c_str(),
             s.config.block_size, s.config.b_tree_degree, static_cast<int>(codec), s.config.fragmentation_threshold,
             static_cast<int>(s.config.defrag_step_bytes), s.config.fill_holes_with_zeros, static_cast<int>(s.config.allocation_strategy),
             static_cast<int>(s.config.wal_max_size_bytes), static_cast<int>(s.config.auto_batch_size));
    s.text = text;
    return s;
}

// Which model states a cut at a point of the log may leave.
struct mark {
    size_t at;     // events in the log when it was made
    size_t oldest; // state that must survive from here on
    size_t newest; // last state that may be found from here on
};

constexpr const char *names[] = {"a", "b", "c", "d"};

class workload {
public:
    workload(const std::string &dir, const settings &s, uint64_t seed) : path(dir + "/archive"), s(s), rng(seed) {
        states.push_back(0); // no archive at all
    }

    std::vector<uint64_t> states; // hash of the contents after each step; 0 = no readable archive
    std::vector<mark> marks;
    std::string error;

    // existing: there is an empty archive already, without a journal beside it.
    void run(int ops, bool existing) {
        if (existing) states.push_back(hash_of(files));
        make_mark(existing ? 1 : 0, 1);
        archive = compio_open_archive(path.c_str(), existing ? "r+" : "w", &s.config);
        if (!check(archive != nullptr, "create")) return;
        reached(files, existing || s.every_operation_is_durable);
        for (int i = 0; i < ops && error.empty(); ++i) step();
        if (!error.empty()) return;
        begin(files);
        if (rng() % 2) check(compio_close_archive(archive) == COMPIO_SUCCESS, "close");
        else compio_flush(archive);
        reached(files, true);
        if (error.empty()) error = rec.mismatch();
    }

private:
    std::string path;
    const settings &s;
    std::mt19937_64 rng;
    compio_archive *archive = nullptr;
    contents files;
    std::vector<uint64_t> unpublished;

    bool check(bool ok, const std::string &what) {
        if (!ok && error.empty()) error = what + " failed, errno " + std::to_string(errno);
        return ok;
    }

    void make_mark(size_t oldest, size_t newest) { marks.push_back({rec.position(), oldest, newest}); }

    // The operation that leads to these contents starts: a cut may already find them.
    void begin(const contents &next) {
        states.push_back(hash_of(next));
        make_mark(marks.back().oldest, states.size() - 1);
    }
    void reached(const contents &now, bool durable) {
        if (states.size() == 1) states.push_back(hash_of(now));
        make_mark(durable ? states.size() - 1 : marks.back().oldest, states.size() - 1);
    }

    bool edit(contents &model, bool may_remove) {
        const std::string name = names[rng() % 4];
        if (may_remove && model.count(name) && rng() % 12 == 0) {
            model.erase(name);
            return visible(model, [&] { return compio_remove_file(archive, name.c_str()) == COMPIO_SUCCESS; });
        }
        const bool created = !model.count(name);
        bytes &data = model[name];
        // The journal commits the creation of a file together with the operation that follows it.
        if (created && !visible(model, [&] {
                compio_file *f = compio_open_file(name.c_str(), archive);
                return f && compio_close_file(f) == COMPIO_SUCCESS;
            }, false)) return false;
        compio_file *f = compio_open_file(name.c_str(), archive);
        if (!check(f != nullptr, "open file")) return false;
        const bytes &other = model.begin()->second;
        const bytes copied(other.begin(), other.begin() + static_cast<std::ptrdiff_t>(std::min<size_t>(other.size(), 40000)));
        const bool copies = !copied.empty() && rng() % 6 == 0;
        const int pieces = !copies && rng() % 4 == 0 ? 5 : 1; // a sequence long enough for an automatic batch
        uint64_t pos = data.empty() || copies || rng() % 3 == 0 ? data.size() : rng() % data.size();
        check(compio_seek(f, static_cast<int64_t>(pos), COMPIO_SEEK_SET) == 0, "seek");
        for (int i = 0; i < pieces && error.empty(); ++i) {
            const bytes from = copies ? copied : payload(1 + rng() % (rng() % 6 == 0 ? 12000 : 1500), rng);
            const auto at = data.begin() + static_cast<std::ptrdiff_t>(pos);
            const uint64_t kind = copies ? 9 : rng() % 10;
            if (kind < 3 && pos < data.size()) {
                const uint64_t size = std::min<uint64_t>(from.size(), data.size() - pos);
                data.erase(at, at + static_cast<std::ptrdiff_t>(size));
                visible(model, [&] { return compio_erase(size, f) == size; });
            } else if (kind < 5) {
                data.insert(at, from.begin(), from.end());
                visible(model, [&] { return compio_insert(from.data(), from.size(), f) == from.size(); });
                pos += from.size();
            } else {
                if (data.size() < pos + from.size()) data.resize(pos + from.size());
                std::copy(from.begin(), from.end(), data.begin() + static_cast<std::ptrdiff_t>(pos));
                visible(model, [&] { return compio_write(from.data(), from.size(), f) == from.size(); });
                pos += from.size();
            }
        }
        check(compio_close_file(f) == COMPIO_SUCCESS, "close file");
        return error.empty();
    }

    bool in_transaction = false;
    bool in_batch = false;

    // Runs one operation; inside a transaction its result shows only after the commit.
    bool visible(const contents &model, const std::function<bool()> &operation, bool journaled = true) {
        if (in_transaction) return check(operation(), "operation in a transaction");
        begin(model);
        const bool ok = check(operation(), "operation");
        reached(model, s.every_operation_is_durable && !in_batch && journaled);
        return ok;
    }

    void step() {
        const uint64_t roll = rng() % 100;
        if (roll < 55) {
            edit(files, true);
        } else if (roll < 68) {
            contents next = files;
            check(compio_begin_transaction(archive) == COMPIO_SUCCESS, "begin");
            in_transaction = true;
            for (uint64_t n = 1 + rng() % 4; n > 0 && error.empty(); --n) edit(next, true);
            in_transaction = false;
            if (rng() % 3 == 0) {
                check(compio_abort_transaction(archive) == COMPIO_SUCCESS, "abort");
            } else {
                begin(next);
                check(compio_commit_transaction(archive) == COMPIO_SUCCESS, "commit");
                files = std::move(next);
            }
            reached(files, true);
        } else if (roll < 74) {
            check(compio_begin_batch(archive) == COMPIO_SUCCESS, "begin batch");
            in_batch = true;
            for (uint64_t n = 1 + rng() % 3; n > 0 && error.empty(); --n) edit(files, false);
            in_batch = false;
            check(compio_end_batch(archive) == COMPIO_SUCCESS, "end batch");
            reached(files, s.every_operation_is_durable);
        } else if (roll < 84) {
            compio_flush(archive);
            reached(files, true);
        } else if (roll < 88) {
            check(compio_defragment(archive) == COMPIO_SUCCESS, "defragment");
            reached(files, true);
        } else if (roll < 94) {
            check(compio_close_archive(archive) == COMPIO_SUCCESS, "close");
            reached(files, true);
            reopen();
        } else if (s.config.enable_wal && s.config.wal_sync_mode != COMPIO_WAL_SYNC_OFF && s.config.auto_batch_size == 0 && marks.back().oldest > 0) {
            // The process is killed. The journal is in the page cache, so nothing is lost yet, but
            // nothing became durable either: the power may still go during or after the recovery.
            // Before its first flush an archive may be left without a header, so not earlier.
            rec.forget_streams();
            flock(fileno(archive->file), LOCK_UN); // as the end of the process does
            reopen();
        }
    }

    void reopen() {
        archive = compio_open_archive(path.c_str(), "r+", &s.config);
        if (check(archive != nullptr, "reopen")) check(error.empty() && read_all(archive) == hash_of(files), "contents after reopening");
    }

public:
    static uint64_t read_all(compio_archive *archive, std::string *problem = nullptr, const char *without = "") {
        contents found;
        std::vector<std::string> present;
        for (const auto &entry : readonly(archive->header, compio::header)->ftable.files) if (entry.name != without) present.push_back(entry.name);
        for (const auto &name : present) {
            compio_file *f = compio_open_file(name.c_str(), archive);
            if (!f) {
                if (problem) *problem = "cannot open file " + name;
                return 0;
            }
            const uint64_t size = compio_get_size(f);
            if (size > (64u << 20)) {
                if (problem) *problem = "impossible size of file " + name;
                return 0;
            }
            bytes data(size);
            const uint64_t got = compio_read(data.data(), size, f);
            compio_close_file(f);
            if (got != size) {
                if (problem) *problem = "cannot read file " + name;
                return 0;
            }
            found[name] = std::move(data);
        }
        return hash_of(found);
    }
};

// ---------------------------------------------------------------------------------------
// Checking an image

struct report {
    uint64_t cuts = 0;
    uint64_t images = 0;
    uint64_t second_cuts = 0;
    uint64_t failed = 0;
    uint64_t lost = 0; // images that are older than the last operation, as the mode allows
};

void put_image(const std::string &dir, const disk &image) {
    const char *const file_names[] = {"archive", "archive.wal"};
    for (size_t i = 0; i < image.files.size(); ++i) {
        const std::string path = dir + "/" + file_names[i];
        unlink(path.c_str());
        if (image.files[i].exists) write_file(path, image.files[i].data);
    }
}

// The file that recover() adds, and between which points of the log it must survive a cut.
struct addition {
    uint64_t contents = 0;
    size_t kept_from = SIZE_MAX / 2;
    size_t kept_to = 0;
};

// Opens the image, returns the hash of its contents and leaves the archive closed after more work.
// 0 = there is no archive to open.
uint64_t recover(const std::string &path, const compio_config &config, bool may_be_absent, std::string &problem,
                 addition *added = nullptr) {
    compio_archive *archive = compio_open_archive(path.c_str(), "r+", &config);
    if (!archive) {
        if (!may_be_absent) problem = "the archive does not open, errno " + std::to_string(errno);
        return 0;
    }
    const uint64_t found = workload::read_all(archive, &problem);
    if (!problem.empty()) return found;
    // Space that recovery wrongly took for free would be overwritten now.
    // After a second cut the file may be there already.
    const uint64_t kept = workload::read_all(archive, &problem, "after");
    std::mt19937_64 rng(kept);
    const bytes data = payload(9000, rng);
    compio_file *f = compio_open_file("after", archive);
    if (!f || compio_write(data.data(), data.size(), f) != data.size() || compio_close_file(f) != COMPIO_SUCCESS) {
        problem = "the recovered archive does not take a write";
        return found;
    }
    const uint64_t with_more = workload::read_all(archive, &problem);
    const bool journaled = config.enable_wal && config.wal_sync_mode == COMPIO_WAL_SYNC_ALWAYS && config.auto_batch_size == 0;
    if (added && journaled) added->kept_from = rec.position();
    compio_flush(archive);
    if (added && !journaled) added->kept_from = rec.position();
    if (compio_defragment(archive) != COMPIO_SUCCESS) problem = "the recovered archive does not compact, errno " + std::to_string(errno);
    if (problem.empty() && workload::read_all(archive, &problem) != with_more) problem = "compaction changed the recovered contents";
    if (added) {
        added->contents = with_more;
        added->kept_to = rec.position();
    }
    if (compio_remove_file(archive, "after") != COMPIO_SUCCESS && problem.empty()) problem = "the recovered archive does not remove a file";
    if (compio_close_archive(archive) != COMPIO_SUCCESS && problem.empty()) problem = "the recovered archive does not close";
    if (!problem.empty()) return found;
    archive = compio_open_archive(path.c_str(), "r", &config);
    if (!archive) {
        problem = "the recovered archive does not reopen";
        return found;
    }
    if (workload::read_all(archive, &problem) != kept && problem.empty()) problem = "the recovered contents changed after a clean close";
    compio_close_archive(archive);
    return found;
}

int run_seed(uint64_t seed, int ops, uint64_t cuts, uint64_t images, const std::string &sync, fault injected,
             const std::string &dir, bool verbose, report &total) {
    const settings s = make_settings(seed, sync);
    if (verbose) printf("seed %llu: %s\n", static_cast<unsigned long long>(seed), s.text.c_str());
    const std::string work = dir + "/work", image_dir = dir + "/image";
    std::filesystem::create_directory(work);
    std::filesystem::create_directory(image_dir);

    workload load(work, s, seed);
    const bool existing = seed % 3 == 0;
    if (existing) {
        compio_config config = s.config;
        config.enable_wal = false;
        compio_archive *archive = compio_open_archive((work + "/archive").c_str(), "w", &config);
        if (!archive || compio_close_archive(archive) != COMPIO_SUCCESS) return 2;
    }
    rec.start(work, {"archive", "archive.wal"}, injected);
    load.run(ops, existing);
    if (!load.error.empty()) {
        printf("seed %llu: %s (%s)\n", static_cast<unsigned long long>(seed), load.error.c_str(), s.text.c_str());
        return 2;
    }
    rec.stop();
    const std::vector<event> events = std::move(rec.events);
    const disk base = rec.base;

    std::mt19937_64 rng(seed ^ 0x9E3779B97F4A7C15ULL);
    std::vector<size_t> points;
    if (cuts == 0 || cuts >= events.size()) {
        for (size_t i = 0; i <= events.size(); ++i) points.push_back(i);
    } else {
        for (uint64_t i = 0; i < cuts; ++i) points.push_back(rng() % (events.size() + 1));
        std::sort(points.begin(), points.end());
        points.erase(std::unique(points.begin(), points.end()), points.end());
    }

    auto fail = [&](size_t cut, int kind, const std::string &what) {
        ++total.failed;
        if (total.failed <= 20) {
            printf("FAILED seed %llu cut %zu of %zu loss %d: %s\n    %s\n", static_cast<unsigned long long>(seed), cut, events.size(), kind,
                   what.c_str(), s.text.c_str());
        }
    };

    for (const size_t cut : points) {
        ++total.cuts;
        // Marks are made at the end of an event: those at the cut hold already.
        size_t oldest = 0, newest = 0;
        for (const mark &m : load.marks) {
            if (m.at <= cut) oldest = std::max(oldest, m.oldest);
            if (m.at <= cut) newest = std::max(newest, m.newest);
        }
        const pending_log log = replay(base, events, cut);
        std::unordered_set<uint64_t> seen;
        for (uint64_t n = 0; n < images; ++n) {
            const int kind = static_cast<int>(n < 2 ? n : 2 + (n + cut) % (static_cast<uint64_t>(loss::count) - 2));
            const disk image = make_image(log, static_cast<loss>(kind), rng);
            uint64_t id = 7;
            for (const auto &file : image.files) {
                id = hash_bytes(file.data.data(), file.data.size(), id * 31 + file.exists);
            }
            if (!seen.insert(id).second) continue;
            ++total.images;
            alarm(60); // for this image: long workloads are not hangs
            put_image(image_dir, image);
            const std::string path = image_dir + "/archive";

            // A cut that lost nothing equals a kill of the process: the page cache is still there.
            const bool killed = kind == static_cast<int>(loss::nothing);
            const bool twice = killed || rng() % 6 == 0;
            if (twice) rec.start(image_dir, {"archive", "archive.wal"}, injected);
            std::string problem;
            addition after;
            const uint64_t found = recover(path, s.config, oldest == 0, problem, &after);
            std::vector<event> recovery;
            disk recovery_base;
            if (twice) {
                if (problem.empty() && found != 0) problem = rec.mismatch();
                rec.stop();
                recovery = std::move(rec.events);
                recovery_base = rec.base;
            }
            if (!problem.empty()) {
                fail(cut, kind, problem);
                rec.stop();
                return 1; // the failed archive may still hold its file
            }
            if (found == 0) continue; // cut before the archive was first published
            size_t state = load.states.size();
            for (size_t i = newest + 1; i-- > oldest;) {
                if (load.states[i] == found) {
                    state = i;
                    break;
                }
            }
            if (state == load.states.size()) {
                size_t other = 0;
                while (other < load.states.size() && load.states[other] != found) ++other;
                fail(cut, kind,
                     other == load.states.size() ? "contents that never existed"
                                                 : "state " + std::to_string(other) + " instead of " + std::to_string(oldest) + ".." +
                                                       std::to_string(newest));
                continue;
            }
            if (load.states[state] != load.states[newest]) ++total.lost;

            // An archive that had no header yet is created anew, and may be lost the same way again.
            const bool unborn = oldest == 0 && (killed || found == hash_of({}));
            // After a kill the unsynced changes of the first process are still at risk while the
            // archive recovers; after a power cut everything found on the disk is on the disk.
            size_t recovered_from = 0;
            if (killed) {
                recovered_from = cut;
                recovery.insert(recovery.begin(), events.begin(), events.begin() + static_cast<std::ptrdiff_t>(cut));
                recovery_base = base;
            }
            for (int second = 0; twice && second < 6; ++second) {
                // The points where a promise starts and ends to hold are the interesting ones.
                const size_t again = second == 0   ? recovered_from + after.kept_from
                                     : second == 1 ? recovered_from + after.kept_to
                                                   : recovered_from + rng() % (recovery.size() - recovered_from + 1);
                const pending_log rest = replay(recovery_base, recovery, again);
                const int second_kind = second < 2 ? static_cast<int>(loss::everything) : static_cast<int>(rng() % static_cast<uint64_t>(loss::count));
                put_image(image_dir, make_image(rest, static_cast<loss>(second_kind), rng));
                ++total.second_cuts;
                std::string second_problem;
                const uint64_t second_found = recover(path, s.config, unborn && again != recovery.size(), second_problem);
                if (!second_problem.empty()) {
                    fail(cut, kind, "after a second cut at " + std::to_string(again) + " loss " + std::to_string(second_kind) + ": " + second_problem);
                    return 1;
                }
                // The file "after" may be there, empty or complete.
                const bool added = again >= recovered_from + after.kept_from && again <= recovered_from + after.kept_to;
                bool allowed = second_found == after.contents || (!added && second_found == found) ||
                               (unborn && !added && again != recovery.size() && second_found == 0);
                for (size_t i = oldest; killed && !added && again != recovery.size() && i <= newest && !allowed; ++i) {
                    allowed = second_found == load.states[i];
                }
                if (!allowed) {
                    fail(cut, kind, "a second cut during recovery changed the contents");
                }
            }
        }
    }
    return total.failed ? 1 : 0;
}

} // namespace

int main(int argc, char **argv) {
    std::map<std::string, std::string> options{{"seeds", "20"}, {"seed", "1"},     {"ops", "40"},     {"cuts", "150"},   {"images", "8"},
                                               {"sync", "any"}, {"fault", "none"}, {"dir", ""}, {"verbose", "0"}};
    for (int i = 1; i < argc; ++i) {
        const std::string argument = argv[i];
        const auto equals = argument.find('=');
        const std::string key = argument.substr(0, 2) == "--" && equals != std::string::npos ? argument.substr(2, equals - 2) : "";
        if (!options.count(key)) {
            fprintf(stderr, "unknown option %s\n", argument.c_str());
            return 2;
        }
        options[key] = argument.substr(equals + 1);
    }
    const std::map<std::string, fault> faults{{"none", fault::none},
                                              {"no-data-sync", fault::no_data_sync},
                                              {"no-journal-sync", fault::no_journal_sync},
                                              {"no-directory-sync", fault::no_directory_sync},
                                              {"late-data", fault::late_data}};
    if (!faults.count(options["fault"])) return 2;
    std::string root = options["dir"].empty() ? std::filesystem::temp_directory_path().string() : options["dir"];
    root += "/power-loss-XXXXXX";
    if (!mkdtemp(root.data())) return 2;

    const uint64_t first = std::stoull(options["seed"]), seeds = std::stoull(options["seeds"]);
    report total;
    int result = 0;
    for (uint64_t seed = first; seed < first + seeds; ++seed) {
        // A child per workload: a crash or a hang of the library is a result, not the end of the run.
        int pipe_ends[2];
        if (pipe(pipe_ends) != 0) return 2;
        fflush(stdout);
        const pid_t child = fork();
        if (child < 0) return 2;
        if (child == 0) {
            close(pipe_ends[0]);
            alarm(60);
            const std::string dir = root + "/" + std::to_string(seed);
            std::filesystem::create_directory(dir);
            report one;
            int code = 2;
            try {
                code = run_seed(seed, std::stoi(options["ops"]), std::stoull(options["cuts"]), std::stoull(options["images"]),
                                options["sync"], faults.at(options["fault"]), dir, options["verbose"] == "1", one);
            } catch (const std::exception &e) {
                printf("seed %llu: %s\n", static_cast<unsigned long long>(seed), e.what());
            }
            __real_fflush(stdout);
            if (write(pipe_ends[1], &one, sizeof(one)) != static_cast<ssize_t>(sizeof(one))) _exit(2);
            _exit(code); // streams of killed processes are still open: do not flush them
        }
        close(pipe_ends[1]);
        report one;
        const bool reported = read(pipe_ends[0], &one, sizeof(one)) == static_cast<ssize_t>(sizeof(one));
        close(pipe_ends[0]);
        int status = 0;
        waitpid(child, &status, 0);
        if (reported) {
            total.cuts += one.cuts;
            total.images += one.images;
            total.second_cuts += one.second_cuts;
            total.failed += one.failed;
            total.lost += one.lost;
        }
        if (!WIFEXITED(status)) {
            printf("FAILED seed %llu: the library died with signal %d\n", static_cast<unsigned long long>(seed), WTERMSIG(status));
            ++total.failed;
            result = std::max(result, 1);
        } else {
            result = std::max(result, WEXITSTATUS(status));
        }
        std::error_code ignored;
        std::filesystem::remove_all(root + "/" + std::to_string(seed), ignored);
    }
    std::error_code ignored;
    std::filesystem::remove_all(root, ignored);
    printf("workloads %llu, cuts %llu, images %llu, second cuts %llu, older than the last operation %llu, failed %llu\n",
           static_cast<unsigned long long>(seeds), static_cast<unsigned long long>(total.cuts), static_cast<unsigned long long>(total.images),
           static_cast<unsigned long long>(total.second_cuts), static_cast<unsigned long long>(total.lost),
           static_cast<unsigned long long>(total.failed));
    return result;
}
