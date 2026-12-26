// One call of the library to the system, or every one after a random moment, fails. Whatever the
// library reports, the archive opened again must hold the state after some operation, not older than
// the last confirmed publication, and exactly the last one if the close succeeded.
#include "stress.hpp"

#include <cerrno>

namespace stress {

namespace {

struct history {
    std::vector<bytes> states;
    size_t published = 0;
    bytes model, before_transaction;
    bytes attempted; // what the failed call would have left
    bool transaction = false, failed = false;

    void publish() { published = states.size() - 1; }
};

void change(compio_file *file, generator &r, history &h) {
    const size_t at = below(r, h.model.size() + 1), size = 1 + below(r, 5000);
    const uint64_t action = below(r, 14);
    bytes data = random_bytes(r, size), next = h.model;
    uint64_t expected = size, got = 0;
    call([&] { return compio_seek(file, static_cast<int64_t>(at), COMPIO_SEEK_SET); });
    if (action < 7) {
        got = call([&] { return compio_write(data.data(), size, file); });
        model_write(next, at, data);
    } else if (action < 11) {
        got = call([&] { return compio_insert(data.data(), size, file); });
        model_insert(next, at, data);
    } else {
        expected = std::min(size, h.model.size() - at);
        got = call([&] { return compio_erase(expected, file); });
        model_erase(next, at, expected);
    }
    if (got == expected) {
        h.model = next;
    } else {
        REQUIRE(faults::fired());
        REQUIRE(got < expected);
        h.failed = true;
        h.attempted = next;
        if (got > 0 && action < 7) { // a write may end early
            data.resize(got);
            model_write(h.model, at, data);
        }
        if (!h.transaction) h.states.push_back(next); // it may turn up after all, from the journal
    }
    if (!h.transaction) h.states.push_back(h.model);
}

void check_kill(const std::string &path, const compio_config &config, const bytes &expected) {
    const std::string copy = path + "_killed";
    faults::disarm();
    copy_archive(path, copy);
    compio_archive *archive = compio_open_archive(copy.c_str(), "r+", &config);
    REQUIRE(archive);
    REQUIRE(contents(archive, "f") == expected);
    REQUIRE(compio_close_archive(archive) == 0);
    remove_archive(copy);
    faults::rearm();
}

// The archive is opened while reads fail: it is refused or complete.
void open_with_failure(const std::string &path, const compio_config &config, generator &r, const bytes &expected) {
    faults::arm(one_in(r, 3) ? static_cast<unsigned>(faults::memory) : faults::read | faults::seek,
                static_cast<long>(below(r, 150)), false, EIO);
    compio_archive *archive = call([&] { return compio_open_archive(path.c_str(), "r+", &config); });
    REQUIRE(archive || faults::fired());
    faults::disarm();
    if (!archive) return;
    REQUIRE(contents(archive, "f") == expected);
    REQUIRE(compio_close_archive(archive) == 0);
}

} // namespace

void failures(const std::string &path, uint64_t seed) {
    generator r(seed);
    const compio_config config = random_config(r);
    compio_archive *archive = compio_open_archive(path.c_str(), "w", &config);
    REQUIRE(archive);
    compio_file *file = compio_open_file("f", archive);
    REQUIRE(file);
    history h;
    h.model = random_bytes(r, 1 + below(r, 60000));
    REQUIRE(compio_write(h.model.data(), h.model.size(), file) == h.model.size());
    REQUIRE(compio_flush(archive) == 0);
    h.states.push_back(h.model);

    const uint64_t choice = below(r, 10);
    const unsigned kinds = choice < 4 ? static_cast<unsigned>(faults::any_io) : choice < 7 ? static_cast<unsigned>(faults::memory)
                                                                                            : 1u << below(r, 6);
    const long moment = static_cast<long>(below(r, choice < 4 ? 1500 : choice < 7 ? 6000 : 200));
    faults::arm(kinds, moment, one_in(r, 3), kinds == faults::memory ? ENOMEM : one_in(r, 2) ? EIO : ENOSPC);
    for (int i = 0; i < 60 && !h.failed; ++i) {
        const uint64_t action = below(r, 20);
        bool succeeded = true;
        if (action < 14) {
            change(file, r, h);
        } else if (action < 15) {
            const size_t at = below(r, h.model.size() + 1), size = 1 + below(r, 5000);
            const size_t expected = std::min(size, h.model.size() - at);
            bytes data(size);
            call([&] { return compio_seek(file, static_cast<int64_t>(at), COMPIO_SEEK_SET); });
            const uint64_t got = call([&] { return compio_read(data.data(), size, file); });
            REQUIRE(got <= expected);
            REQUIRE(got == expected || faults::fired());
            REQUIRE(std::equal(data.begin(), data.begin() + static_cast<ptrdiff_t>(got),
                               h.model.begin() + static_cast<ptrdiff_t>(at)));
        } else if (action < 16) {
            const bool flushed = call([&] { return compio_flush(archive); }) == 0;
            REQUIRE(flushed || faults::fired());
            if (flushed) {
                if (!h.transaction) h.publish();
                check_kill(path, config, h.transaction ? h.before_transaction : h.model);
            }
        } else if (h.transaction) {
            if (one_in(r, 3)) {
                // An open handle is allowed: the file existed before.
                succeeded = call([&] { return compio_abort_transaction(archive); }) == 0;
                h.model = h.before_transaction;
            } else {
                h.states.push_back(h.model);
                succeeded = call([&] { return compio_commit_transaction(archive); }) == 0;
                if (succeeded) h.publish();
            }
            h.transaction = false;
        } else if (action < 17) {
            succeeded = call([&] { return compio_defragment(archive); }) == 0;
            if (succeeded) h.publish();
        } else {
            succeeded = call([&] { return compio_begin_transaction(archive); }) == 0;
            if (succeeded) {
                h.transaction = true;
                h.before_transaction = h.model;
                h.publish();
            }
        }
        if (!succeeded) {
            REQUIRE(faults::fired());
            h.failed = true;
        }
    }
    if (one_in(r, 2)) faults::disarm();
    if (h.transaction) h.model = h.before_transaction; // the close drops it
    call([&] { return compio_close_file(file); });
    const bool closed = call([&] { return compio_close_archive(archive); }) == 0;
    const bool fired = faults::fired();
    faults::disarm();
    REQUIRE(closed || fired);

    archive = compio_open_archive(path.c_str(), "r+", &config);
    REQUIRE(archive);
    const bytes found = contents(archive, "f");
    if (closed) {
        // A call that reports a failure may still have taken effect.
        REQUIRE(found == h.model || (h.failed && found == h.attempted));
    } else {
        REQUIRE(std::find(h.states.begin() + static_cast<ptrdiff_t>(h.published), h.states.end(), found) != h.states.end());
    }
    REQUIRE(compio_defragment(archive) == 0);
    REQUIRE(contents(archive, "f") == found);

    // Leaves a journal with operations to repeat, if there is one.
    file = compio_open_file("f", archive);
    REQUIRE(file);
    bytes last = found;
    const bytes more = random_bytes(r, 1 + below(r, 3000));
    REQUIRE(compio_insert(more.data(), more.size(), file) == more.size());
    model_insert(last, 0, more);
    REQUIRE(compio_close_file(file) == 0);
    if (!config.enable_wal || config.wal_sync_mode == COMPIO_WAL_SYNC_OFF) REQUIRE(compio_flush(archive) == 0);
    const std::string copy = path + "_killed";
    copy_archive(path, copy);
    REQUIRE(compio_close_archive(archive) == 0);
    for (int i = 0; i < 3; ++i) open_with_failure(copy, config, r, last);
    archive = compio_open_archive(copy.c_str(), "r+", &config);
    REQUIRE(archive);
    REQUIRE(contents(archive, "f") == last);
    REQUIRE(compio_close_archive(archive) == 0);
    remove_archive(copy);
}

} // namespace stress
