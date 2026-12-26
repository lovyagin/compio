#include <gtest/gtest.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <new>
#include <string>
#include <vector>

#include "compio.h"
#include "test_util.hpp"

namespace {

// Fails one allocation, after `skip` others. Every later one works again.
struct failing_allocation {
    bool armed = false;
    int skip = 0;
    bool hit = false;
} failing;

bool fails() {
    if (!failing.armed || failing.hit || failing.skip-- > 0) return false;
    failing.hit = true;
    return true;
}

} // namespace

// Inlined, they look like a mismatched pair to GCC.
#if defined(__GNUC__)
#define COMPIO_TEST_NOINLINE __attribute__((noinline))
#else
#define COMPIO_TEST_NOINLINE
#endif

COMPIO_TEST_NOINLINE void *operator new(size_t size) {
    void *p = fails() ? nullptr : std::malloc(size ? size : 1);
    if (!p) throw std::bad_alloc();
    return p;
}
COMPIO_TEST_NOINLINE void *operator new(size_t size, const std::nothrow_t &) noexcept {
    return fails() ? nullptr : std::malloc(size ? size : 1);
}
COMPIO_TEST_NOINLINE void operator delete(void *p) noexcept { std::free(p); }
COMPIO_TEST_NOINLINE void operator delete(void *p, size_t) noexcept { std::free(p); }

class OutOfMemoryTest : public ::testing::TestWithParam<bool> {
protected:
    char fn[256];
    compio_config config;
    std::vector<uint8_t> before;

    void SetUp() override {
        generate_tmp_fn(fn, sizeof(fn));
        compio_build_default_config(&config);
        config.enable_wal = GetParam();
        config.wal_sync_mode = COMPIO_WAL_SYNC_OFF;
        config.block_size = 256;
        config.block_size__minimum = 128;
        config.block_size__maximum = 512;
        config.b_tree_degree = 2;
        config.cache_size__blocks = 8;
        config.cache_size__nodes = 4;
        config.compression_threads = 1;
        config.auto_batch_size = 0;
        for (size_t i = 0; i < 6000; ++i) before.push_back(static_cast<uint8_t>(i * i >> 3));
    }
    void TearDown() override {
        failing = {};
        remove(fn);
        remove((std::string(fn) + ".wal").c_str());
    }

    void create() {
        compio_archive *archive = compio_open_archive(fn, "w", &config);
        ASSERT_NE(archive, nullptr);
        compio_file *file = compio_open_file("a", archive);
        ASSERT_EQ(compio_write(before.data(), before.size(), file), before.size());
        compio_close_file(file);
        ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    }

    std::vector<uint8_t> contents() {
        compio_archive *archive = compio_open_archive(fn, "r+", &config);
        EXPECT_NE(archive, nullptr);
        if (!archive) return {};
        compio_file *file = compio_open_file("a", archive);
        std::vector<uint8_t> data(compio_get_size(file));
        EXPECT_EQ(compio_read(data.data(), data.size(), file), data.size());
        compio_close_file(file);
        EXPECT_EQ(compio_defragment(archive), COMPIO_SUCCESS);
        compio_close_archive(archive);
        return data;
    }

    // Runs the call with every allocation of it failing in turn. It returns whether it succeeded.
    void sweep(const std::vector<uint8_t> &after, const std::function<bool(compio_archive *, compio_file *)> &call) {
        int skip = 0;
        for (bool hit = true; hit; ++skip) {
            create();
            compio_archive *archive = compio_open_archive(fn, "r+", &config);
            ASSERT_NE(archive, nullptr);
            compio_file *file = compio_open_file("a", archive);
            ASSERT_NE(file, nullptr);
            ASSERT_EQ(compio_seek(file, 1000, COMPIO_SEEK_SET), 0);
            errno = 0;
            failing = {true, skip, false};
            const bool done = call(archive, file);
            hit = failing.hit;
            const int error = errno;
            failing = {};
            if (!done) { EXPECT_EQ(error, ENOMEM) << skip; }
            EXPECT_TRUE(done || hit) << skip;
            compio_close_file(file);
            const bool closed = compio_close_archive(archive) == COMPIO_SUCCESS;
            const auto found = contents();
            EXPECT_TRUE(found == after || (found == before && !(done && closed))) << skip;
            if (HasFailure()) return;
        }
        EXPECT_GT(skip, 3);
    }
};

