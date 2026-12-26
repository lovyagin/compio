// Kills a writer that stores versions of one file with deduplication at a random moment and
// checks that the archive recovers. Version k is a function of k, so every file left behind can
// be checked in full: it must hold a prefix of its version. The recovered archive must then
// compact, lose half of its files without harm to the rest, and shrink once all are removed.
//
// usage: dedup_kill <trials> <wal_sync_mode 0|1|2> <max_delay_ms>
// Exit code: 0 all trials recovered, 1 a trial failed, 2 setup error.

#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <random>
#include <string>
#include <vector>

#include "compio.h"
#include "compio/compio_file.hpp"
#include "compio/file.hpp"

namespace {

constexpr int LIVE_VERSIONS = 6;

std::vector<uint8_t> version(int k) {
    std::mt19937 base(1);
    std::vector<uint8_t> data(120000);
    for (auto &byte : data) byte = static_cast<uint8_t>('a' + (base() >> 28));
    std::mt19937 edits(static_cast<uint32_t>(k) + 100);
    for (int i = 0; i < 4; ++i) {
        const auto at = data.begin() + static_cast<std::ptrdiff_t>(edits() % (data.size() - 1000));
        if (edits() % 2) data.insert(at, 1 + edits() % 500, static_cast<uint8_t>(k));
        else data.erase(at, at + 1 + static_cast<std::ptrdiff_t>(edits() % 500));
    }
    return data;
}

std::string name_of(int k) { return "v" + std::to_string(k); }

[[noreturn]] void run_writer(const char *path, const compio_config *cfg, uint32_t seed, int ready_fd) {
    compio_archive *ar = compio_open_archive(path, "r+", cfg);
    if (!ar) _exit(11);
    std::mt19937 rng(seed);
    if (write(ready_fd, "r", 1) != 1) _exit(12);
    for (int k = 0;; ++k) {
        const auto data = version(k);
        compio_file *file = compio_open_file(name_of(k).c_str(), ar);
        if (!file) _exit(13);
        for (size_t pos = 0; pos < data.size();) {
            const size_t size = std::min<size_t>(1 + rng() % 30000, data.size() - pos);
            if (compio_write(&data[pos], size, file) != size) _exit(14);
            pos += size;
        }
        if (compio_close_file(file) != 0) _exit(15);
        if (k >= LIVE_VERSIONS && compio_remove_file(ar, name_of(k - LIVE_VERSIONS).c_str()) != 0) _exit(16);
        const uint32_t action = rng() % 8;
        if (action < 2) compio_flush(ar);
        if (action == 2 && compio_defragment(ar) != COMPIO_SUCCESS) _exit(17);
        if (action == 3) { // left to be undone
            if (compio_begin_transaction(ar) != 0) _exit(18);
            if (k > 0 && compio_remove_file(ar, name_of(k).c_str()) != 0) _exit(19);
            if (compio_abort_transaction(ar) != 0) _exit(20);
        }
    }
}

bool holds_prefix(compio_archive *ar, const std::string &name) {
    const auto expected = version(std::atoi(name.c_str() + 1));
    compio_file *file = compio_open_file(name.c_str(), ar);
    if (!file) return false;
    std::vector<uint8_t> back(compio_get_size(file));
    const bool read = compio_read(back.data(), back.size(), file) == back.size();
    compio_close_file(file);
    return read && back.size() <= expected.size() && std::equal(back.begin(), back.end(), expected.begin());
}

std::string verify(const char *path, const compio_config *cfg, size_t &files) {
    compio_archive *ar = compio_open_archive(path, "r+", cfg);
    if (!ar) return "does not open";
    std::vector<std::string> names;
    for (const auto &entry : readonly(ar->header, compio::header)->ftable.files) names.emplace_back(entry.name);
    files += names.size();
    std::string problem;
    auto check_all = [&](const char *when) {
        for (const auto &name : names) {
            if (problem.empty() && !holds_prefix(ar, name)) problem = name + " is damaged " + when;
        }
    };
    check_all("after recovery");
    if (problem.empty() && compio_defragment(ar) != COMPIO_SUCCESS) problem = "does not compact";
    check_all("after compaction");
    for (size_t i = 0; problem.empty() && i < names.size() / 2; ++i) {
        if (compio_remove_file(ar, names[i].c_str()) != 0) problem = "a file cannot be removed";
    }
    names.erase(names.begin(), names.begin() + static_cast<std::ptrdiff_t>(names.size() / 2));
    if (problem.empty() && compio_defragment(ar) != COMPIO_SUCCESS) problem = "does not compact again";
    check_all("after the removal of others");
    for (const auto &name : names) {
        if (problem.empty() && compio_remove_file(ar, name.c_str()) != 0) problem = "a file cannot be removed";
    }
    if (problem.empty() && compio_defragment(ar) != COMPIO_SUCCESS) problem = "does not compact when empty";
    if (compio_close_archive(ar) != 0 && problem.empty()) problem = "does not close";
    struct stat info;
    if (problem.empty() && (stat(path, &info) != 0 || info.st_size > 60000)) problem = "leaks space";
    return problem;
}

} // namespace

