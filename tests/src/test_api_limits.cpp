#include <gtest/gtest.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <string>
#include <utility>

#include "compio.h"
#include "compio/file.hpp"
#include "test_util.hpp"

class ApiLimitsTest : public ::testing::Test {
protected:
    char fn[256];

    void SetUp() override { generate_tmp_fn(fn, sizeof(fn)); }
    void TearDown() override {
        remove(fn);
        remove((std::string(fn) + ".wal").c_str());
    }

    compio_archive *open(const char *mode) {
        compio_config cfg;
        compio_build_default_config(&cfg);
        cfg.max_files = 16;
        return compio_open_archive(fn, mode, &cfg);
    }
};

TEST_F(ApiLimitsTest, LongestNameIsFieldSizeMinusOne) {
    compio_archive *ar = open("w");
    ASSERT_NE(ar, nullptr);

    const std::string longest(COMPIO_FNAME_MAX_SIZE - 1, 'a');
    compio_file *f = compio_open_file(longest.c_str(), ar);
    ASSERT_NE(f, nullptr);
    compio_close_file(f);

    // One character more used to be cut silently and alias the file above.
    const std::string too_long = longest + "b";
    errno = 0;
    EXPECT_EQ(compio_open_file(too_long.c_str(), ar), nullptr);
    EXPECT_EQ(errno, ENAMETOOLONG);

    errno = 0;
    EXPECT_NE(compio_remove_file(ar, too_long.c_str()), 0);
    EXPECT_EQ(errno, ENAMETOOLONG);

    EXPECT_EQ(compio_remove_file(ar, longest.c_str()), 0);
    compio_close_archive(ar);
}

TEST_F(ApiLimitsTest, SeekRejectsWhatItCannotReach) {
    compio_archive *ar = open("w");
    ASSERT_NE(ar, nullptr);
    compio_file *f = compio_open_file("a", ar);
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(compio_write("0123456789", 10, f), 10u);
    ASSERT_EQ(compio_seek(f, 4, COMPIO_SEEK_SET), 0);

    auto rejected = [&](int64_t offset, uint8_t origin) {
        errno = 0;
        return compio_seek(f, offset, origin) == -1 && errno == EINVAL && compio_tell(f) == 4;
    };
    EXPECT_TRUE(rejected(0, 3));
    EXPECT_TRUE(rejected(-1, COMPIO_SEEK_SET));
    EXPECT_TRUE(rejected(-5, COMPIO_SEEK_CUR));
    EXPECT_TRUE(rejected(-11, COMPIO_SEEK_END));
    EXPECT_TRUE(rejected(INT64_MIN, COMPIO_SEEK_CUR));
    EXPECT_TRUE(rejected(INT64_MAX, COMPIO_SEEK_CUR));
    EXPECT_TRUE(rejected(INT64_MAX, COMPIO_SEEK_END));
    EXPECT_EQ(compio_seek(f, -4, COMPIO_SEEK_CUR), 0);
    EXPECT_EQ(compio_tell(f), 0u);
    EXPECT_EQ(compio_seek(f, -10, COMPIO_SEEK_END), 0);
    EXPECT_EQ(compio_tell(f), 0u);
    EXPECT_EQ(compio_seek(f, INT64_MAX, COMPIO_SEEK_SET), 0);
    compio_close_file(f);
    EXPECT_EQ(compio_close_archive(ar), COMPIO_SUCCESS);
}

TEST_F(ApiLimitsTest, FileDoesNotGrowPastWhatSeekReaches) {
    compio_archive *ar = open("w");
    ASSERT_NE(ar, nullptr);
    compio_file *f = compio_open_file("a", ar);
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(compio_seek(f, INT64_MAX - 3, COMPIO_SEEK_SET), 0);
    errno = 0;
    EXPECT_EQ(compio_write("0123", 4, f), 0u);
    EXPECT_EQ(errno, EFBIG);
    EXPECT_EQ(compio_get_size(f), 0u);
    EXPECT_EQ(compio_write("012", 3, f), 3u);
    EXPECT_EQ(compio_get_size(f), static_cast<uint64_t>(INT64_MAX));
    ASSERT_EQ(compio_seek(f, -3, COMPIO_SEEK_END), 0);
    errno = 0;
    EXPECT_EQ(compio_insert("x", 1, f), 0u);
    EXPECT_EQ(errno, EFBIG);
    char back[3];
    EXPECT_EQ(compio_read(back, 3, f), 3u);
    EXPECT_EQ(std::string(back, 3), "012");
    compio_close_file(f);
    EXPECT_EQ(compio_close_archive(ar), COMPIO_SUCCESS);
}

