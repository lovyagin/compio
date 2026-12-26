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
