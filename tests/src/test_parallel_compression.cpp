#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "compio.h"
#include "compio/compio_file.hpp"
#include "compio/detail/work_pool.hpp"
#include "compio/file.hpp"
#include "compio/utils.hpp"
#include "test_util.hpp"

namespace {

std::vector<uint8_t> mixed(size_t size, unsigned seed) {
    std::vector<uint8_t> data(size);
    uint32_t x = seed + 1;
    for (size_t i = 0; i < size; ++i) {
        x = x * 1103515245u + 12345u;
        // Half of every 8 KiB is noise, so that some blocks are stored as is.
        data[i] = (i / 8192) % 2 ? static_cast<uint8_t>(x >> 16) : static_cast<uint8_t>(i / 97);
    }
    return data;
}

class ParallelCompressionTest : public ::testing::TestWithParam<compio_compression_type> {
protected:
    char fn[256];
    compio_config config;

    void SetUp() override {
        generate_tmp_fn(fn, sizeof(fn));
        compio_build_default_config(&config);
        config.block_size = 4096;
        config.block_size__minimum = 1024;
        config.block_size__maximum = 8192;
        config.cache_size__blocks = 32;
        ASSERT_EQ(compio_build_compressor_by_type(&config.compressor, GetParam()), 0);
    }
};

// Blocks packed on several threads read back the same with one thread.
TEST_P(ParallelCompressionTest, ParallelWritesReadSequentially) {
    const auto data = mixed(3 << 20, 1);
    const auto patch = mixed(300000, 2);
    config.compression_threads = 4;
    compio_archive *archive = compio_open_archive(fn, "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("f", archive);
    ASSERT_NE(file, nullptr);
    for (size_t pos = 0; pos < data.size(); pos += 100000) {
        const size_t n = std::min<size_t>(100000, data.size() - pos);
        ASSERT_EQ(compio_write(data.data() + pos, n, file), n);
    }
    ASSERT_EQ(compio_seek(file, 777777, COMPIO_SEEK_SET), 0);
    ASSERT_EQ(compio_write(patch.data(), patch.size(), file), patch.size());
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), 0);

    auto expected = data;
    std::copy(patch.begin(), patch.end(), expected.begin() + 777777);

    config.compression_threads = 1;
    archive = compio_open_archive(fn, "r", &config);
    ASSERT_NE(archive, nullptr);
    file = compio_open_file("f", archive);
    ASSERT_NE(file, nullptr);
    std::vector<uint8_t> back(expected.size());
    ASSERT_EQ(compio_read(back.data(), back.size(), file), back.size());
    EXPECT_TRUE(back == expected);
    compio_close_file(file);
    compio_close_archive(archive);
}

// A sequential read decompresses the blocks it reads ahead on several threads.
TEST_P(ParallelCompressionTest, SerialWritesReadInParallel) {
    const auto data = mixed(3 << 20, 3);
    config.compression_threads = 1;
    compio_archive *archive = compio_open_archive(fn, "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("f", archive);
    ASSERT_NE(file, nullptr);
    ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), 0);

    config.compression_threads = 4;
    archive = compio_open_archive(fn, "r", &config);
    ASSERT_NE(archive, nullptr);
    file = compio_open_file("f", archive);
    ASSERT_NE(file, nullptr);
    std::vector<uint8_t> back(data.size());
    for (size_t pos = 0; pos < back.size(); pos += 5000) {
        const size_t n = std::min<size_t>(5000, back.size() - pos);
        ASSERT_EQ(compio_read(back.data() + pos, n, file), n);
    }
    EXPECT_TRUE(back == data);
    compio_close_file(file);
    compio_close_archive(archive);
}