// A larger block could be written but not read back.
TEST_F(ApiLimitsTest, BlockSizeIsLimited) {
    compio_config cfg;
    compio_build_default_config(&cfg);
    cfg.block_size = 128 << 20;
    cfg.block_size__maximum = 256 << 20;
    compio_archive *ar = compio_open_archive(fn, "w", &cfg);
    ASSERT_NE(ar, nullptr);
    EXPECT_EQ(compio_close_archive(ar), COMPIO_SUCCESS);
    for (const auto &[size, maximum] : {std::pair{128 << 20, (256 << 20) + 1}, {(128 << 20) + 1, 256 << 20}, {INT32_MAX, INT32_MAX}}) {
        cfg.block_size = size;
        cfg.block_size__maximum = maximum;
        errno = 0;
        EXPECT_EQ(compio_open_archive(fn, "w", &cfg), nullptr) << size;
        EXPECT_EQ(errno, EINVAL) << size;
    }
}

TEST_F(ApiLimitsTest, InvalidOpenModeIsRejected) {
    compio_config cfg;
    compio_build_default_config(&cfg);
    errno = 0;
    EXPECT_EQ(compio_open_archive(fn, "rw", &cfg), nullptr);
    EXPECT_EQ(errno, EINVAL);
}

TEST_F(ApiLimitsTest, DefragmentWorksInReadPlusMode) {
    {
        compio_archive *ar = open("w");
        ASSERT_NE(ar, nullptr);
        compio_file *f = compio_open_file("data", ar);
        ASSERT_NE(f, nullptr);
        const std::string payload(4096, 'x');
        ASSERT_EQ(compio_write(payload.data(), payload.size(), f), payload.size());
        compio_close_file(f);
        compio_close_archive(ar);
    }

    compio_archive *ar = open("r+");
    ASSERT_NE(ar, nullptr);
    EXPECT_EQ(compio_defragment(ar), COMPIO_SUCCESS);
    compio_close_archive(ar);

    ar = open("r");
    ASSERT_NE(ar, nullptr);
    EXPECT_EQ(compio_defragment(ar), COMPIO_ERROR);
    compio_close_archive(ar);
}

// Every entry point that takes a handle must reject a null one instead of
// dereferencing it.
TEST(ApiNullHandleTest, NullHandlesAreRejected) {
    char buffer[16] = {0};
    compio_fragmentation_stats stats;

    EXPECT_EQ(compio_open_file("name", nullptr), nullptr);
    EXPECT_EQ(compio_write(buffer, sizeof(buffer), nullptr), 0u);
    EXPECT_EQ(compio_read(buffer, sizeof(buffer), nullptr), 0u);
    EXPECT_EQ(compio_insert(buffer, sizeof(buffer), nullptr), 0u);
    EXPECT_EQ(compio_erase(4, nullptr), 0u);

    errno = 0;
    EXPECT_EQ(compio_seek(nullptr, 0, COMPIO_SEEK_SET), -1);
    EXPECT_EQ(errno, EINVAL);
    errno = 0;
    EXPECT_EQ(compio_tell(nullptr), 0u);
    EXPECT_EQ(errno, EINVAL);
    errno = 0;
    EXPECT_EQ(compio_get_size(nullptr), 0u);
    EXPECT_EQ(errno, EINVAL);

    EXPECT_NE(compio_flush(nullptr), 0);
    EXPECT_NE(compio_remove_file(nullptr, "name"), 0);
    EXPECT_NE(compio_close_file(nullptr), 0);
    EXPECT_NE(compio_close_archive(nullptr), 0);
    EXPECT_NE(compio_get_fragmentation_stats(nullptr, &stats), 0);
    EXPECT_NE(compio_defragment(nullptr), 0);
    EXPECT_NE(compio_begin_batch(nullptr), 0);
    EXPECT_NE(compio_end_batch(nullptr), 0);
    EXPECT_EQ(compio_is_auto_batching(nullptr), 0);
    EXPECT_EQ(compio_get_auto_batch_count(nullptr), 0);
}

TEST(ApiNullHandleTest, NullArgumentsAreRejected) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    compio_config cfg;
    compio_build_default_config(&cfg);

    EXPECT_EQ(compio_open_archive(nullptr, "w", &cfg), nullptr);
    EXPECT_EQ(compio_open_archive(fn, nullptr, &cfg), nullptr);

    // A null configuration means the defaults.
    compio_archive *ar = compio_open_archive(fn, "w", nullptr);
    ASSERT_NE(ar, nullptr);
    EXPECT_EQ(compio_open_file(nullptr, ar), nullptr);
    EXPECT_NE(compio_remove_file(ar, nullptr), 0);
    EXPECT_NE(compio_get_fragmentation_stats(ar, nullptr), 0);

    compio_file *f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(compio_write(nullptr, 8, f), 0u);
    EXPECT_EQ(compio_insert(nullptr, 8, f), 0u);
    EXPECT_EQ(compio_read(nullptr, 8, f), 0u);
    EXPECT_EQ(compio_get_size(f), 0u);

    compio_close_file(f);
    compio_close_archive(ar);
    remove(fn);
    remove((std::string(fn) + ".wal").c_str());
}
