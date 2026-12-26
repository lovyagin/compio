#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <random>
#include <string>
#include <vector>

#include "compio.h"
#include "compio/block_sharing.hpp"
#include "compio/compio_file.hpp"
#include "compio/file.hpp"
#include "test_util.hpp"

namespace {

using bytes = std::vector<uint8_t>;

// Compressible, and different everywhere: no two blocks are equal by chance.
bytes make_data(size_t size, uint32_t seed) {
    std::mt19937 rng(seed);
    bytes data(size);
    for (auto &byte : data) byte = static_cast<uint8_t>('a' + (rng() >> 28));
    return data;
}

std::vector<uint64_t> cut_all(const compio::content_chunker &chunker, const bytes &data) {
    std::vector<uint64_t> ends;
    for (uint64_t pos = 0; pos < data.size();) {
        pos += chunker.extend(nullptr, 0, &data[pos], data.size() - pos);
        ends.push_back(pos);
    }
    return ends;
}

} // namespace

TEST(ContentChunkerTest, SizesStayWithinTheLimitsAndNearTheTarget) {
    const compio::content_chunker chunker(4096, 512, 262144);
    const auto ends = cut_all(chunker, make_data(4 << 20, 1));
    uint64_t start = 0;
    for (size_t i = 0; i < ends.size(); ++i) {
        const uint64_t size = ends[i] - start;
        EXPECT_LE(size, 4u * 4096);
        if (i + 1 < ends.size()) { EXPECT_GE(size, 1024u); }
        start = ends[i];
    }
    const double average = static_cast<double>(4 << 20) / static_cast<double>(ends.size());
    EXPECT_GT(average, 4096 * 0.7);
    EXPECT_LT(average, 4096 * 1.6);
    // Without a pattern in the data only the maximum ends a block.
    EXPECT_EQ(cut_all(chunker, bytes(40000, 0)).front(), 4u * 4096);
}

TEST(ContentChunkerTest, PiecesOfAnySizeGiveTheSameCuts) {
    const compio::content_chunker chunker(4096, 512, 262144);
    const auto data = make_data(1 << 20, 2);
    const auto whole = cut_all(chunker, data);
    std::mt19937 rng(3);
    for (const size_t piece : {1u, 63u, 64u, 65u, 1000u, 5000u, 100000u}) {
        std::vector<uint64_t> ends;
        uint64_t start = 0, size = 0;
        for (uint64_t pos = 0; pos < data.size();) {
            const uint64_t left = std::min<uint64_t>(piece, data.size() - pos);
            for (uint64_t used = 0; used < left;) {
                const uint64_t taken = chunker.extend(&data[start], size, &data[pos + used], left - used);
                if (taken == 0) {
                    start += size;
                    size = 0;
                    ends.push_back(start);
                }
                size += taken;
                used += taken;
            }
            pos += left;
        }
        ends.push_back(start + size);
        EXPECT_EQ(ends, whole) << piece;
    }
}

TEST(ContentChunkerTest, CutsReturnAfterAnInsertion) {
    const compio::content_chunker chunker(4096, 512, 262144);
    const auto data = make_data(1 << 20, 4);
    bytes shifted = data;
    shifted.insert(shifted.begin() + 1000, {1, 2, 3, 4, 5});
    const auto before = cut_all(chunker, data);
    auto after = cut_all(chunker, shifted);
    for (auto &end : after) end -= std::min<uint64_t>(end, 5);
    std::vector<uint64_t> common;
    std::set_intersection(before.begin(), before.end(), after.begin(), after.end(), std::back_inserter(common));
    EXPECT_GE(common.size() + 5, before.size());
}

class DeduplicationTest : public ::testing::Test {
protected:
    char fn[256];
    compio_config config;
    compio_archive *archive = nullptr;

    void SetUp() override {
        generate_tmp_fn(fn, sizeof(fn));
        compio_build_default_config(&config);
        config.deduplicate = true;
        config.block_size = 4096;
        config.cache_size__blocks = 32;
        config.compression_threads = 4;
    }
    void TearDown() override {
        if (archive) compio_close_archive(archive);
        remove(fn);
        remove((std::string(fn) + ".wal").c_str());
    }

