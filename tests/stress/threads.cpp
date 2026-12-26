// Threads that edit files of their own while others flush, compact, recompress, create and remove files,
// first without failures, then with one call or allocation failing at a random moment.
#include "stress.hpp"

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <memory>
#include <thread>

namespace stress {

namespace {

constexpr size_t editors = 4;

std::string own_name(size_t thread) { return "own" + std::to_string(thread); }

struct editor {
    std::vector<bytes> states;     // of its file, after every operation; the last may be of a failed one
    std::atomic<size_t> done{0};   // last state a call has confirmed
    size_t published = 0;          // last state known to be in the file
};

void edit(compio_archive *archive, editor &e, size_t thread, uint64_t seed, int steps) {
    faults::test_thread();
    generator r(seed * 100 + thread);
    compio_file *file = call([&] { return compio_open_file(own_name(thread).c_str(), archive); });
    if (!file) {
        REQUIRE(faults::fired());
        return;
    }
    for (int i = 0; i < steps; ++i) {
        const bytes &model = e.states.back();
        bytes next = model;
        const size_t at = below(r, model.size() + 1), size = 1 + below(r, 3000);
        const uint64_t action = below(r, 10);
        bytes data = random_bytes(r, size);
        uint64_t expected = size, got = 0;
        errno = 0;
        call([&] { return compio_seek(file, static_cast<int64_t>(at), COMPIO_SEEK_SET); });
        if (action < 4) {
            got = call([&] { return compio_write(data.data(), size, file); });
            model_write(next, at, data);
        } else if (action < 6) {
            got = call([&] { return compio_insert(data.data(), size, file); });
            model_insert(next, at, data);
        } else if (action < 7) {
            expected = std::min(size, model.size() - at);
            got = call([&] { return compio_erase(expected, file); });
            model_erase(next, at, expected);
        } else {
            expected = std::min(size, model.size() - at);
            got = call([&] { return compio_read(data.data(), size, file); });
            REQUIRE(got <= expected);
            REQUIRE(std::equal(data.begin(), data.begin() + static_cast<ptrdiff_t>(got),
                               model.begin() + static_cast<ptrdiff_t>(at)));
            REQUIRE(got == expected || faults::fired());
            continue;
        }
        if (got != expected) {
            REQUIRE(faults::fired());
            REQUIRE(got < expected);
            if (got > 0) { // a write may end early; the rest did not happen
                bytes part = model;
                data.resize(got);
                model_write(part, at, data);
                e.states.push_back(part);
            }
            e.states.push_back(next); // it may turn up after all, from the journal
            break;
        }
        e.states.push_back(next);
        e.done = e.states.size() - 1;
    }
    const int closed = call([&] { return compio_close_file(file); });
    REQUIRE(closed == 0 || faults::fired());
}

void run(const std::string &path, uint64_t seed, bool failing) {
    generator r(seed);
    const compio_config config = random_config(r);
    compio_archive *archive = compio_open_archive(path.c_str(), "w", &config);
    REQUIRE(archive);
    std::array<editor, editors> all;
    for (size_t t = 0; t < editors; ++t) {
        compio_file *file = compio_open_file(own_name(t).c_str(), archive);
        REQUIRE(file);
        const bytes data = random_bytes(r, 3000 + below(r, 9000));
        REQUIRE(compio_write(data.data(), data.size(), file) == data.size());
        REQUIRE(compio_close_file(file) == 0);
        all[t].states.reserve(200);
        all[t].states.push_back(data);
    }
    REQUIRE(compio_flush(archive) == 0);
    if (failing) {
        const unsigned kinds = one_in(r, 2) ? static_cast<unsigned>(faults::memory) : one_in(r, 2) ? faults::any_io : 1u << below(r, 6);
        faults::arm(kinds, static_cast<long>(below(r, kinds == faults::memory || kinds == faults::any_io ? 4000 : 500)), one_in(r, 4),
                    kinds == faults::memory ? ENOMEM : one_in(r, 2) ? EIO : ENOSPC);
    }

    std::atomic<bool> stop{false};
    std::vector<std::thread> workers;
    for (size_t t = 0; t < editors; ++t) {
        workers.emplace_back([&, t] { edit(archive, all[t], t, seed, failing ? 30 : 80); });
    }
    std::thread keeper([&] {
        faults::test_thread();
        generator q(seed ^ 77);
        while (!stop) {
            std::array<size_t, editors> before;
            for (size_t t = 0; t < editors; ++t) before[t] = all[t].done;
            const uint64_t action = below(q, 8);
            bool published = false, succeeded = false;
            if (action < 4) {
                published = succeeded = call([&] { return compio_flush(archive); }) == 0;
            } else if (action < 6) {
                errno = 0;
                published = succeeded = call([&] { return compio_defragment(archive); }) == 0;
                // A thread may start an automatic batch between two steps of the call.
                if (!succeeded && errno == EBUSY) succeeded = true;
            } else if (action < 7) {
                compio_compressor compressor;
                compio_build_compressor_by_type(&compressor, static_cast<compio_compression_type>(1 + below(q, 5)));
                succeeded = call([&] { return compio_set_compressor(archive, &compressor); }) == 0;
                if (succeeded && one_in(q, 4)) succeeded = call([&] { return compio_recompress(archive, nullptr); }) == 0;
            } else {
                compio_fragmentation_stats stats;
                succeeded = call([&] { return compio_get_fragmentation_stats(archive, &stats); }) == 0;
            }
            REQUIRE(succeeded || faults::fired());
            if (published) {
                for (size_t t = 0; t < editors; ++t) all[t].published = before[t];
            }
            std::this_thread::sleep_for(std::chrono::microseconds(300));
        }
    });
    std::thread maker([&] {
        faults::test_thread();
        generator q(seed ^ 99);
        while (!stop) {
            const bytes data = random_bytes(q, 1 + below(q, 4000));
            const bool made = call([&] {
                compio_file *file = compio_open_file("temporary", archive);
                if (!file) return false;
                const bool written = compio_write(data.data(), data.size(), file) == data.size();
                return (compio_close_file(file) == 0) & written && compio_remove_file(archive, "temporary") == 0;
            });
            REQUIRE(made || faults::fired());
            std::this_thread::sleep_for(std::chrono::microseconds(200));
        }
    });
    for (auto &worker : workers) worker.join();
    stop = true;
    keeper.join();
    maker.join();

    const bool closed = call([&] { return compio_close_archive(archive); }) == 0;
    const bool fired = faults::fired();
    faults::disarm();
    REQUIRE(closed || fired);
    archive = compio_open_archive(path.c_str(), "r+", &config);
    REQUIRE(archive);
    for (size_t t = 0; t < editors; ++t) {
        const bytes found = contents(archive, own_name(t));
        size_t state = all[t].states.size();
        while (state > 0 && all[t].states[state - 1] != found) --state;
        if (state == 0) fail("file %zu holds contents that never existed (closed %d)", t, closed);
        if (state - 1 < all[t].published) fail("file %zu is older than a successful publication", t);
        if (closed && state - 1 < all[t].done) fail("file %zu lost a change although the close succeeded", t);
    }
    REQUIRE(compio_defragment(archive) == 0);
    REQUIRE(compio_close_archive(archive) == 0);
}

} // namespace

void threads(const std::string &path, uint64_t seed) { run(path, seed, false); }
void failures_in_threads(const std::string &path, uint64_t seed) { run(path, seed, true); }

} // namespace stress
