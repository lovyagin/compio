#include <gtest/gtest.h>

#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "compio.h"
#include "compio/byte_shuffle.hpp"
#include "compio/codec_chooser.hpp"
#include "compio/compio_file.hpp"
#include "compio/file.hpp"
#include "test_util.hpp"

namespace {

namespace byte_shuffle = compio::byte_shuffle;
using bytes = std::vector<uint8_t>;
using compio::storage_block;

constexpr size_t block_size = 16384;

bytes noise(size_t size, uint32_t seed) {
    std::mt19937 rng(seed);
    bytes data(size);
    for (auto &byte : data) byte = static_cast<uint8_t>(rng() >> 24);
    return data;
}

bytes text(size_t size, uint32_t seed) {
    static const char *const words[] = {"block ", "archive ", "header ", "index ", "of ", "the ", "journal ", "to "};
    std::mt19937 rng(seed);
    bytes data;
    while (data.size() < size) {
        for (const char *c = words[rng() >> 29]; *c; ++c) data.push_back(static_cast<uint8_t>(*c));
        if (rng() >> 30 == 0) data.push_back(static_cast<uint8_t>('0' + rng() % 10));
    }
    data.resize(size);
    return data;
}

// Points of a slowly moving object: rows of three doubles whose low bytes are random.
bytes points(size_t size, uint32_t seed) {
    std::mt19937_64 rng(seed);
    std::uniform_real_distribution<double> step(-1e-4, 1e-4);
    double at[3] = {0.3, -0.7, 100.5};
    bytes data(size / 24 * 24 + 24);
    for (size_t row = 0; row * 24 < data.size(); ++row) {
        for (double &x : at) x += step(rng);
        std::memcpy(&data[row * 24], at, sizeof(at));
    }
    data.resize(size);
    return data;
}

// The definition, one byte at a time.
bytes shuffled_by_definition(const bytes &in, unsigned width) {
    bytes out = in;
    const size_t rows = in.size() / width;
    for (size_t row = 0; row < rows; ++row) {
        for (size_t column = 0; column < width; ++column) {
            const uint8_t above = row ? in[(row - 1) * width + column] : 0;
            out[column * rows + row] = static_cast<uint8_t>(in[row * width + column] - above);
        }
    }
    return out;
}

} // namespace

TEST(ByteShuffleTest, MatchesTheDefinitionAndIsUndone) {
    std::mt19937 rng(1);
    for (unsigned width = byte_shuffle::min_width; width <= byte_shuffle::max_width; ++width) {
        for (int attempt = 0; attempt < 60; ++attempt) {
            const bytes in = noise(rng() % (attempt < 40 ? 20 * width : 3), rng());
            constexpr size_t guard = 16;
            bytes out(in.size() + guard, 0xEE), back(in.size() + guard, 0xEE);
            byte_shuffle::apply(in.data(), in.size(), width, out.data());
            byte_shuffle::undo(out.data(), in.size(), width, back.data());
            for (size_t i = 0; i < guard; ++i) {
                ASSERT_EQ(out[in.size() + i], 0xEE) << width;
                ASSERT_EQ(back[in.size() + i], 0xEE) << width;
            }
            out.resize(in.size());
            back.resize(in.size());
            ASSERT_EQ(out, shuffled_by_definition(in, width)) << width << " " << in.size();
            ASSERT_EQ(back, in) << width << " " << in.size();
        }
    }
}

TEST(ByteShuffleTest, FindsTheRowWidth) {
    const bytes rows = points(block_size, 2);
    EXPECT_EQ(byte_shuffle::detect(rows.data(), rows.size()), 24u);
    // A block may begin inside a row.
    EXPECT_EQ(byte_shuffle::detect(rows.data() + 5, rows.size() - 5), 24u);
    EXPECT_TRUE(byte_shuffle::suits(rows.data(), rows.size(), 24));

    bytes samples(block_size);
    for (size_t i = 0; i < block_size / 2; ++i) {
        const auto value = static_cast<uint16_t>(2000 + 300 * std::sin(static_cast<double>(i) / 50));
        std::memcpy(&samples[2 * i], &value, 2);
    }
    EXPECT_EQ(byte_shuffle::detect(samples.data(), samples.size()), 2u);
}

TEST(ByteShuffleTest, FindsNoRowsInTextNoiseAndLittleData) {
    const bytes random = noise(block_size, 3);
    const bytes words = text(block_size, 4);
    EXPECT_EQ(byte_shuffle::detect(random.data(), random.size()), 0u);
    EXPECT_FALSE(byte_shuffle::suits(random.data(), random.size(), 24));
    EXPECT_EQ(byte_shuffle::detect(words.data(), words.size()), 0u);
    const bytes same(100, 7);
    for (size_t size = 0; size <= same.size(); ++size) {
        EXPECT_EQ(byte_shuffle::detect(same.data(), size), 0u);
        EXPECT_FALSE(byte_shuffle::suits(same.data(), size, 2));
    }
}

