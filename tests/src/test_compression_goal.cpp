#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "compio.h"
#include "compio/codec_chooser.hpp"
#include "compio/compio_file.hpp"
#include "compio/file.hpp"
#include "test_util.hpp"

namespace {

using compio::codec_chooser;

constexpr size_t block_size = 16384;

std::vector<uint8_t> noise(size_t size, uint32_t seed) {
    std::mt19937 rng(seed);
    std::vector<uint8_t> data(size);
    for (auto &byte : data) byte = static_cast<uint8_t>(rng() >> 24);
    return data;
}

// Words drawn from a small vocabulary: shrinks well, and better with entropy coding than with LZ4.
std::vector<uint8_t> text(size_t size, uint32_t seed) {
    static const char *const words[] = {"block ", "archive ", "header ", "index ", "of ", "the ", "journal ", "to ",
                                        "a ", "compress ", "reader ", "write ", "is ", "stored ", "file ", "and "};
    std::mt19937 rng(seed);
    std::vector<uint8_t> data;
    while (data.size() < size) {
        const char *word = words[rng() >> 28];
        while (*word) data.push_back(static_cast<uint8_t>(*word++));
        if (rng() >> 30 == 0) data.push_back(static_cast<uint8_t>('0' + rng() % 10));
    }
    data.resize(size);
    return data;
}

// Feeds blocks one by one and returns the codec of each.
std::vector<uint32_t> run(codec_chooser &chooser, const std::vector<uint8_t> &data, uint64_t file = 1) {
    std::vector<uint32_t> codecs;
    for (size_t pos = 0; pos + block_size <= data.size(); pos += block_size) {
        compio::storage_block packed;
        const auto how = chooser.next(file);
        chooser.learn(file, how, chooser.pack(how, &data[pos], block_size, packed));
        EXPECT_LE(packed.size, block_size);
        codecs.push_back(packed.codec);
    }
    return codecs;
}

size_t count(const std::vector<uint32_t> &codecs, uint32_t codec) {
    return static_cast<size_t>(std::count(codecs.begin(), codecs.end(), codec));
}

} // namespace

TEST(CodecChooserTest, NoGoalMeansDisabled) {
    EXPECT_FALSE(codec_chooser(COMPIO_GOAL_NONE).enabled());
    EXPECT_TRUE(codec_chooser(COMPIO_GOAL_FAST).enabled());
}

TEST(CodecChooserTest, NoiseIsStoredForEveryGoal) {
    const auto data = noise(64 * block_size, 1);
    for (const auto goal : {COMPIO_GOAL_FAST, COMPIO_GOAL_BALANCED, COMPIO_GOAL_SMALL}) {
        codec_chooser chooser(goal);
        const auto codecs = run(chooser, data);
        EXPECT_EQ(count(codecs, compio::storage_block::codec_stored), codecs.size()) << goal;
        // Known to be noise: of the next blocks only every ninth is tried at all.
        size_t untried = 0;
        for (int i = 0; i < 18; ++i) untried += chooser.next(1).how == codec_chooser::stored;
        EXPECT_EQ(untried, 16u) << goal;
    }
}

TEST(CodecChooserTest, GoalDecidesTheCodecOfText) {
    const auto data = text(64 * block_size, 2);
    codec_chooser fast(COMPIO_GOAL_FAST);
    codec_chooser balanced(COMPIO_GOAL_BALANCED);
    EXPECT_EQ(count(run(fast, data), COMPIO_COMPRESS_LZ4), 64u);
    EXPECT_EQ(count(run(balanced, data), COMPIO_COMPRESS_ZSTD), 64u);
}

TEST(CodecChooserTest, FollowsDataThatChanges) {
    codec_chooser chooser(COMPIO_GOAL_BALANCED);
    run(chooser, text(80 * block_size, 3));
    const auto to_noise = run(chooser, noise(64 * block_size, 4));
    EXPECT_EQ(count(to_noise, compio::storage_block::codec_stored), to_noise.size());
    const auto back = run(chooser, text(64 * block_size, 5));
    // Stored blocks are probed at least every eighth time.
    EXPECT_GE(count(back, COMPIO_COMPRESS_ZSTD), back.size() - 9);
}

