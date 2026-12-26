#include <gtest/gtest.h>
#include <algorithm>
#include <filesystem>
#include <vector>
#include <cstring>
#include <cstdlib>
#include <random>
#include "compio.h"
#include "compio/compio_file.hpp"
#include "test_util.hpp"

namespace fs = std::filesystem;

class AutoCheckpointTest : public ::testing::Test {
protected:
    char archive_path[256];
    std::string wal_path;

    void SetUp() override {
        generate_tmp_fn(archive_path, sizeof(archive_path));
        wal_path = std::string(archive_path) + ".wal";
    }

    void TearDown() override {
        if (fs::exists(archive_path)) fs::remove(archive_path);
        if (fs::exists(wal_path)) fs::remove(wal_path);
    }
    
    uint64_t get_wal_size() {
        if (fs::exists(wal_path)) {
            return fs::file_size(wal_path);
        }
        return 0;
    }
};

static uint64_t published_sequence(compio_archive *archive) {
    return readonly(archive->header, compio::header)->sequence_id;
}

static compio_config tiny_wal_limit_config() {
    compio_config config;
    compio_build_default_config(&config);
    // Set tiny limit so even a COMMIT record exceeds it.
    config.wal_max_size_bytes = 1;
    config.block_size = 512;
    // Evict on every block so the data reaches the WAL during the write.
    config.cache_size__blocks = 1;
    return config;
}

static std::vector<uint8_t> random_bytes(size_t size) {
    std::mt19937 rng(12345);
    std::uniform_int_distribution<unsigned int> dist(0, 255);
    std::vector<uint8_t> data(size);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(dist(rng));
    return data;
}

TEST_F(AutoCheckpointTest, PublishesHeaderWhenWalExceedsLimit) {
    const compio_config config = tiny_wal_limit_config();
    compio_archive* archive = compio_open_archive(archive_path, "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file* file = compio_open_file("data", archive);
    ASSERT_NE(file, nullptr);

    const std::vector<uint8_t> data = random_bytes(2000);
    const uint64_t sequence = published_sequence(archive);
    ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());

    // The journal is truncated only after a newer header is published.
    EXPECT_GT(published_sequence(archive), sequence);
    EXPECT_EQ(get_wal_size(), 0);

    compio_seek(file, 0, COMPIO_SEEK_SET);
    std::vector<uint8_t> read_buf(data.size());
    ASSERT_EQ(compio_read(read_buf.data(), read_buf.size(), file), read_buf.size());
    EXPECT_EQ(read_buf, data);

    compio_close_file(file);
    compio_close_archive(archive);
}