    void open(const char *mode) {
        archive = compio_open_archive(fn, mode, &config);
        ASSERT_NE(archive, nullptr);
    }
    void close() {
        ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
        archive = nullptr;
    }
    void write(const char *name, const bytes &data, size_t portion = 10000) {
        compio_file *file = compio_open_file(name, archive);
        ASSERT_NE(file, nullptr);
        for (size_t pos = 0; pos < data.size(); pos += portion) {
            const size_t size = std::min(portion, data.size() - pos);
            ASSERT_EQ(compio_write(&data[pos], size, file), size);
        }
        ASSERT_EQ(compio_close_file(file), COMPIO_SUCCESS);
    }
    void check(const std::string &name, const bytes &data) {
        compio_file *file = compio_open_file(name.c_str(), archive);
        ASSERT_NE(file, nullptr);
        ASSERT_EQ(compio_get_size(file), data.size()) << name;
        bytes back(data.size());
        ASSERT_EQ(compio_read(back.data(), back.size(), file), back.size()) << name;
        EXPECT_TRUE(back == data) << name;
        ASSERT_EQ(compio_close_file(file), COMPIO_SUCCESS);
    }

    struct layout {
        size_t entries = 0;
        size_t blocks = 0;
    };
    // Every block the index points at must be readable where it is and lie outside the free space.
    layout check_layout() {
        compio_flush(archive);
        layout result;
        const auto entries = archive->index->get_range({0, 0}, {UINT64_MAX, UINT64_MAX});
        EXPECT_TRUE(entries.has_value());
        if (!entries) return result;
        std::map<uint64_t, uint64_t> used;
        for (const auto &entry : *entries) {
            compio::storage_block stored;
            EXPECT_TRUE(stored.read_from(archive->file, entry.second.addr));
            EXPECT_EQ(stored.original_size, entry.second.size);
            used[entry.second.addr] = STORAGE_BLOCK_METASIZE + stored.size;
        }
        uint64_t end = 0;
        for (const auto &[addr, size] : used) {
            EXPECT_GE(addr, end);
            end = addr + size;
        }
        result.entries = entries->size();
        result.blocks = used.size();
        return result;
    }
    uint64_t incompat() {
        uint64_t flags = 0;
        EXPECT_EQ(compio_get_features(archive, nullptr, nullptr, &flags), 0);
        return flags;
    }
    uint64_t container() const { return std::filesystem::file_size(fn); }
};

TEST_F(DeduplicationTest, CopyWithInsertionsSharesMostBlocks) {
    const auto first = make_data(1 << 20, 10);
    bytes second = first;
    for (const size_t at : {100u, 400000u, 900000u}) {
        const auto extra = make_data(77, static_cast<uint32_t>(at));
        second.insert(second.begin() + static_cast<std::ptrdiff_t>(at), extra.begin(), extra.end());
    }
    open("w+");
    write("first", first);
    compio_flush(archive);
    const uint64_t one = container();
    EXPECT_EQ(incompat(), 0u);
    write("second", second, 3333);
    const auto shared = check_layout();
    EXPECT_LT(shared.blocks, shared.entries * 55 / 100);
    EXPECT_LT(container(), one * 12 / 10);
    EXPECT_EQ(incompat(), COMPIO_INCOMPAT_SHARED_BLOCKS);
    check("first", first);
    check("second", second);
    close();

    for (const bool enabled : {true, false}) {
        config.deduplicate = enabled;
        open("r");
        check("first", first);
        check("second", second);
        close();
    }
}

TEST_F(DeduplicationTest, WithoutDuplicatesTheFormatStaysCompatible) {
    open("w+");
    write("only", make_data(1 << 20, 11));
    const auto plain = check_layout();
    EXPECT_EQ(plain.blocks, plain.entries);
    EXPECT_EQ(incompat(), 0u);
}

TEST_F(DeduplicationTest, OwnersComeAndGoWithoutHarmToTheOthers) {
    const auto data = make_data(500000, 12);
    open("w+");
    for (const char *name : {"a", "b", "c"}) write(name, data);
    ASSERT_EQ(check_layout().entries, 3 * check_layout().blocks);
    close();

    // The references are counted again on open, also when no new duplicates are wanted.
    config.deduplicate = false;
    open("r+");
    ASSERT_EQ(compio_remove_file(archive, "a"), 0);
    compio_flush(archive); // releases what the published header still held
    compio_file *file = compio_open_file("b", archive);
    bytes changed = data;
    std::fill(changed.begin() + 1000, changed.begin() + 200000, 'z');
    ASSERT_EQ(compio_seek(file, 1000, COMPIO_SEEK_SET), 0);
    ASSERT_EQ(compio_write(&changed[1000], 199000, file), 199000u);
    ASSERT_EQ(compio_close_file(file), COMPIO_SUCCESS);
    // New data that would land in wrongly freed space.
    write("filler", make_data(700000, 13));
    check_layout();
    check("b", changed);
    check("c", data);
    ASSERT_EQ(compio_remove_file(archive, "b"), 0);
    ASSERT_EQ(compio_remove_file(archive, "filler"), 0);
    ASSERT_EQ(compio_remove_file(archive, "c"), 0);
    ASSERT_EQ(compio_defragment(archive), COMPIO_SUCCESS);
    EXPECT_LT(container(), 50000u); // the last owner has freed the space
}