TEST(ByteShuffleTest, CodecNumbersDoNotCollide) {
    const uint32_t codec = storage_block::make_codec(COMPIO_COMPRESS_ZSTD, byte_shuffle::max_width);
    EXPECT_LT(codec, static_cast<uint32_t>(COMPIO_COMPRESS_CUSTOM));
    EXPECT_EQ(storage_block::shuffle_width(codec), byte_shuffle::max_width);
    EXPECT_EQ(storage_block::compression_type(codec), static_cast<uint32_t>(COMPIO_COMPRESS_ZSTD));
    const uint32_t external = COMPIO_COMPRESS_CUSTOM + 0x1804;
    EXPECT_EQ(storage_block::shuffle_width(external), 0u);
    EXPECT_EQ(storage_block::compression_type(external), external);
}

TEST(ByteShuffleTest, ABlockWithoutRowsIsPackedPlainlyAndAsksForAProbe) {
    compio::codec_chooser chooser(COMPIO_GOAL_BALANCED, true);
    const bytes rows = points(40 * block_size, 5);
    auto feed = [&](const uint8_t *data) {
        storage_block packed;
        const auto plan = chooser.next(1);
        chooser.learn(1, plan, chooser.pack(plan, data, block_size, packed));
        return packed.codec;
    };
    for (size_t i = 0; i < 40; ++i) EXPECT_EQ(storage_block::shuffle_width(feed(&rows[i * block_size])), 24u) << i;
    const bytes words = text(block_size, 6);
    auto plan = chooser.next(1);
    while (plan.how == compio::codec_chooser::probe) plan = chooser.next(1);
    ASSERT_EQ(plan.width, 24u);
    storage_block packed;
    const auto result = chooser.pack(plan, words.data(), block_size, packed);
    EXPECT_EQ(storage_block::shuffle_width(packed.codec), 0u);
    EXPECT_NE(packed.codec, storage_block::codec_stored);
    chooser.learn(1, plan, result);
    EXPECT_EQ(chooser.next(1).how, compio::codec_chooser::probe);
}

class ByteShuffleArchiveTest : public ::testing::Test {
protected:
    char fn[256];
    compio_config config;

    void SetUp() override {
        generate_tmp_fn(fn, sizeof(fn));
        compio_build_default_config(&config);
        config.compression_goal = COMPIO_GOAL_BALANCED;
        config.byte_shuffle = true;
        config.compression_threads = 4;
        config.cache_size__blocks = 64;
    }
    void TearDown() override {
        remove(fn);
        remove((std::string(fn) + ".wal").c_str());
    }

    compio_archive *open(const char *mode) {
        compio_archive *archive = compio_open_archive(fn, mode, &config);
        EXPECT_NE(archive, nullptr);
        return archive;
    }

    static void write_file(compio_archive *archive, const char *name, const bytes &data) {
        compio_file *file = compio_open_file(name, archive);
        ASSERT_NE(file, nullptr);
        ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
        ASSERT_EQ(compio_close_file(file), COMPIO_SUCCESS);
    }

    static bool holds(compio_archive *archive, const char *name, const bytes &data) {
        compio_file *file = compio_open_file(name, archive);
        if (!file) return false;
        bytes back(data.size());
        const uint64_t got = compio_read(back.data(), back.size(), file);
        compio_close_file(file);
        return got == data.size() && back == data;
    }

    // How many blocks have rows of each width.
    static std::map<unsigned, size_t> widths(compio_archive *archive) {
        compio_flush(archive);
        std::map<unsigned, size_t> result;
        const auto blocks = archive->index->get_range({0, 0}, {UINT64_MAX, UINT64_MAX});
        EXPECT_TRUE(blocks.has_value());
        if (!blocks) return result;
        for (const auto &entry : *blocks) {
            storage_block stored;
            EXPECT_TRUE(stored.read_from(archive->file, entry.second.addr));
            ++result[storage_block::shuffle_width(stored.codec)];
        }
        return result;
    }

    static uint64_t features(compio_archive *archive) {
        uint64_t incompat = 0;
        EXPECT_EQ(compio_get_features(archive, nullptr, nullptr, &incompat), COMPIO_SUCCESS);
        return incompat;
    }
};

