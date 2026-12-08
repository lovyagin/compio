#include <gtest/gtest.h>

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "compio.h"
#include "compio/compio_file.hpp"
#include "test_util.hpp"

namespace {

class FlushUnchangedTest : public ::testing::TestWithParam<bool> {
protected:
    char fn[256];
    compio_config cfg;

    void SetUp() override {
        generate_tmp_fn(fn, sizeof(fn));
        compio_build_default_config(&cfg);
        cfg.block_size = 4096;
        cfg.enable_wal = GetParam();
        cfg.fragmentation_threshold = 100;
    }
    void TearDown() override {
        remove(fn);
        remove((std::string(fn) + ".wal").c_str());
    }

    static uint64_t sequence(compio_archive *archive) {
        return readonly(archive->header, compio::header)->sequence_id;
    }
};

TEST_P(FlushUnchangedTest, FlushWithoutChangesPublishesNothing) {
    compio_archive *archive = compio_open_archive(fn, "w", &cfg);
    ASSERT_NE(archive, nullptr);
    compio_file *f = compio_open_file("data", archive);
    ASSERT_NE(f, nullptr);
    std::vector<uint8_t> buf(3 * 4096, 7);
    ASSERT_EQ(compio_write(buf.data(), buf.size(), f), buf.size());
    compio_flush(archive);
    // Space freed by the write is released after the first publication and saved by the second.
    compio_flush(archive);
    const uint64_t published = sequence(archive);

    compio_flush(archive);
    EXPECT_EQ(sequence(archive), published);

    compio_seek(f, 0, COMPIO_SEEK_SET);
    ASSERT_EQ(compio_read(buf.data(), buf.size(), f), buf.size());
    compio_flush(archive);
    EXPECT_EQ(sequence(archive), published) << "a read changes nothing to publish";

    ASSERT_EQ(compio_write(buf.data(), 100, f), 100u);
    compio_flush(archive);
    EXPECT_GT(sequence(archive), published) << "a write after the publication must be published";

    compio_close_file(f);
    compio_close_archive(archive);
}

TEST_P(FlushUnchangedTest, BatchIsPublishedAtItsEndOnly) {
    compio_archive *archive = compio_open_archive(fn, "w", &cfg);
    ASSERT_NE(archive, nullptr);
    compio_file *f = compio_open_file("data", archive);
    ASSERT_NE(f, nullptr);
    compio_flush(archive);

    ASSERT_EQ(compio_begin_batch(archive), 0);
    std::vector<uint8_t> buf(4096, 9);
    ASSERT_EQ(compio_write(buf.data(), buf.size(), f), buf.size());
    compio_flush(archive);
    ASSERT_EQ(compio_end_batch(archive), 0);
    compio_flush(archive);
    const uint64_t published = sequence(archive);

    compio_flush(archive);
    EXPECT_EQ(sequence(archive), published);
    compio_close_file(f);
    compio_close_archive(archive);

    archive = compio_open_archive(fn, "r", &cfg);
    ASSERT_NE(archive, nullptr);
    f = compio_open_file("data", archive);
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(compio_get_size(f), buf.size());
    compio_close_file(f);
    compio_close_archive(archive);
}

TEST_P(FlushUnchangedTest, FirstFlushAfterOpenPublishes) {
    compio_archive *archive = compio_open_archive(fn, "w", &cfg);
    ASSERT_NE(archive, nullptr);
    compio_close_archive(archive);

    archive = compio_open_archive(fn, "r+", &cfg);
    ASSERT_NE(archive, nullptr);
    const uint64_t opened = sequence(archive);
    compio_flush(archive);
    EXPECT_GT(sequence(archive), opened);
    compio_close_archive(archive);
}

INSTANTIATE_TEST_SUITE_P(Wal, FlushUnchangedTest, ::testing::Bool());

}  // namespace
