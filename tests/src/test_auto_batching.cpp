#include <gtest/gtest.h>
#include "compio.h"
#include "compio/compio_file.hpp"
#include <cerrno>
#include <cstring>
#include <string>
#include "test_util.hpp"

class AutoBatchingTest : public ::testing::Test {
protected:
    void SetUp() override {
        char tmp_path[512];
        generate_tmp_fn(tmp_path, sizeof(tmp_path));
        archive_path = std::string(tmp_path);
        
        compio_build_default_config(&config);
        config.auto_batch_size = 4; // Small batch size for testing
        config.wal_sync_mode = COMPIO_WAL_SYNC_NORMAL;
    }
    
    void TearDown() override {
        remove(archive_path.c_str());
        remove((archive_path + ".wal").c_str());
    }
    
    std::string archive_path;
    compio_config config;
};

TEST_F(AutoBatchingTest, StartsAfterThreeSequentialOps) {
    // Test that auto-batching starts after 3 consecutive sequential operations
    compio_archive* archive = compio_open_archive(archive_path.c_str(), "w+", &config);
    ASSERT_NE(archive, nullptr);
    
    compio_file* file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);
    
    char data[32] = "test";
    
    // First 3 operations should not be batched yet
    EXPECT_FALSE(compio_is_auto_batching(file));
    EXPECT_EQ(compio_write(data, strlen(data), file), strlen(data));
    EXPECT_FALSE(compio_is_auto_batching(file));
    
    EXPECT_EQ(compio_write(data, strlen(data), file), strlen(data));
    EXPECT_FALSE(compio_is_auto_batching(file));
    
    EXPECT_EQ(compio_write(data, strlen(data), file), strlen(data));
    EXPECT_TRUE(compio_is_auto_batching(file)); // Should start auto-batching now
    
    compio_close_file(file);
    compio_close_archive(archive);
}

TEST_F(AutoBatchingTest, EndsAtConfiguredBatchSize) {
    // Test that auto-batch ends when auto_batch_size is reached
    compio_archive* archive = compio_open_archive(archive_path.c_str(), "w+", &config);
    ASSERT_NE(archive, nullptr);
    
    compio_file* file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);
    
    char data[32] = "test";
    
    // Write enough operations to trigger and complete auto-batch
    for (int i = 0; i < config.auto_batch_size + 2; i++) {
        compio_write(data, strlen(data), file);
    }
    
    // Should have ended the auto-batch after batch_size operations
    EXPECT_FALSE(compio_is_auto_batching(file));
    
    compio_close_file(file);
    compio_close_archive(archive);
}

TEST_F(AutoBatchingTest, BreaksOnSeekOperation) {
    // Test that seek operations break auto-batching
    compio_archive* archive = compio_open_archive(archive_path.c_str(), "w+", &config);
    ASSERT_NE(archive, nullptr);
    
    compio_file* file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);
    
    char data[32] = "test";
    
    // Start auto-batching
    for (int i = 0; i < 4; i++) {
        compio_write(data, strlen(data), file);
    }
    EXPECT_TRUE(compio_is_auto_batching(file));
    
    // Seek should break auto-batching
    compio_seek(file, 0, COMPIO_SEEK_SET);
    EXPECT_FALSE(compio_is_auto_batching(file));
    
    compio_close_file(file);
    compio_close_archive(archive);
}

TEST_F(AutoBatchingTest, EndsOnFileClose) {
    // Test that file close ends active auto-batching
    compio_archive* archive = compio_open_archive(archive_path.c_str(), "w+", &config);
    ASSERT_NE(archive, nullptr);
    
    compio_file* file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);
    
    char data[32] = "test";
    
    // Start auto-batching but don't complete it
    for (int i = 0; i < 4; i++) {
        compio_write(data, strlen(data), file);
    }
    EXPECT_TRUE(compio_is_auto_batching(file));
    
    // Close should end auto-batching gracefully
    EXPECT_EQ(compio_close_file(file), 0);
    
    compio_close_archive(archive);
}