TEST_F(AutoCheckpointTest, ExplicitBatchDefersLimitCheckpoint) {
    const compio_config config = tiny_wal_limit_config();
    compio_archive* archive = compio_open_archive(archive_path, "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file* file = compio_open_file("data", archive);
    ASSERT_NE(file, nullptr);

    // Longer than the stream buffer, so the record shows up in the file before the commit.
    const std::vector<uint8_t> data = random_bytes(8192);
    const uint64_t sequence = published_sequence(archive);
    ASSERT_EQ(compio_begin_batch(archive), COMPIO_SUCCESS);
    ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
    EXPECT_EQ(published_sequence(archive), sequence);
    EXPECT_GT(get_wal_size(), 0);

    ASSERT_EQ(compio_end_batch(archive), COMPIO_SUCCESS);
    EXPECT_GT(published_sequence(archive), sequence);
    EXPECT_EQ(get_wal_size(), 0);

    compio_close_file(file);
    compio_close_archive(archive);
}

TEST_F(AutoCheckpointTest, CheckpointDisabledWithZeroLimit) {
    compio_config config;
    compio_build_default_config(&config);
    config.wal_max_size_bytes = 0;
    config.block_size = 512; // Must set small block size to force eviction with cache_size=1
    config.cache_size__blocks = 1; // Force WAL writes
    
    compio_archive* archive = compio_open_archive(archive_path, "w+", &config);
    ASSERT_NE(archive, nullptr);
    
    compio_file* file = compio_open_file("data", archive);
    ASSERT_NE(file, nullptr);
    
    // Write incompressible data
    std::mt19937 rng(12345);
    std::uniform_int_distribution<unsigned int> dist(0, 255);
    std::vector<uint8_t> data(2000);
    for(size_t i=0; i<data.size(); ++i) data[i] = static_cast<uint8_t>(dist(rng));
    
    uint64_t written = compio_write(data.data(), data.size(), file);
    ASSERT_EQ(written, data.size());
    
    // WAL size should be > 0 (no checkpoint when limit is 0).
    
    uint64_t wal_size = get_wal_size();
    EXPECT_GT(wal_size, 0);
    
    compio_close_file(file);
    compio_close_archive(archive);
}

TEST_F(AutoCheckpointTest, FlushTruncatesWal) {
    compio_config config;
    compio_build_default_config(&config);
    config.wal_max_size_bytes = 1024 * 1024; // Large limit to prevent auto-checkpoint
    config.block_size = 512;
    config.cache_size__blocks = 100; // Large cache to hold data until flush
    
    compio_archive* archive = compio_open_archive(archive_path, "w+", &config);
    ASSERT_NE(archive, nullptr);
    
    compio_file* file = compio_open_file("data", archive);
    ASSERT_NE(file, nullptr);
    
    // Write data
    std::vector<uint8_t> data(2000, 'A');
    uint64_t written = compio_write(data.data(), data.size(), file);
    ASSERT_EQ(written, data.size());
    
    // Force flush
    compio_flush(archive);
    
    // After flush, WAL size should be 0 (truncated).
    // Note: get_wal_size() returns actual file size. 
    // If truncated properly, it should be 0.
    EXPECT_EQ(get_wal_size(), 0);
    
    // Verify data is readable
    compio_seek(file, 0, COMPIO_SEEK_SET);
    std::vector<uint8_t> read_buf(2000);
    ASSERT_EQ(compio_read(read_buf.data(), 2000, file), 2000);
    EXPECT_EQ(std::memcmp(read_buf.data(), data.data(), 2000), 0);
    
    compio_close_file(file);
    compio_close_archive(archive);
}

// Rewrites a published file block by block without a flush.
struct RewriteResult {
    uint64_t published = 0; // container size before the rewrite
    uint64_t peak = 0;
    uint64_t publications = 0;
};

class ReservedSpaceTest : public AutoCheckpointTest {
protected:
    static constexpr size_t block = 4096;
    static constexpr size_t blocks = 2048;

    static compio_config make_config(uint8_t threshold, bool wal) {
        compio_config config;
        compio_build_default_config(&config);
        compio_build_dummy_compressor(&config.compressor);
        config.block_size = block;
        config.cache_size__blocks = 8;
        config.fragmentation_threshold = 100;
        config.wal_max_size_bytes = 0;
        config.enable_wal = wal;
        config.reserved_space_threshold = threshold;
        return config;
    }

    void rewrite(const compio_config &config, bool in_batch, RewriteResult &result) {
        compio_archive *archive = compio_open_archive(archive_path, "w+", &config);
        ASSERT_NE(archive, nullptr);
        compio_file *file = compio_open_file("data", archive);
        ASSERT_NE(file, nullptr);
        std::vector<uint8_t> data = random_bytes(block * blocks);
        ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
        compio_flush(archive);
        result.published = result.peak = fs::file_size(archive_path);

        const uint64_t sequence = published_sequence(archive);
        if (in_batch) {
            ASSERT_EQ(compio_begin_batch(archive), COMPIO_SUCCESS);
        }
        // A stride coprime to the block count visits every block once, out of order.
        for (size_t i = 0; i < blocks; ++i) {
            const size_t pos = i * 1021 % blocks * block;
            for (size_t k = 0; k < block; ++k) data[pos + k] = static_cast<uint8_t>(data[pos + k] + 1);
            ASSERT_EQ(compio_seek(file, static_cast<int64_t>(pos), COMPIO_SEEK_SET), 0);
            ASSERT_EQ(compio_write(&data[pos], block, file), block);
            result.peak = std::max<uint64_t>(result.peak, fs::file_size(archive_path));
        }
        result.publications = published_sequence(archive) - sequence;
        if (in_batch) {
            ASSERT_EQ(compio_end_batch(archive), COMPIO_SUCCESS);
        }

        ASSERT_EQ(compio_close_file(file), COMPIO_SUCCESS);
        ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
        archive = compio_open_archive(archive_path, "r", &config);
        ASSERT_NE(archive, nullptr);
        file = compio_open_file("data", archive);
        ASSERT_NE(file, nullptr);
        std::vector<uint8_t> read_back(data.size());
        ASSERT_EQ(compio_read(read_back.data(), read_back.size(), file), read_back.size());
        EXPECT_TRUE(read_back == data);
        compio_close_file(file);
        compio_close_archive(archive);
    }
};

TEST_F(ReservedSpaceTest, LimitsGrowthBetweenPublications) {
    for (const bool wal : {true, false}) {
        SCOPED_TRACE(wal);
        RewriteResult unlimited;
        rewrite(make_config(0, wal), false, unlimited);
        if (HasFatalFailure()) return;
        EXPECT_EQ(unlimited.publications, 0u);
        EXPECT_GT(unlimited.peak, unlimited.published * 19 / 10);

        RewriteResult limited;
        rewrite(make_config(20, wal), false, limited);
        if (HasFatalFailure()) return;
        EXPECT_GE(limited.publications, 2u);
        // 1.25 for copies that take a fifth of the container, and what one publication adds.
        EXPECT_LT(limited.peak, limited.published * 14 / 10);
    }
}

TEST_F(ReservedSpaceTest, WaitsForTheEndOfABatch) {
    RewriteResult batched;
    rewrite(make_config(20, true), true, batched);
    if (HasFatalFailure()) return;
    EXPECT_EQ(batched.publications, 0u);
}

TEST_F(ReservedSpaceTest, SmallArchiveDoesNotPublishForAFewBlocks) {
    compio_config config = make_config(1, true);
    compio_archive *archive = compio_open_archive(archive_path, "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("data", archive);
    ASSERT_NE(file, nullptr);
    const std::vector<uint8_t> data = random_bytes(64 * block);
    ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
    compio_flush(archive);
    const uint64_t sequence = published_sequence(archive);
    ASSERT_EQ(compio_seek(file, 0, COMPIO_SEEK_SET), 0);
    ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
    EXPECT_EQ(published_sequence(archive), sequence);
    compio_close_file(file);
    compio_close_archive(archive);
}