TEST_F(DeduplicationTest, CompactionMovesASharedBlockOnce) {
    const auto data = make_data(500000, 14);
    open("w+");
    write("hole", make_data(500000, 15));
    write("a", data);
    write("b", data);
    const auto before = check_layout();
    ASSERT_EQ(compio_remove_file(archive, "hole"), 0);
    ASSERT_EQ(compio_defragment(archive), COMPIO_SUCCESS);
    const auto after = check_layout();
    EXPECT_EQ(after.entries, 2 * after.blocks);
    EXPECT_LT(after.blocks, before.blocks);
    check("a", data);
    check("b", data);
    // The contents moved along: a third copy still finds them.
    write("c", data);
    EXPECT_EQ(check_layout().blocks, after.blocks);
    ASSERT_EQ(compio_remove_file(archive, "a"), 0);
    write("filler", make_data(500000, 16));
    check("b", data);
    check("c", data);
}

TEST_F(DeduplicationTest, EqualBlocksOfOneFileAreShared) {
    const auto piece = make_data(100000, 17);
    bytes data;
    for (int i = 0; i < 10; ++i) data.insert(data.end(), piece.begin(), piece.end());
    open("w+");
    write("repeats", data);
    const auto shared = check_layout();
    EXPECT_LT(shared.blocks, shared.entries / 4);
    check("repeats", data);
}

TEST_F(DeduplicationTest, EqualHashesOfDifferentDataAreNotShared) {
    open("w+");
    const auto data = make_data(3000, 18);
    write("a", data);
    compio_flush(archive);
    const auto entries = archive->index->get_range({0, 0}, {UINT64_MAX, UINT64_MAX});
    ASSERT_TRUE(entries && entries->size() == 1);
    const auto other = make_data(3000, 19);
    compio::storage_block stored;
    ASSERT_TRUE(stored.read_from(archive->file, entries->front().second.addr));
    // Claim that the stored block has the other data.
    archive->allocator->sharing().remember(compio::content_hash(other.data(), other.size()),
                                           {entries->front().second.addr, stored.size, 3000, stored.codec});
    write("b", other);
    const auto layout = check_layout();
    EXPECT_EQ(layout.blocks, 2u);
    check("a", data);
    check("b", other);
}

// Rows of 8 bytes that grow slowly: worth shuffling.
bytes make_numbers(size_t count, uint32_t seed) {
    std::mt19937 rng(seed);
    uint64_t value = seed;
    bytes data;
    for (size_t i = 0; i < count; ++i) {
        value += rng() >> 12;
        for (int shift = 0; shift < 64; shift += 8) data.push_back(static_cast<uint8_t>(value >> shift));
    }
    return data;
}

TEST_F(DeduplicationTest, SharesWhateverCodecTheGoalChose) {
    for (const auto goal : {COMPIO_GOAL_FAST, COMPIO_GOAL_BALANCED, COMPIO_GOAL_SMALL}) {
        for (const int threads : {1, 4}) {
            SCOPED_TRACE(std::to_string(goal) + " " + std::to_string(threads));
            config.compression_goal = goal;
            config.byte_shuffle = true;
            config.compression_threads = threads;
            const auto numbers = make_numbers(40000, 21), text = make_data(200000, 22);
            open("w+");
            write("numbers", numbers);
            write("text", text);
            const auto once = check_layout();
            write("numbers again", numbers);
            write("text again", text);
            const auto twice = check_layout();
            EXPECT_GT(twice.entries, 2 * once.entries - 4);
            EXPECT_LE(twice.blocks, once.blocks + 2);
            EXPECT_EQ(incompat(), COMPIO_INCOMPAT_SHARED_BLOCKS | COMPIO_INCOMPAT_SHUFFLED_BLOCKS);
            close();
            open("r+");
            for (const char *name : {"numbers", "numbers again"}) check(name, numbers);
            for (const char *name : {"text", "text again"}) check(name, text);
            close();
        }
    }
}