TEST_F(ByteShuffleArchiveTest, NumbersShrinkAndAnyConfigReadsThem) {
    const bytes rows = points(200 * block_size, 7);
    const bytes words = text(200 * block_size, 8);
    for (const auto goal : {COMPIO_GOAL_BALANCED, COMPIO_GOAL_SMALL}) {
        config.compression_goal = goal;
        config.byte_shuffle = true;
        config.compression_threads = 4;
        compio_archive *archive = open("w+");
        ASSERT_NE(archive, nullptr);
        write_file(archive, "words", words);
        EXPECT_EQ(widths(archive), (std::map<unsigned, size_t>{{0, 200}})) << goal;
        EXPECT_EQ(features(archive), 0u) << goal;
        write_file(archive, "rows", rows);
        EXPECT_EQ(widths(archive), (std::map<unsigned, size_t>{{0, 200}, {24, 200}})) << goal;
        EXPECT_EQ(features(archive), COMPIO_INCOMPAT_SHUFFLED_BLOCKS) << goal;
        ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);

        config.compression_goal = COMPIO_GOAL_NONE;
        config.byte_shuffle = false;
        for (const int threads : {1, 4}) {
            config.compression_threads = threads;
            archive = open("r");
            ASSERT_NE(archive, nullptr);
            EXPECT_EQ(features(archive), COMPIO_INCOMPAT_SHUFFLED_BLOCKS) << goal;
            EXPECT_TRUE(holds(archive, "rows", rows)) << goal;
            EXPECT_TRUE(holds(archive, "words", words)) << goal;
            ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
        }
    }
}

TEST_F(ByteShuffleArchiveTest, SpeedGoalShufflesOnlyWhatShrinksALot) {
    config.compression_goal = COMPIO_GOAL_FAST;
    bytes counters(100 * block_size);
    for (uint32_t i = 0; i < counters.size() / 4; ++i) {
        const uint32_t value = 1000000 + 37 * i;
        std::memcpy(&counters[4 * i], &value, 4);
    }
    const bytes rows = points(100 * block_size, 19);
    compio_archive *archive = open("w+");
    ASSERT_NE(archive, nullptr);
    write_file(archive, "rows", rows);
    EXPECT_EQ(widths(archive), (std::map<unsigned, size_t>{{0, 100}}));
    write_file(archive, "counters", counters);
    EXPECT_EQ(widths(archive), (std::map<unsigned, size_t>{{0, 100}, {4, 100}}));
    EXPECT_TRUE(holds(archive, "rows", rows));
    EXPECT_TRUE(holds(archive, "counters", counters));
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
}

TEST_F(ByteShuffleArchiveTest, IsOffByDefaultAndNeedsAGoal) {
    compio_config plain;
    compio_build_default_config(&plain);
    EXPECT_FALSE(plain.byte_shuffle);
    config.byte_shuffle = false;
    compio_archive *archive = open("w+");
    ASSERT_NE(archive, nullptr);
    write_file(archive, "rows", points(100 * block_size, 9));
    EXPECT_EQ(widths(archive), (std::map<unsigned, size_t>{{0, 100}}));
    EXPECT_EQ(features(archive), 0u);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);

    config.byte_shuffle = true;
    config.compression_goal = COMPIO_GOAL_NONE;
    EXPECT_EQ(compio_open_archive(fn, "w+", &config), nullptr);
}

TEST_F(ByteShuffleArchiveTest, RecompressMakesTheArchiveReadableByOlderVersions) {
    const bytes rows = points(150 * block_size, 10);
    compio_archive *archive = open("w+");
    ASSERT_NE(archive, nullptr);
    write_file(archive, "rows", rows);
    uint64_t rewritten = 0;
    ASSERT_EQ(compio_recompress(archive, &rewritten), COMPIO_SUCCESS);
    EXPECT_EQ(rewritten, 150u);
    EXPECT_EQ(features(archive), COMPIO_INCOMPAT_SHUFFLED_BLOCKS);

    compio_compressor zstd;
    compio_build_zstd_compressor(&zstd);
    ASSERT_EQ(compio_set_compressor(archive, &zstd), COMPIO_SUCCESS);
    ASSERT_EQ(compio_recompress(archive, &rewritten), COMPIO_SUCCESS);
    EXPECT_EQ(rewritten, 150u);
    EXPECT_EQ(widths(archive), (std::map<unsigned, size_t>{{0, 150}}));
    EXPECT_EQ(features(archive), 0u);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);

    config.allow_compressor_change = true;
    archive = open("r+");
    ASSERT_NE(archive, nullptr);
    EXPECT_EQ(features(archive), 0u);
    EXPECT_TRUE(holds(archive, "rows", rows));
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
}