// A damaged block in the middle of a read-ahead window ends the read there: the
// blocks before it come back intact and nothing of it or after it does.
TEST_P(ParallelCompressionTest, DamagedBlockInsideTheWindowStopsTheRead) {
    const auto data = mixed(1 << 20, 4);
    config.compression_threads = 1;
    compio_archive *archive = compio_open_archive(fn, "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("f", archive);
    ASSERT_NE(file, nullptr);
    ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), 0);

    archive = compio_open_archive(fn, "r", &config);
    ASSERT_NE(archive, nullptr);
    file = compio_open_file("f", archive);
    ASSERT_NE(file, nullptr);
    const auto range = archive->index->get_range({file->hash, 0}, {file->hash, UINT64_MAX});
    ASSERT_TRUE(range && range->size() > 12);
    const uint64_t damaged_pos = (*range)[10].first.pos;
    const uint64_t damaged_addr = (*range)[10].second.addr + STORAGE_BLOCK_METASIZE + 1;
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), 0);

    FILE *f = fopen(fn, "rb+");
    ASSERT_NE(f, nullptr);
    uint8_t byte = 0;
    ASSERT_EQ(compio::fseek64(f, static_cast<int64_t>(damaged_addr), SEEK_SET), 0);
    ASSERT_EQ(fread(&byte, 1, 1, f), 1u);
    byte ^= 0xFF;
    ASSERT_EQ(compio::fseek64(f, static_cast<int64_t>(damaged_addr), SEEK_SET), 0);
    ASSERT_EQ(fwrite(&byte, 1, 1, f), 1u);
    fclose(f);

    config.compression_threads = 4;
    archive = compio_open_archive(fn, "r", &config);
    ASSERT_NE(archive, nullptr);
    file = compio_open_file("f", archive);
    ASSERT_NE(file, nullptr);
    std::vector<uint8_t> back(data.size());
    size_t got = 0;
    for (size_t n; got < back.size() && (n = compio_read(back.data() + got, 4096, file)) > 0;) got += n;
    EXPECT_LE(got, damaged_pos);
    EXPECT_GT(got, 0u);
    EXPECT_TRUE(std::equal(back.begin(), back.begin() + static_cast<std::ptrdiff_t>(got), data.begin()));
    compio_close_file(file);
    compio_close_archive(archive);
}

// A window that reaches past the leaf takes its entries from the index; a block
// that another handle rewrites ahead of the reader comes back with its new data.
TEST_P(ParallelCompressionTest, ReadSeesBlocksRewrittenAheadOfIt) {
    const auto data = mixed(2 << 20, 5);
    config.b_tree_degree = 3;
    config.cache_size__blocks = 256;
    config.compression_threads = 4;
    compio_archive *archive = compio_open_archive(fn, "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *writer = compio_open_file("f", archive);
    ASSERT_NE(writer, nullptr);
    ASSERT_EQ(compio_write(data.data(), data.size(), writer), data.size());
    compio_flush(archive);
    compio_file *reader = compio_open_file("f", archive);
    ASSERT_NE(reader, nullptr);

    auto expected = data;
    std::vector<uint8_t> back(data.size());
    size_t got = 0;
    unsigned seed = 100;
    while (got < back.size()) {
        const size_t n = std::min<size_t>(8192, back.size() - got);
        ASSERT_EQ(compio_read(back.data() + got, n, reader), n);
        got += n;
        if (got % 65536 == 0 && got + 200000 < data.size()) {
            const auto patch = mixed(4096, seed++);
            const size_t at = got + 150000;
            ASSERT_EQ(compio_seek(writer, static_cast<int64_t>(at), COMPIO_SEEK_SET), 0);
            ASSERT_EQ(compio_write(patch.data(), patch.size(), writer), patch.size());
            std::copy(patch.begin(), patch.end(), expected.begin() + static_cast<std::ptrdiff_t>(at));
        }
    }
    EXPECT_TRUE(back == expected);
    compio_close_file(reader);
    compio_close_file(writer);
    ASSERT_EQ(compio_close_archive(archive), 0);
}

// A read that ends inside the last block of a leaf has nothing to read ahead:
// the index must not be asked for the empty range past it.
TEST_P(ParallelCompressionTest, RandomReadsInsideTheLastBlockOfALeafStayQuiet) {
    const auto data = mixed(1 << 20, 6);
    config.b_tree_degree = 3;
    config.cache_size__blocks = 16;
    config.compression_threads = 4;
    compio_archive *archive = compio_open_archive(fn, "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("f", archive);
    ASSERT_NE(file, nullptr);
    ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), 0);

    archive = compio_open_archive(fn, "r", &config);
    ASSERT_NE(archive, nullptr);
    file = compio_open_file("f", archive);
    ASSERT_NE(file, nullptr);
    testing::internal::CaptureStderr();
    std::vector<uint8_t> back(100);
    unsigned seed = 7;
    for (int i = 0; i < 2000; ++i) {
        seed = seed * 1103515245u + 12345u;
        const size_t at = (seed >> 8) % (data.size() - back.size());
        ASSERT_EQ(compio_seek(file, static_cast<int64_t>(at), COMPIO_SEEK_SET), 0);
        ASSERT_EQ(compio_read(back.data(), back.size(), file), back.size());
        ASSERT_TRUE(std::equal(back.begin(), back.end(), data.begin() + static_cast<std::ptrdiff_t>(at)));
    }
    const std::string err = testing::internal::GetCapturedStderr();
    EXPECT_EQ(err.find("invalid range bounds"), std::string::npos) << err.substr(0, 300);
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), 0);
}

INSTANTIATE_TEST_SUITE_P(Compressors, ParallelCompressionTest,
                         ::testing::Values(COMPIO_COMPRESS_LZ4, COMPIO_COMPRESS_ZSTD, COMPIO_COMPRESS_ZLIB,
                                           COMPIO_COMPRESS_BROTLI),
                         [](const auto &info) { return std::to_string(static_cast<int>(info.param)); });