// The caller has opened no batch, so nothing may fail as if there were one.
TEST_F(AutoBatchingTest, DoesNotBlockCallsThatNeedAPublication) {
    compio_archive *archive = compio_open_archive(archive_path.c_str(), "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);
    auto start_batch = [&] {
        for (int i = 0; i < 3; ++i) ASSERT_EQ(compio_write("test", 4, file), 4u);
        ASSERT_TRUE(compio_is_auto_batching(file));
    };

    start_batch();
    EXPECT_EQ(compio_defragment(archive), COMPIO_SUCCESS);
    EXPECT_FALSE(compio_is_auto_batching(file));
    start_batch();
    EXPECT_EQ(compio_recompress(archive, nullptr), COMPIO_SUCCESS);
    start_batch();
    ASSERT_EQ(compio_begin_transaction(archive), COMPIO_SUCCESS);
    EXPECT_EQ(compio_write("gone", 4, file), 4u);
    EXPECT_EQ(compio_abort_transaction(archive), COMPIO_SUCCESS);
    EXPECT_EQ(compio_get_size(file), 36u);

    ASSERT_EQ(compio_begin_batch(archive), COMPIO_SUCCESS);
    errno = 0;
    EXPECT_EQ(compio_defragment(archive), COMPIO_ERROR);
    EXPECT_EQ(errno, EBUSY);
    EXPECT_EQ(compio_end_batch(archive), COMPIO_SUCCESS);
    compio_close_file(file);
    EXPECT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
}

TEST_F(AutoBatchingTest, DisabledWhenConfigZero) {
    // Test that auto-batching is disabled when auto_batch_size = 0
    config.auto_batch_size = 0; // Disable auto-batching
    
    compio_archive* archive = compio_open_archive(archive_path.c_str(), "w+", &config);
    ASSERT_NE(archive, nullptr);
    
    compio_file* file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);
    
    char data[32] = "test";
    
    // Many sequential operations should never trigger auto-batching
    for (int i = 0; i < 10; i++) {
        compio_write(data, strlen(data), file);
        EXPECT_FALSE(compio_is_auto_batching(file));
    }
    
    compio_close_file(file);
    compio_close_archive(archive);
}

TEST_F(AutoBatchingTest, EnabledByDefaultWithNewConfig) {
    // Test that auto-batching is enabled by default with new config
    compio_config default_config;
    compio_build_default_config(&default_config);
    default_config.wal_sync_mode = COMPIO_WAL_SYNC_NORMAL;
    
    compio_archive* archive = compio_open_archive(archive_path.c_str(), "w+", &default_config);
    ASSERT_NE(archive, nullptr);
    
    compio_file* file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);
    
    char data[32] = "test";
    
    // Should trigger auto-batching with default config
    EXPECT_GT(default_config.auto_batch_size, 0);
    
    for (int i = 0; i < 5; i++) {
        compio_write(data, strlen(data), file);
    }
    
    EXPECT_TRUE(compio_is_auto_batching(file));
    
    compio_close_file(file);
    compio_close_archive(archive);
}

TEST_F(AutoBatchingTest, WorksWithInsertOperations) {
    // Test that auto-batching works with insert operations
    compio_archive* archive = compio_open_archive(archive_path.c_str(), "w+", &config);
    ASSERT_NE(archive, nullptr);
    
    compio_file* file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);
    
    char data[32] = "test";
    
    // Sequential inserts should trigger auto-batching
    EXPECT_FALSE(compio_is_auto_batching(file));
    
    for (int i = 0; i < 4; i++) {
        compio_insert(data, strlen(data), file);
    }
    
    EXPECT_TRUE(compio_is_auto_batching(file));
    
    compio_close_file(file);
    compio_close_archive(archive);
}