TEST(CodecChooserTest, OneOddBlockDoesNotSwitchTheCodec) {
    codec_chooser chooser(COMPIO_GOAL_SMALL);
    run(chooser, text(16 * block_size, 6));
    run(chooser, noise(block_size, 7));
    const auto after = run(chooser, text(32 * block_size, 8));
    EXPECT_EQ(count(after, compio::storage_block::codec_stored), 0u);
}

TEST(CodecChooserTest, FilesAreIndependent) {
    codec_chooser chooser(COMPIO_GOAL_FAST);
    run(chooser, noise(16 * block_size, 9), 1);
    EXPECT_EQ(count(run(chooser, text(16 * block_size, 10), 2), COMPIO_COMPRESS_LZ4), 16u);
}

class CompressionGoalTest : public ::testing::Test {
protected:
    char fn[256];
    compio_config config;

    void SetUp() override {
        generate_tmp_fn(fn, sizeof(fn));
        compio_build_default_config(&config);
        config.compression_goal = COMPIO_GOAL_BALANCED;
        config.compression_threads = 4;
        config.cache_size__blocks = 64;
    }
    void TearDown() override {
        remove(fn);
        remove((std::string(fn) + ".wal").c_str());
    }

    void write_file(compio_archive *archive, const char *name, const std::vector<uint8_t> &data) {
        compio_file *file = compio_open_file(name, archive);
        ASSERT_NE(file, nullptr);
        ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
        ASSERT_EQ(compio_close_file(file), COMPIO_SUCCESS);
    }

    static bool holds(compio_archive *archive, const char *name, const std::vector<uint8_t> &data) {
        compio_file *file = compio_open_file(name, archive);
        if (!file) return false;
        std::vector<uint8_t> back(data.size());
        const uint64_t got = compio_read(back.data(), back.size(), file);
        compio_close_file(file);
        return got == data.size() && back == data;
    }

    static std::map<uint32_t, size_t> codecs(compio_archive *archive) {
        compio_flush(archive);
        std::map<uint32_t, size_t> result;
        const auto blocks = archive->index->get_range({0, 0}, {UINT64_MAX, UINT64_MAX});
        EXPECT_TRUE(blocks.has_value());
        if (!blocks) return result;
        for (const auto &entry : *blocks) {
            compio::storage_block stored;
            EXPECT_TRUE(stored.read_from(archive->file, entry.second.addr));
            ++result[stored.codec];
        }
        return result;
    }

    std::string bytes() const {
        std::ifstream in(fn, std::ios::binary);
        return {std::istreambuf_iterator<char>(in), {}};
    }
};

TEST_F(CompressionGoalTest, FilesGetTheirCodecAndAnyConfigReadsThem) {
    const auto words = text(300 * block_size, 11);
    const auto random = noise(300 * block_size, 12);
    compio_archive *archive = compio_open_archive(fn, "w+", &config);
    ASSERT_NE(archive, nullptr);
    write_file(archive, "words", words);
    write_file(archive, "random", random);
    const auto kinds = codecs(archive);
    EXPECT_EQ(kinds.at(COMPIO_COMPRESS_ZSTD), 300u);
    EXPECT_EQ(kinds.at(compio::storage_block::codec_stored), 300u);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);

    config.compression_goal = COMPIO_GOAL_NONE;
    archive = compio_open_archive(fn, "r", &config);
    ASSERT_NE(archive, nullptr);
    EXPECT_TRUE(holds(archive, "words", words));
    EXPECT_TRUE(holds(archive, "random", random));
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
}

TEST_F(CompressionGoalTest, SameWritesGiveTheSameArchive) {
    config.compression_goal = COMPIO_GOAL_SMALL;
    std::vector<uint8_t> data = text(200 * block_size, 13);
    const auto random = noise(200 * block_size, 14);
    data.insert(data.end(), random.begin(), random.end());
    std::string first;
    for (int attempt = 0; attempt < 3; ++attempt) {
        compio_archive *archive = compio_open_archive(fn, "w+", &config);
        ASSERT_NE(archive, nullptr);
        write_file(archive, "data", data);
        ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
        if (attempt == 0) first = bytes();
        else EXPECT_TRUE(bytes() == first);
    }
}