TEST_F(ByteShuffleArchiveTest, RecompressKeepsTheFlagWhileBlocksAreShuffled) {
    // Shuffled blocks leave the cache long before the end, the last ones written are plain.
    compio_archive *archive = open("w+");
    ASSERT_NE(archive, nullptr);
    write_file(archive, "words 1", text(150 * block_size, 20));
    write_file(archive, "rows", points(150 * block_size, 21));
    write_file(archive, "words 2", text(150 * block_size, 22));
    uint64_t rewritten = 0;
    ASSERT_EQ(compio_recompress(archive, &rewritten), COMPIO_SUCCESS);
    EXPECT_EQ(rewritten, 450u);
    EXPECT_EQ(widths(archive), (std::map<unsigned, size_t>{{0, 300}, {24, 150}}));
    EXPECT_EQ(features(archive), COMPIO_INCOMPAT_SHUFFLED_BLOCKS);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
}

TEST_F(ByteShuffleArchiveTest, AnAbortTakesTheFlagBack) {
    compio_archive *archive = open("w+");
    ASSERT_NE(archive, nullptr);
    write_file(archive, "words", text(20 * block_size, 11));
    ASSERT_EQ(compio_begin_transaction(archive), COMPIO_SUCCESS);
    // More than the cache holds, so that blocks are written before the abort.
    const bytes rows = points(200 * block_size, 12);
    write_file(archive, "rows", rows);
    ASSERT_EQ(compio_abort_transaction(archive), COMPIO_SUCCESS);
    EXPECT_EQ(features(archive), 0u);
    write_file(archive, "rows", rows);
    EXPECT_EQ(widths(archive).at(24), 200u);
    EXPECT_EQ(features(archive), COMPIO_INCOMPAT_SHUFFLED_BLOCKS);
    EXPECT_TRUE(holds(archive, "rows", rows));
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
}

TEST_F(ByteShuffleArchiveTest, AnUnknownWidthOrDamagedDataFailsTheRead) {
    const bytes rows = points(8 * block_size, 13);
    compio_archive *archive = open("w+");
    ASSERT_NE(archive, nullptr);
    write_file(archive, "rows", rows);
    compio_flush(archive);
    const auto blocks = archive->index->get_range({0, 0}, {UINT64_MAX, UINT64_MAX});
    ASSERT_TRUE(blocks.has_value());
    storage_block stored;
    ASSERT_TRUE(stored.read_from(archive->file, blocks->front().second.addr));
    bytes out(stored.original_size);
    ASSERT_TRUE(archive->compressors.decode(stored, out.data()));
    EXPECT_EQ(std::memcmp(out.data(), rows.data(), out.size()), 0);

    const uint32_t codec = stored.codec;
    for (const uint32_t bad : {storage_block::make_codec(COMPIO_COMPRESS_ZSTD, 1),
                               storage_block::make_codec(COMPIO_COMPRESS_ZSTD, byte_shuffle::max_width + 1),
                               storage_block::make_codec(0, 24), storage_block::make_codec(9, 24)}) {
        stored.codec = bad;
        errno = 0;
        EXPECT_FALSE(archive->compressors.decode(stored, out.data())) << bad;
        EXPECT_EQ(errno, ENOTSUP) << bad;
    }
    stored.codec = codec;
    stored.size /= 2;
    errno = 0;
    EXPECT_FALSE(archive->compressors.decode(stored, out.data()));
    EXPECT_EQ(errno, EIO);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
}

TEST_F(ByteShuffleArchiveTest, RepairUnpacksShuffledBlocks) {
    const bytes rows = points(50 * block_size + 77, 14);
    compio_archive *archive = open("w+");
    ASSERT_NE(archive, nullptr);
    write_file(archive, "rows", rows);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    const std::string dir = std::string(fn) + "_repaired";
    ASSERT_EQ(compio_repair(fn, dir.c_str()), 1);
    std::ifstream in(dir + "/rows", std::ios::binary);
    const bytes back{std::istreambuf_iterator<char>(in), {}};
    EXPECT_TRUE(back == rows);
    in.close();
    std::filesystem::remove_all(dir);
}

TEST_F(ByteShuffleArchiveTest, RandomEditsKeepTheData) {
    for (const auto goal : {COMPIO_GOAL_FAST, COMPIO_GOAL_SMALL}) {
        config.compression_goal = goal;
        bytes model = points(100 * block_size, 15);
        const bytes other_rows = points(1 << 20, 16);
        const bytes words = text(1 << 20, 17);
        compio_archive *archive = open("w+");
        ASSERT_NE(archive, nullptr);
        write_file(archive, "data", model);
        compio_file *file = compio_open_file("data", archive);
        ASSERT_NE(file, nullptr);
        std::mt19937 rng(18);
        for (int i = 0; i < 2000; ++i) {
            const size_t size = 1 + rng() % 3000;
            const size_t pos = rng() % (model.size() - size);
            const bytes &source = rng() % 2 ? other_rows : words;
            const uint8_t *from = &source[rng() % (source.size() - size)];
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
        archive = open("r");
        ASSERT_NE(archive, nullptr);
        EXPECT_TRUE(holds(archive, "data", model));
        ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    }
}