TEST_P(OutOfMemoryTest, ChangeFailsAsAWhole) {
    const std::vector<uint8_t> more(900, 'x');
    auto after = before;
    after.insert(after.begin() + 1000, more.begin(), more.end());
    sweep(after, [&](compio_archive *, compio_file *file) { return compio_insert(more.data(), more.size(), file) == more.size(); });
    after = before;
    after.erase(after.begin() + 1000, after.begin() + 1900);
    sweep(after, [&](compio_archive *, compio_file *file) { return compio_erase(900, file) == 900; });
    after = before;
    std::copy(more.begin(), more.end(), after.begin() + 1000);
    sweep(after, [&](compio_archive *, compio_file *file) { return compio_write(more.data(), more.size(), file) == more.size(); });
}

// The index may be changed halfway, so what it leads to is not the contents of any moment.
TEST_P(OutOfMemoryTest, NothingIsReadAfterAnInterruptedChange) {
    bool interrupted = false;
    for (int skip = 0; skip < 200; ++skip) {
        create();
        compio_archive *archive = compio_open_archive(fn, "r+", &config);
        ASSERT_NE(archive, nullptr);
        compio_file *file = compio_open_file("a", archive);
        ASSERT_NE(file, nullptr);
        ASSERT_EQ(compio_seek(file, 1000, COMPIO_SEEK_SET), 0);
        failing = {true, skip, false};
        const bool erased = compio_erase(900, file) == 900;
        const bool hit = failing.hit;
        failing = {};
        if (!erased) {
            interrupted = true;
            uint8_t byte;
            compio_seek(file, 0, COMPIO_SEEK_SET);
            errno = 0;
            EXPECT_EQ(compio_read(&byte, 1, file), 0u) << skip;
            EXPECT_EQ(errno, EIO) << skip;
        }
        compio_close_file(file);
        compio_close_archive(archive);
        if (!hit) break;
    }
    EXPECT_TRUE(interrupted);
}

TEST_P(OutOfMemoryTest, OtherCallsKeepTheContents) {
    sweep(before, [](compio_archive *archive, compio_file *) { return compio_defragment(archive) == COMPIO_SUCCESS; });
    sweep(before, [&](compio_archive *, compio_file *file) {
        static uint8_t data[2000];
        return compio_read(data, sizeof(data), file) == sizeof(data);
    });
    sweep(before, [](compio_archive *archive, compio_file *) {
        if (compio_begin_transaction(archive) != COMPIO_SUCCESS) return false;
        compio_file *file = compio_open_file("b", archive);
        if (!file) return false;
        const bool written = compio_write("data", 4, file) == 4;
        compio_close_file(file);
        return compio_abort_transaction(archive) == COMPIO_SUCCESS && written;
    });
}

TEST_P(OutOfMemoryTest, OpenAndCloseReportIt) {
    int skip = 0;
    for (bool hit = true; hit; ++skip) {
        create();
        errno = 0;
        failing = {true, skip, false};
        compio_archive *archive = compio_open_archive(fn, "r+", &config);
        const int error = errno;
        const bool closed = archive && compio_close_archive(archive) == COMPIO_SUCCESS;
        hit = failing.hit;
        failing = {};
        if (!archive) { EXPECT_EQ(error, ENOMEM) << skip; }
        EXPECT_TRUE(closed || hit) << skip;
        EXPECT_TRUE(contents() == before) << skip;
        if (HasFailure()) return;
    }
    EXPECT_GT(skip, 10);
}

INSTANTIATE_TEST_SUITE_P(Journal, OutOfMemoryTest, ::testing::Bool(),
                         [](const auto &info) { return info.param ? "on" : "off"; });