TEST_F(DeduplicationTest, RecompressSharesTheBlocksOfAnExistingArchive) {
    compio_compressor none, lz4;
    compio_build_dummy_compressor(&none);
    compio_build_lz4_compressor(&lz4);
    const auto text = make_data(200000, 24);
    for (const auto &codec : {none, lz4}) {
        for (const int threads : {1, 4}) {
            SCOPED_TRACE(std::to_string(codec.compression_type) + " " + std::to_string(threads));
            config.compressor = codec;
            config.compression_threads = threads;
            config.deduplicate = false;
            open("w+");
            for (const char *name : {"a", "b", "c"}) write(name, text);
            const auto before = check_layout();
            EXPECT_EQ(before.blocks, before.entries);
            EXPECT_EQ(incompat(), 0u);
            close();

            config.deduplicate = true;
            open("r+");
            EXPECT_EQ(incompat(), 0u);
            for (int pass = 0; pass < 2; ++pass) {
                ASSERT_EQ(compio_recompress(archive, nullptr), COMPIO_SUCCESS);
                const auto after = check_layout();
                EXPECT_EQ(after.entries, before.entries);
                EXPECT_EQ(after.blocks * 3, before.blocks);
                EXPECT_EQ(incompat(), COMPIO_INCOMPAT_SHARED_BLOCKS);
            }
            close();
            open("r+");
            for (const char *name : {"a", "b", "c"}) check(name, text);
            close();
        }
    }
}

TEST_F(DeduplicationTest, RecompressLeavesNoShuffledBlockToShare) {
    config.compression_goal = COMPIO_GOAL_SMALL;
    config.byte_shuffle = true;
    const auto numbers = make_numbers(40000, 23);
    open("w+");
    write("a", numbers);
    write("b", numbers);
    ASSERT_LT(check_layout().blocks, check_layout().entries);
    compio_compressor lz4;
    compio_build_lz4_compressor(&lz4);
    ASSERT_EQ(compio_set_compressor(archive, &lz4), COMPIO_SUCCESS); // ends the goal
    ASSERT_EQ(compio_recompress(archive, nullptr), COMPIO_SUCCESS);
    EXPECT_EQ(incompat(), COMPIO_INCOMPAT_SHARED_BLOCKS);
    const auto entries = archive->index->get_range({0, 0}, {UINT64_MAX, UINT64_MAX});
    ASSERT_TRUE(entries.has_value());
    for (const auto &entry : *entries) {
        compio::storage_block stored;
        ASSERT_TRUE(stored.read_from(archive->file, entry.second.addr));
        EXPECT_EQ(compio::storage_block::shuffle_width(stored.codec), 0u);
    }
    EXPECT_LT(check_layout().blocks, check_layout().entries);
    check("a", numbers);
    check("b", numbers);
}

TEST_F(DeduplicationTest, RepairWritesASharedBlockToEveryOwner) {
    namespace fs = std::filesystem;
    const auto data = make_data(200000, 20);
    bytes edited = data;
    edited.insert(edited.begin() + 50000, 99, 'x');
    open("w+");
    write("data", data);
    write("edited", edited);
    ASSERT_LT(check_layout().blocks, check_layout().entries);
    close();
    const fs::path out = std::string(fn) + "_repaired";
    EXPECT_EQ(compio_repair(fn, out.string().c_str()), 2);
    for (const auto &[name, expected] : std::map<std::string, bytes>{{"data", data}, {"edited", edited}}) {
        std::ifstream in(out / name, std::ios::binary);
        const bytes repaired{std::istreambuf_iterator<char>(in), {}};
        EXPECT_TRUE(repaired == expected) << name;
    }
    fs::remove_all(out);
}

