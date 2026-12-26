#include <gtest/gtest.h>

#include <cerrno>
#include <climits>
#include <cstdint>
#include <fstream>
#include <functional>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#include "compio.h"
#include "test_util.hpp"

namespace {

class RefusedCallsTest : public ::testing::Test {
protected:
    std::string fn = tmp_name();
    compio_config config;

    void SetUp() override { compio_build_default_config(&config); }

    void create() {
        compio_archive *ar = compio_open_archive(fn.c_str(), "w", &config);
        ASSERT_NE(ar, nullptr);
        compio_file *f = compio_open_file("data", ar);
        ASSERT_NE(f, nullptr);
        ASSERT_EQ(compio_write("0123456789", 10, f), 10u);
        compio_close_file(f);
        ASSERT_EQ(compio_close_archive(ar), COMPIO_SUCCESS);
    }

    std::string bytes() const {
        std::ifstream in(fn, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
};

} // namespace

TEST_F(RefusedCallsTest, ReadOnlyArchiveIsNotChanged) {
    create();
    const std::string before = bytes();
    compio_archive *ar = compio_open_archive(fn.c_str(), "r", &config);
    ASSERT_NE(ar, nullptr);
    compio_file *f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(compio_seek(f, 3, COMPIO_SEEK_SET), 0);

    const std::vector<std::pair<const char *, std::function<bool()>>> changes = {
        {"write", [&] { return compio_write("x", 1, f) != 0; }},
        {"insert", [&] { return compio_insert("x", 1, f) != 0; }},
        {"erase", [&] { return compio_erase(1, f) != 0; }},
        {"open a new file", [&] { return compio_open_file("new", ar) != nullptr; }},
        {"remove", [&] { return compio_remove_file(ar, "data") == COMPIO_SUCCESS; }},
        {"begin batch", [&] { return compio_begin_batch(ar) == COMPIO_SUCCESS; }},
        {"end batch", [&] { return compio_end_batch(ar) == COMPIO_SUCCESS; }},
        {"begin transaction", [&] { return compio_begin_transaction(ar) == COMPIO_SUCCESS; }},
        {"commit transaction", [&] { return compio_commit_transaction(ar) == COMPIO_SUCCESS; }},
        {"abort transaction", [&] { return compio_abort_transaction(ar) == COMPIO_SUCCESS; }},
        {"defragment", [&] { return compio_defragment(ar) == COMPIO_SUCCESS; }},
        {"recompress", [&] { return compio_recompress(ar, nullptr) == COMPIO_SUCCESS; }},
        {"set compressor", [&] { return compio_set_compressor(ar, &config.compressor) == COMPIO_SUCCESS; }},
    };
    for (const auto &[name, change] : changes) {
        errno = 0;
        EXPECT_FALSE(change()) << name;
        EXPECT_EQ(errno, EROFS) << name;
    }

    EXPECT_EQ(compio_tell(f), 3u);
    EXPECT_EQ(compio_get_size(f), 10u);
    std::string back(7, '\0');
    EXPECT_EQ(compio_read(back.data(), back.size(), f), back.size());
    EXPECT_EQ(back, "3456789");
    compio_close_file(f);
    EXPECT_EQ(compio_close_archive(ar), COMPIO_SUCCESS);
    EXPECT_EQ(bytes(), before);
}

TEST_F(RefusedCallsTest, InvalidConfigurationLeavesTheArchiveAlone) {
    create();
    const std::string before = bytes();
    const std::vector<std::pair<const char *, std::function<void(compio_config &)>>> mistakes = {
        {"compression type", [](compio_config &c) { c.compressor.compression_type = static_cast<compio_compression_type>(0); }},
        {"compress", [](compio_config &c) { c.compressor.compress = nullptr; }},
        {"decompress", [](compio_config &c) { c.compressor.decompress = nullptr; }},
        {"get_bufsize", [](compio_config &c) { c.compressor.get_bufsize = nullptr; }},
        {"block size", [](compio_config &c) { c.block_size = -1; }},
        {"smallest block", [](compio_config &c) { c.block_size__minimum = -1; }},
        {"smallest block over block size", [](compio_config &c) { c.block_size__minimum = c.block_size + 1; }},
        {"largest block", [](compio_config &c) { c.block_size__maximum = 2 * c.block_size - 1; }},
        {"threads", [](compio_config &c) { c.compression_threads = -1; }},
        {"goal", [](compio_config &c) { c.compression_goal = static_cast<compio_compression_goal>(COMPIO_GOAL_SMALL + 1); }},
        {"shuffle without a goal", [](compio_config &c) { c.byte_shuffle = true; }},
        {"degree", [](compio_config &c) { c.b_tree_degree = -1; }},
        {"degree that cannot split", [](compio_config &c) { c.b_tree_degree = 1; }},
        {"too large degree", [](compio_config &c) { c.b_tree_degree = INT_MAX; }},
        {"block cache", [](compio_config &c) { c.cache_size__blocks = -1; }},
        {"node cache", [](compio_config &c) { c.cache_size__nodes = 3; }},
        {"files", [](compio_config &c) { c.max_files = -1; }},
        {"too many files", [](compio_config &c) { c.max_files = COMPIO_MAX_FILES_LIMIT + 1; }},
    };
    for (const auto &[name, spoil] : mistakes) {
        compio_config bad = config;
        spoil(bad);
        errno = 0;
        EXPECT_EQ(compio_open_archive(fn.c_str(), "w", &bad), nullptr) << name;
        EXPECT_EQ(errno, EINVAL) << name;
        EXPECT_EQ(bytes(), before) << name;
    }
    // Zero asks for the value of an existing archive, and a new one has none.
    for (int compio_config::*field : {&compio_config::block_size, &compio_config::b_tree_degree}) {
        compio_config bad = config;
        bad.*field = 0;
        errno = 0;
        EXPECT_EQ(compio_open_archive(fn.c_str(), "w", &bad), nullptr);
        EXPECT_EQ(errno, EINVAL);
        EXPECT_EQ(bytes(), before);
    }
}

TEST_F(RefusedCallsTest, FileOfAnAbortedTransactionIsGone) {
    compio_archive *ar = compio_open_archive(fn.c_str(), "w", &config);
    ASSERT_NE(ar, nullptr);
    ASSERT_EQ(compio_begin_transaction(ar), COMPIO_SUCCESS);
    compio_file *f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(compio_write("0123456789", 10, f), 10u);
    ASSERT_EQ(compio_abort_transaction(ar), COMPIO_SUCCESS);

    char c = 0;
    errno = 0;
    EXPECT_EQ(compio_write("x", 1, f), 0u);
    EXPECT_EQ(errno, ENOENT);
    errno = 0;
    EXPECT_EQ(compio_insert("x", 1, f), 0u);
    EXPECT_EQ(errno, ENOENT);
    errno = 0;
    EXPECT_EQ(compio_read(&c, 1, f), 0u);
    EXPECT_EQ(errno, ENOENT);
    EXPECT_EQ(compio_erase(1, f), 0u);
    EXPECT_EQ(compio_get_size(f), 0u);
    compio_close_file(f);

    f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(compio_get_size(f), 0u);
    EXPECT_EQ(compio_write("new", 3, f), 3u);
    compio_close_file(f);
    EXPECT_EQ(compio_close_archive(ar), COMPIO_SUCCESS);
}

TEST(CodecErrorsTest, ShortBuffersAndDamagedDataAreReported) {
    std::string noise(4096, '\0');
    uint32_t x = 1;
    for (char &b : noise) b = static_cast<char>((x = x * 1664525 + 1013904223) >> 24);
    for (const auto type : {COMPIO_COMPRESS_DUMMY, COMPIO_COMPRESS_ZLIB, COMPIO_COMPRESS_LZ4, COMPIO_COMPRESS_ZSTD,
                            COMPIO_COMPRESS_BROTLI}) {
        SCOPED_TRACE(type);
        compio_compressor c;
        ASSERT_EQ(compio_build_compressor_by_type(&c, type), COMPIO_SUCCESS);
        std::vector<char> out(c.get_bufsize(&c, noise.size()));
        uint64_t size = 100;
        errno = 0;
        EXPECT_NE(c.compress(&c, out.data(), &size, noise.data(), noise.size()), 0);
        EXPECT_EQ(errno, ENOBUFS);
        if (type == COMPIO_COMPRESS_DUMMY) continue;
        size = out.size();
        errno = 0;
        EXPECT_NE(c.decompress(&c, out.data(), &size, noise.data(), noise.size()), 0);
        EXPECT_NE(errno, 0);
    }
}

TEST(CodecErrorsTest, Lz4RefusesWhatItCannotAddress) {
    compio_compressor c;
    compio_build_lz4_compressor(&c);
    const uint64_t too_large = static_cast<uint64_t>(INT_MAX) + 1;
    char byte = 0;
    uint64_t size = 1;
    EXPECT_EQ(c.get_bufsize(&c, too_large), 0u);
    errno = 0;
    EXPECT_NE(c.compress(&c, &byte, &size, &byte, too_large), 0);
    EXPECT_EQ(errno, EINVAL);
    errno = 0;
    EXPECT_NE(c.decompress(&c, &byte, &size, &byte, too_large), 0);
    EXPECT_EQ(errno, EINVAL);
}