int main(int argc, char **argv) {
    if (argc != 4) {
        std::fprintf(stderr, "usage: %s <trials> <wal_sync_mode 0|1|2> <max_delay_ms>\n", argv[0]);
        return 2;
    }
    const int trials = std::atoi(argv[1]);
    const int mode = std::atoi(argv[2]);
    const int max_delay_ms = std::max(1, std::atoi(argv[3]));

    const char *tmp = std::getenv("TMPDIR");
    std::string path = std::string(tmp ? tmp : "/tmp") + "/dedup_kill_XXXXXX";
    const int fd = mkstemp(path.data());
    if (fd < 0) return 2;
    close(fd);
    const std::string wal = path + ".wal";

    compio_config cfg;
    compio_build_default_config(&cfg);
    cfg.wal_sync_mode = static_cast<compio_wal_sync_mode>(mode);
    cfg.deduplicate = true;
    cfg.block_size = 2048;
    cfg.cache_size__blocks = 16;
    cfg.b_tree_degree = 4;

    std::mt19937 rng(4242 + static_cast<uint32_t>(mode));
    int failed = 0;
    size_t files = 0;
    for (int t = 0; t < trials; ++t) {
        remove(path.c_str());
        remove(wal.c_str());
        compio_archive *ar = compio_open_archive(path.c_str(), "w", &cfg);
        if (!ar) return 2;
        compio_close_archive(ar);

        int ready[2];
        if (pipe(ready) != 0) return 2;
        const pid_t pid = fork();
        if (pid < 0) return 2;
        if (pid == 0) {
            close(ready[0]);
            run_writer(path.c_str(), &cfg, static_cast<uint32_t>(rng()), ready[1]);
        }
        close(ready[1]);
        char signal_byte;
        const bool started = read(ready[0], &signal_byte, 1) == 1;
        close(ready[0]);
        if (started) usleep(1000 + rng() % (static_cast<unsigned>(max_delay_ms) * 1000));
        kill(pid, SIGKILL);
        int status = 0;
        waitpid(pid, &status, 0);
        std::string problem;
        if (!started || !WIFSIGNALED(status)) problem = "the writer stopped by itself, status " + std::to_string(status);
        else problem = verify(path.c_str(), &cfg, files);
        if (!problem.empty()) {
            std::printf("trial %d: %s\n", t, problem.c_str());
            ++failed;
        }
    }
    remove(path.c_str());
    remove(wal.c_str());
    std::printf("wal_sync_mode=%d trials=%d files=%zu failed=%d\n", mode, trials, files, failed);
    return failed == 0 ? 0 : 1;
}