TEST_F(DeduplicationTest, RandomWorkKeepsEveryFile) {
    for (const uint32_t seed : {1u, 2u, 3u, 4u, 5u, 6u, 7u}) {
        SCOPED_TRACE(seed);
        std::mt19937 rng(seed);
        config.block_size = seed % 2 ? 1024 : 4096;
        config.block_size__minimum = 256;
        config.b_tree_degree = seed % 2 ? 3 : 16;
        config.cache_size__blocks = static_cast<int>(4 + rng() % 60);
        config.enable_wal = seed != 3;
        config.fragmentation_threshold = 20;
        config.deduplicate = true;
        config.compression_goal = static_cast<compio_compression_goal>(seed > 4 ? seed - 4 : 0);
        config.byte_shuffle = seed > 4;
        config.reserved_space_threshold = seed > 4 ? 10 : 0;
        std::map<std::string, bytes> model;
        open("w+");
        if (HasFatalFailure()) return;
        for (int step = 0; step < 250; ++step) {
            const std::string name = "f" + std::to_string(rng() % 6);
            const uint32_t action = rng() % 100;
            if (action < 35) { // a new version of another file
                bytes data = model.empty() || rng() % 4 == 0 ? make_data(1 + rng() % 60000, rng())
                                                             : std::next(model.begin(), rng() % model.size())->second;
                for (uint32_t i = rng() % 4; i > 0 && data.size() > 200; --i) {
                    const auto at = data.begin() + static_cast<std::ptrdiff_t>(rng() % (data.size() - 100));
                    if (rng() % 2) data.erase(at, at + 1 + rng() % 99);
                    else data.insert(at, 1 + rng() % 99, static_cast<uint8_t>(rng()));
                }
                if (model.count(name)) {
                    ASSERT_EQ(compio_remove_file(archive, name.c_str()), 0);
                }
                write(name.c_str(), data, 1 + rng() % 20000);
                model[name] = std::move(data);
            } else if (action < 75 && model.count(name) && !model[name].empty()) { // edits in place
                bytes &data = model[name];
                compio_file *file = compio_open_file(name.c_str(), archive);
                ASSERT_NE(file, nullptr);
                for (int i = 0; i < 5 && data.size() > 1; ++i) {
                    const size_t pos = rng() % data.size();
                    const size_t size = 1 + rng() % std::min<size_t>(3000, data.size() - pos);
                    const auto at = data.begin() + static_cast<std::ptrdiff_t>(pos);
                    const auto extra = make_data(size, rng());
                    ASSERT_EQ(compio_seek(file, static_cast<int64_t>(pos), COMPIO_SEEK_SET), 0);
                    switch (rng() % 3) {
                    case 0:
                        ASSERT_EQ(compio_write(extra.data(), size, file), size);
                        std::copy(extra.begin(), extra.end(), at);
                        break;
                    case 1:
                        ASSERT_EQ(compio_insert(extra.data(), size, file), size);
                        data.insert(at, extra.begin(), extra.end());
                        break;
                    default:
                        ASSERT_EQ(compio_erase(size, file), size);
                        data.erase(at, at + static_cast<std::ptrdiff_t>(size));
                    }
                }
                ASSERT_EQ(compio_close_file(file), COMPIO_SUCCESS);
            } else if (action < 80 && model.count(name)) {
                ASSERT_EQ(compio_remove_file(archive, name.c_str()), 0);
                model.erase(name);
            } else if (action < 85) {
                ASSERT_EQ(compio_defragment(archive), COMPIO_SUCCESS);
            } else if (action < 88) {
                compio_compressor next;
                if (rng() % 2) compio_build_zstd_compressor(&next);
                else compio_build_lz4_compressor(&next);
                ASSERT_EQ(compio_set_compressor(archive, &next), COMPIO_SUCCESS);
                config.compressor = next;
                ASSERT_EQ(compio_recompress(archive, nullptr), COMPIO_SUCCESS);
            } else if (action < 92 && config.enable_wal && !model.empty()) { // work that is taken back
                ASSERT_EQ(compio_begin_transaction(archive), COMPIO_SUCCESS);
                write("dropped", std::next(model.begin(), rng() % model.size())->second);
                if (model.count(name)) {
                    ASSERT_EQ(compio_remove_file(archive, name.c_str()), 0);
                }
                write("dropped too", make_data(30000, rng()));
                ASSERT_EQ(compio_abort_transaction(archive), COMPIO_SUCCESS);
            } else if (action < 97) {
                close();
                config.deduplicate = rng() % 4 != 0;
                open("r+");
            } else {
                compio_flush(archive);
            }
            if (HasFatalFailure()) return;
            if (step % 10 == 0) {
                check_layout();
                for (const auto &[file, data] : model) check(file, data);
            }
            if (HasFailure()) {
                ADD_FAILURE() << "step " << step << " action " << action;
                return;
            }
        }
        for (const auto &[file, data] : model) {
            check(file, data);
            ASSERT_EQ(compio_remove_file(archive, file.c_str()), 0);
        }
        // Nothing leaks: without files the archive shrinks to its fixed parts.
        ASSERT_EQ(compio_defragment(archive), COMPIO_SUCCESS);
        EXPECT_LT(container(), 60000u);
        close();
    }
}