TEST_F(CompressionGoalTest, SettingACompressorEndsTheChoiceAndAnAbortBringsItBack) {
    const auto words = text(100 * block_size, 15);
    compio_archive *archive = compio_open_archive(fn, "w+", &config);
    ASSERT_NE(archive, nullptr);
    compio_compressor zlib;
    compio_build_zlib_compressor(&zlib);

    ASSERT_EQ(compio_begin_transaction(archive), COMPIO_SUCCESS);
    ASSERT_EQ(compio_set_compressor(archive, &zlib), COMPIO_SUCCESS);
    ASSERT_EQ(compio_abort_transaction(archive), COMPIO_SUCCESS);
    write_file(archive, "chosen", words);
    EXPECT_EQ(codecs(archive), (std::map<uint32_t, size_t>{{COMPIO_COMPRESS_ZSTD, 100}}));

    ASSERT_EQ(compio_set_compressor(archive, &zlib), COMPIO_SUCCESS);
    write_file(archive, "fixed", words);
    EXPECT_EQ(codecs(archive), (std::map<uint32_t, size_t>{{COMPIO_COMPRESS_ZSTD, 100}, {COMPIO_COMPRESS_ZLIB, 100}}));

    // An abort does not bring back a choice that ended before the transaction.
    ASSERT_EQ(compio_begin_transaction(archive), COMPIO_SUCCESS);
    ASSERT_EQ(compio_abort_transaction(archive), COMPIO_SUCCESS);
    write_file(archive, "still fixed", words);
    EXPECT_EQ(codecs(archive).at(COMPIO_COMPRESS_ZLIB), 200u);
    EXPECT_TRUE(holds(archive, "chosen", words));
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
}

TEST_F(CompressionGoalTest, RecompressChoosesForEveryBlock) {
    const auto words = text(100 * block_size, 16);
    compio_config plain = config;
    plain.compression_goal = COMPIO_GOAL_NONE;
    compio_build_dummy_compressor(&plain.compressor);
    compio_archive *archive = compio_open_archive(fn, "w+", &plain);
    ASSERT_NE(archive, nullptr);
    write_file(archive, "words", words);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);

    plain.compression_goal = COMPIO_GOAL_BALANCED;
    archive = compio_open_archive(fn, "r+", &plain);
    ASSERT_NE(archive, nullptr);
    uint64_t rewritten = 0;
    ASSERT_EQ(compio_recompress(archive, &rewritten), COMPIO_SUCCESS);
    EXPECT_EQ(rewritten, 100u);
    EXPECT_EQ(codecs(archive), (std::map<uint32_t, size_t>{{COMPIO_COMPRESS_ZSTD, 100}}));
    EXPECT_TRUE(holds(archive, "words", words));
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
}

TEST_F(CompressionGoalTest, RandomEditsKeepTheData) {
    config.compression_goal = COMPIO_GOAL_SMALL;
    std::vector<uint8_t> model = text(100 * block_size, 17);
    const auto random = noise(1 << 20, 18);
    compio_archive *archive = compio_open_archive(fn, "w+", &config);
    ASSERT_NE(archive, nullptr);
    write_file(archive, "data", model);
    compio_file *file = compio_open_file("data", archive);
    ASSERT_NE(file, nullptr);
    std::mt19937 rng(19);
    for (int i = 0; i < 3000; ++i) {
        const size_t size = 1 + rng() % 3000;
        const size_t pos = rng() % (model.size() - size);
        const uint8_t *from = &random[rng() % (random.size() - size)];
        ASSERT_EQ(compio_seek(file, static_cast<int64_t>(pos), COMPIO_SEEK_SET), 0);
        const auto at = model.begin() + static_cast<std::ptrdiff_t>(pos);
        switch (rng() % 3) {
        case 0:
            ASSERT_EQ(compio_write(from, size, file), size);
            std::copy(from, from + size, at);
            break;
        case 1:
            ASSERT_EQ(compio_insert(from, size, file), size);
            model.insert(at, from, from + size);
            break;
        default:
            ASSERT_EQ(compio_erase(size, file), size);
            model.erase(at, at + static_cast<std::ptrdiff_t>(size));
        }
    }
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    archive = compio_open_archive(fn, "r", &config);
    ASSERT_NE(archive, nullptr);
    EXPECT_TRUE(holds(archive, "data", model));
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
}

TEST_F(CompressionGoalTest, UnknownGoalIsRejected) {
    config.compression_goal = static_cast<compio_compression_goal>(4);
    EXPECT_EQ(compio_open_archive(fn, "w+", &config), nullptr);
}