TEST_F(AutoBatchingTest, BreaksOnNonSequentialAccess) {
    // Test that non-sequential operations break auto-batching
    compio_archive* archive = compio_open_archive(archive_path.c_str(), "w+", &config);
    ASSERT_NE(archive, nullptr);
    
    compio_file* file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);
    
    char data[32] = "test";
    
    // Start with sequential operations
    for (int i = 0; i < 4; i++) {
        compio_write(data, strlen(data), file);
    }
    EXPECT_TRUE(compio_is_auto_batching(file));
    
    // Jump to different offset - should break batching
    compio_seek(file, 1000, COMPIO_SEEK_SET);
    compio_write(data, strlen(data), file);
    
    EXPECT_FALSE(compio_is_auto_batching(file));
    
    compio_close_file(file);
    compio_close_archive(archive);
}

static uint64_t published_sequence(compio_archive *archive) {
    return readonly(archive->header, compio::header)->sequence_id;
}

TEST_F(AutoBatchingTest, BatchEndDoesNotPublishHeader) {
    compio_archive* archive = compio_open_archive(archive_path.c_str(), "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file* file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);

    const char data[] = "test";
    const int ops = 2 + config.auto_batch_size + 2;
    const uint64_t sequence = published_sequence(archive);
    bool batched = false;
    for (int i = 0; i < ops; i++) {
        ASSERT_EQ(compio_write(data, 4, file), 4u);
        batched = batched || compio_is_auto_batching(file);
    }
    EXPECT_TRUE(batched);
    EXPECT_EQ(published_sequence(archive), sequence);

    compio_flush(archive);
    EXPECT_GT(published_sequence(archive), sequence);

    EXPECT_EQ(compio_close_file(file), 0);
    EXPECT_EQ(compio_close_archive(archive), 0);

    archive = compio_open_archive(archive_path.c_str(), "r", &config);
    ASSERT_NE(archive, nullptr);
    file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);
    EXPECT_EQ(compio_get_size(file), static_cast<uint64_t>(4 * ops));
    compio_close_file(file);
    compio_close_archive(archive);
}

TEST_F(AutoBatchingTest, ExplicitBatchEndsAutoBatchAndPublishes) {
    compio_archive* archive = compio_open_archive(archive_path.c_str(), "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file* file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);

    const char data[] = "test";
    for (int i = 0; i < 3; i++) ASSERT_EQ(compio_write(data, 4, file), 4u);
    ASSERT_TRUE(compio_is_auto_batching(file));

    ASSERT_EQ(compio_begin_batch(archive), COMPIO_SUCCESS);
    EXPECT_FALSE(compio_is_auto_batching(file));
    for (int i = 0; i < config.auto_batch_size + 2; i++) {
        ASSERT_EQ(compio_write(data, 4, file), 4u);
        EXPECT_FALSE(compio_is_auto_batching(file));
    }

    const uint64_t sequence = published_sequence(archive);
    ASSERT_EQ(compio_end_batch(archive), COMPIO_SUCCESS);
    EXPECT_GT(published_sequence(archive), sequence);

    compio_close_file(file);
    compio_close_archive(archive);
}

TEST_F(AutoBatchingTest, EndOfABatchNobodyBeganIsRefused) {
    compio_archive* archive = compio_open_archive(archive_path.c_str(), "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_file* file = compio_open_file("test", archive);
    ASSERT_NE(file, nullptr);

    errno = 0;
    EXPECT_EQ(compio_end_batch(archive), COMPIO_ERROR);
    EXPECT_EQ(errno, EINVAL);

    for (int i = 0; i < 3; i++) ASSERT_EQ(compio_write("test", 4, file), 4u);
    ASSERT_TRUE(compio_is_auto_batching(file));
    errno = 0;
    EXPECT_EQ(compio_end_batch(archive), COMPIO_ERROR);
    EXPECT_EQ(errno, EINVAL);
    EXPECT_TRUE(compio_is_auto_batching(file));

    // The automatic batch was left as it was, so it still gives way to one of the caller.
    EXPECT_EQ(compio_begin_batch(archive), COMPIO_SUCCESS);
    EXPECT_EQ(compio_write("test", 4, file), 4u);
    EXPECT_EQ(compio_end_batch(archive), COMPIO_SUCCESS);

    compio_close_file(file);
    EXPECT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
}