// An eviction takes the oldest quarter of the cache and compresses one block at a
// time, so the group write-back has to run before that many blocks are modified.
TEST(ParallelCompressionConfig, ModifiedBlocksAreWrittenOutByAQuarterOfTheCache) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    compio_config config;
    compio_build_default_config(&config);
    config.block_size = 4096;
    config.block_size__minimum = 1024;
    config.block_size__maximum = 8192;
    config.cache_size__blocks = 64;
    config.compression_threads = 4;
    compio_archive *archive = compio_open_archive(fn, "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("f", archive);
    ASSERT_NE(file, nullptr);

    std::vector<uint8_t> noise(20 * 4096);
    uint32_t x = 1;
    for (auto &byte : noise) byte = static_cast<uint8_t>((x = x * 1103515245u + 12345u) >> 16);
    ASSERT_EQ(compio_write(noise.data(), noise.size(), file), noise.size());
    EXPECT_GT(std::filesystem::file_size(fn), noise.size() / 2);

    compio_close_file(file);
    compio_close_archive(archive);
    std::remove(fn);
}

// A loop that finds the workers taken by another runs whole on its own thread.
TEST(WorkPool, TryRunOnBusyPoolRunsOnTheCallingThread) {
    compio::detail::work_pool pool(4);
    std::atomic<bool> release{false};
    std::atomic<bool> started{false};
    std::thread holder([&] {
        pool.run(2, [&](size_t) {
            started = true;
            while (!release) std::this_thread::yield();
        });
    });
    while (!started) std::this_thread::yield();

    const std::thread::id self = std::this_thread::get_id();
    std::vector<std::thread::id> ran(16);
    pool.try_run(ran.size(), [&](size_t i) { ran[i] = std::this_thread::get_id(); });
    release = true;
    holder.join();
    for (const auto &id : ran) EXPECT_EQ(id, self);
}

// The workers run the loop while the calling thread is still busy with its own work.
TEST(WorkPool, RunBesideRunsTheLoopWhileTheCallerWorks) {
    compio::detail::work_pool pool(4);
    std::atomic<size_t> before_caller_done{0};
    std::atomic<bool> caller_done{false};
    std::vector<int> ran(64, 0);
    pool.run_beside(
        ran.size(),
        [&](size_t i) {
            if (!caller_done) ++before_caller_done;
            ++ran[i];
        },
        [&] {
            const auto start = std::chrono::steady_clock::now();
            while (before_caller_done == 0 && std::chrono::steady_clock::now() - start < std::chrono::seconds(5)) {
                std::this_thread::yield();
            }
            caller_done = true;
        });
    EXPECT_GT(before_caller_done.load(), 0u);
    for (int n : ran) EXPECT_EQ(n, 1);
}

// A throw from the caller's own work must not return while workers still run
// iterations that use the caller's stack.
TEST(WorkPool, ThrowingMeanwhileWaitsForTheLoop) {
    compio::detail::work_pool pool(4);
    std::vector<int> ran(256, 0);
    EXPECT_THROW(pool.run_beside(
                     ran.size(),
                     [&](size_t i) {
                         std::this_thread::sleep_for(std::chrono::microseconds(50));
                         ++ran[i];
                     },
                     [] { throw std::runtime_error("meanwhile"); }),
                 std::runtime_error);
    for (int n : ran) EXPECT_EQ(n, 1);
    std::vector<int> again(64, 0);
    pool.run(again.size(), [&](size_t i) { ++again[i]; });
    for (int n : again) EXPECT_EQ(n, 1);
}

// A throw from an iteration on any thread reaches the caller once the loop is over.
TEST(WorkPool, ThrowingIterationReachesTheCaller) {
    compio::detail::work_pool pool(4);
    std::atomic<size_t> ran{0};
    EXPECT_THROW(pool.run(256,
                          [&](size_t i) {
                              std::this_thread::sleep_for(std::chrono::microseconds(20));
                              ++ran;
                              if (i % 7 == 3) throw std::runtime_error("body");
                          }),
                 std::runtime_error);
    EXPECT_EQ(ran.load(), 256u);
    std::vector<int> again(64, 0);
    pool.run(again.size(), [&](size_t i) { ++again[i]; });
    for (int n : again) EXPECT_EQ(n, 1);
}

TEST(ParallelCompressionConfig, NegativeThreadCountIsRejected) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    compio_config config;
    compio_build_default_config(&config);
    config.compression_threads = -1;
    EXPECT_EQ(compio_open_archive(fn, "w+", &config), nullptr);
}

} // namespace
