// Archives that a kill or a damaged disk leaves: they are refused, reported or restored, never misread.
#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "compio.h"
#include "compio/compio_file.hpp"
#include "test_util.hpp"

namespace {

using bytes = std::vector<uint8_t>;

class DamagedArchiveTest : public ::testing::Test {
protected:
    char name[256];
    std::string path, killed;
    compio_config config;

    void SetUp() override {
        generate_tmp_fn(name, sizeof(name));
        path = name;
        killed = path + ".killed";
        compio_build_default_config(&config);
        config.block_size = 256;
        config.block_size__minimum = 64;
        config.block_size__maximum = 512;
        config.b_tree_degree = 2;
        config.auto_batch_size = 0;
        config.fragmentation_threshold = 100;
        compio_build_compressor_by_type(&config.compressor, COMPIO_COMPRESS_DUMMY);
    }

    void TearDown() override {
        for (const auto &file : {path, killed}) {
            std::error_code ignored;
            std::filesystem::remove(file, ignored);
            std::filesystem::remove(file + ".wal", ignored);
        }
    }

    static bytes load(const std::string &file) {
        std::ifstream in(file, std::ios::binary);
        return bytes(std::istreambuf_iterator<char>(in), {});
    }

    static void save(const std::string &file, const bytes &data) {
        std::ofstream(file, std::ios::binary).write(reinterpret_cast<const char *>(data.data()),
                                                    static_cast<std::streamsize>(data.size()));
    }

    // What is left when the process is killed now.
    void kill() const {
        save(killed, load(path));
        save(killed + ".wal", load(path + ".wal"));
    }

    static bytes pattern(size_t size) {
        bytes data(size);
        for (size_t i = 0; i < size; ++i) data[i] = static_cast<uint8_t>(i * i >> 7 ^ i);
        return data;
    }

    static bytes contents(compio_archive *archive) {
        compio_file *file = compio_open_file("a", archive);
        EXPECT_NE(file, nullptr);
        bytes data(compio_get_size(file));
        EXPECT_EQ(compio_read(data.data(), data.size(), file), data.size());
        compio_close_file(file);
        return data;
    }

    void create(const bytes &data) {
        config.enable_wal = false;
        compio_archive *archive = compio_open_archive(path.c_str(), "w", &config);
        ASSERT_NE(archive, nullptr);
        compio_file *file = compio_open_file("a", archive);
        ASSERT_NE(file, nullptr);
        ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
        ASSERT_EQ(compio_close_file(file), 0);
        ASSERT_EQ(compio_close_archive(archive), 0);
    }
};

} // namespace

TEST_F(DamagedArchiveTest, NewArchiveSurvivesAKillBeforeItsFirstFlush) {
    const bytes data = pattern(3000);
    for (const auto mode : {COMPIO_WAL_SYNC_ALWAYS, COMPIO_WAL_SYNC_NORMAL}) {
        for (const char *open_mode : {"w", "a+"}) {
            std::filesystem::remove(path);
            config.wal_sync_mode = mode;
            compio_archive *archive = compio_open_archive(path.c_str(), open_mode, &config);
            ASSERT_NE(archive, nullptr);
            compio_file *file = compio_open_file("a", archive);
            ASSERT_NE(file, nullptr);
            ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
            kill();
            compio_close_file(file);
            compio_close_archive(archive);

            archive = compio_open_archive(killed.c_str(), "r+", &config);
            ASSERT_NE(archive, nullptr);
            EXPECT_TRUE(contents(archive) == data);
            EXPECT_EQ(compio_close_archive(archive), 0);
        }
    }
}

TEST_F(DamagedArchiveTest, NewArchiveKilledAtOnceIsEmpty) {
    compio_archive *archive = compio_open_archive(path.c_str(), "w", &config);
    ASSERT_NE(archive, nullptr);
    kill();
    compio_close_archive(archive);
    const bytes left = load(killed);
    for (const char *mode : {"r", "r+", "a"}) {
        archive = compio_open_archive(killed.c_str(), mode, &config);
        ASSERT_NE(archive, nullptr) << mode;
        if (mode[0] == 'r' && mode[1] == 0) {
            errno = 0;
            EXPECT_EQ(compio_open_file("a", archive), nullptr);
            EXPECT_EQ(errno, EROFS);
            EXPECT_EQ(compio_close_archive(archive), 0);
            EXPECT_TRUE(load(killed) == left);
            continue;
        }
        compio_file *file = compio_open_file("a", archive);
        ASSERT_NE(file, nullptr) << mode;
        EXPECT_EQ(compio_write("data", 4, file), 4u) << mode;
        EXPECT_EQ(compio_close_file(file), 0) << mode;
        EXPECT_EQ(compio_close_archive(archive), 0) << mode;
    }
    archive = compio_open_archive(killed.c_str(), "r", &config);
    ASSERT_NE(archive, nullptr);
    EXPECT_EQ(contents(archive).size(), 8u);
    compio_close_archive(archive);
}

// The previous header refers to space that later changes were free to reuse.
TEST_F(DamagedArchiveTest, JournalOfADamagedHeaderIsNotIgnored) {
    config.wal_sync_mode = COMPIO_WAL_SYNC_ALWAYS;
    compio_archive *archive = compio_open_archive(path.c_str(), "w", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("a", archive);
    ASSERT_NE(file, nullptr);
    const bytes data = pattern(3000);
    ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
    ASSERT_EQ(compio_flush(archive), 0);
    ASSERT_EQ(compio_write("more", 4, file), 4u);
    kill();
    const size_t slot = archive->current_header_slot == 0 ? 0 : readonly(archive->header, compio::header)->disk_size();
    compio_close_file(file);
    compio_close_archive(archive);

    bytes archive_bytes = load(killed);
    archive_bytes[slot + 100] ^= 0xFF;
    save(killed, archive_bytes);
    const bytes journal = load(killed + ".wal");
    ASSERT_FALSE(journal.empty());
    errno = 0;
    EXPECT_EQ(compio_open_archive(killed.c_str(), "r+", &config), nullptr);
    EXPECT_EQ(errno, EIO);
    EXPECT_TRUE(load(killed) == archive_bytes);
    EXPECT_TRUE(load(killed + ".wal") == journal);
}

// A copy of a node has a valid checksum wherever it is, and may lead back to a node above it. One whose
// keys fit cannot be told from the right one, but nothing may crash or loop.
TEST_F(DamagedArchiveTest, IndexNodeInThePlaceOfAnotherDoesNotLoop) {
    const bytes data = pattern(20000);
    create(data);
    compio_archive *archive = compio_open_archive(path.c_str(), "r", &config);
    ASSERT_NE(archive, nullptr);
    uint64_t node_size = 0;
    const auto nodes = archive->index->collect_node_addresses(node_size);
    ASSERT_TRUE(nodes);
    const uint64_t root = readonly(archive->header, compio::header)->index_root;
    compio_close_archive(archive);
    ASSERT_GT(nodes->size(), 5u);
    const bytes whole = load(path);
    int tried = 0, noticed = 0;

    for (const uint64_t from : {root, (*nodes)[0], nodes->back()}) {
        for (const uint64_t to : *nodes) {
            if (to == from) continue;
            bytes damaged = whole;
            const size_t size = static_cast<size_t>(std::min<uint64_t>(node_size, whole.size() - std::max(from, to)));
            std::copy_n(whole.begin() + static_cast<ptrdiff_t>(from), size, damaged.begin() + static_cast<ptrdiff_t>(to));
            save(killed, damaged);
            archive = compio_open_archive(killed.c_str(), "r+", &config);
            if (!archive) continue;
            compio_file *file = compio_open_file("a", archive);
            ASSERT_NE(file, nullptr);
            bytes back(data.size());
            const uint64_t got = compio_read(back.data(), back.size(), file);
            ++tried;
            noticed += got < data.size();
#ifdef NDEBUG // a debug build stops at an index that is out of order
            for (uint64_t at = 0; at < data.size(); at += 1500) {
                compio_seek(file, static_cast<int64_t>(at), COMPIO_SEEK_SET);
                compio_insert("inserted", 8, file);
                compio_erase(300, file);
            }
#endif
            compio_close_file(file);
            compio_close_archive(archive);
        }
    }
    EXPECT_GT(noticed, tried / 2);
}

// A block shorter than the index says must not make the read loop forever.
TEST_F(DamagedArchiveTest, BlockInThePlaceOfALongerOneIsNoticed) {
    const bytes data = pattern(256 * 6 + 70);
    create(data);
    compio_archive *archive = compio_open_archive(path.c_str(), "r", &config);
    ASSERT_NE(archive, nullptr);
    const auto blocks = archive->index->get_range({0, 0}, {UINT64_MAX, UINT64_MAX});
    ASSERT_TRUE(blocks);
    compio_close_archive(archive);
    const auto by_size = [](const auto &a, const auto &b) { return a.second.size < b.second.size; };
    const auto shortest = std::min_element(blocks->begin(), blocks->end(), by_size)->second;
    const auto longest = std::max_element(blocks->begin(), blocks->end(), by_size)->second;
    ASSERT_LT(shortest.size, longest.size);

    bytes damaged = load(path);
    const size_t copied = static_cast<size_t>(std::min<uint64_t>(shortest.size + 64, damaged.size() - std::max(shortest.addr, longest.addr)));
    std::copy_n(damaged.begin() + static_cast<ptrdiff_t>(shortest.addr), copied, damaged.begin() + static_cast<ptrdiff_t>(longest.addr));
    save(killed, damaged);
    archive = compio_open_archive(killed.c_str(), "r", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("a", archive);
    ASSERT_NE(file, nullptr);
    bytes back(data.size());
    errno = 0;
    EXPECT_LT(compio_read(back.data(), back.size(), file), data.size());
    EXPECT_EQ(errno, EIO);
    compio_close_file(file);
    compio_close_archive(archive);
}
