// Archives of earlier versions must open as long as the format promises it, see tests/golden.
#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

#include "compio.h"
#include "compio/utils.hpp"
#include "test_util.hpp"

namespace {

using bytes = std::vector<uint8_t>;

bytes text(unsigned seed, size_t size) {
    bytes data(size);
    for (size_t i = 0; i < size; ++i) data[i] = static_cast<uint8_t>('a' + (i * seed / 7 + i / 50) % 23);
    return data;
}

bytes edited() {
    bytes data = text(3, 6000);
    const bytes inserted = text(5, 700);
    data.insert(data.begin() + 2000, inserted.begin(), inserted.end());
    data.erase(data.begin() + 100, data.begin() + 1000);
    return data;
}

// Little-endian on every machine, like the archives themselves.
bytes numbers() {
    bytes data(2 * 600 * sizeof(double));
    for (size_t i = 0; i < 1200; ++i) {
        const double value = 1.0 / static_cast<double>(i % 600 + 3);
        uint64_t bits;
        std::memcpy(&bits, &value, sizeof(bits));
        if (compio::is_big_endian()) compio::swap_uint64(&bits);
        std::memcpy(&data[i * sizeof(bits)], &bits, sizeof(bits));
    }
    return data;
}

} // namespace

class GoldenArchiveTest : public ::testing::TestWithParam<const char *> {
protected:
    char name[256];
    std::string path;
    compio_config config;

    void SetUp() override {
        generate_tmp_fn(name, sizeof(name));
        path = name;
        const std::string golden = std::string(COMPIO_GOLDEN_DIR) + "/" + GetParam();
        const auto overwrite = std::filesystem::copy_options::overwrite_existing;
        std::filesystem::copy_file(golden, path, overwrite);
        if (std::filesystem::exists(golden + ".wal")) std::filesystem::copy_file(golden + ".wal", path + ".wal", overwrite);
        compio_build_default_config(&config);
        config.block_size = 0;
        config.b_tree_degree = 0;
        config.allow_compressor_change = true;
    }

    void TearDown() override {
        std::error_code ignored;
        std::filesystem::remove(path, ignored);
        std::filesystem::remove(path + ".wal", ignored);
    }

    static bytes contents(compio_archive *archive, const char *file_name) {
        compio_file *file = compio_open_file(file_name, archive);
        EXPECT_NE(file, nullptr) << file_name;
        if (!file) return {};
        bytes data(compio_get_size(file));
        EXPECT_EQ(compio_read(data.data(), data.size(), file), data.size()) << file_name;
        compio_close_file(file);
        return data;
    }

    static void verify(compio_archive *archive, const bytes &late) {
        EXPECT_TRUE(contents(archive, "edited") == edited());
        EXPECT_TRUE(contents(archive, "numbers") == numbers());
        EXPECT_TRUE(contents(archive, "late") == late);
        EXPECT_NE(compio_remove_file(archive, "removed"), 0);
    }
};

TEST_P(GoldenArchiveTest, OpensAndTakesChanges) {
    bytes late = text(11, 1500);
    if (!std::filesystem::exists(path + ".wal")) {
        compio_archive *archive = compio_open_archive(path.c_str(), "r", &config);
        ASSERT_NE(archive, nullptr);
        EXPECT_TRUE(contents(archive, "edited") == edited());
        EXPECT_TRUE(contents(archive, "numbers") == numbers());
        EXPECT_TRUE(contents(archive, "late") == late);
        ASSERT_EQ(compio_close_archive(archive), 0);
    }
    compio_archive *archive = compio_open_archive(path.c_str(), "r+", &config);
    ASSERT_NE(archive, nullptr);
    verify(archive, late);
    compio_file *file = compio_open_file("late", archive);
    ASSERT_NE(file, nullptr);
    ASSERT_EQ(compio_seek(file, 777, COMPIO_SEEK_SET), 0);
    ASSERT_EQ(compio_insert("current", 7, file), 7u);
    late.insert(late.begin() + 777, {'c', 'u', 'r', 'r', 'e', 'n', 't'});
    ASSERT_EQ(compio_close_file(file), 0);
    ASSERT_EQ(compio_defragment(archive), 0);
    verify(archive, late);
    ASSERT_EQ(compio_close_archive(archive), 0);
    archive = compio_open_archive(path.c_str(), "r", &config);
    ASSERT_NE(archive, nullptr);
    EXPECT_TRUE(contents(archive, "late") == late);
    ASSERT_EQ(compio_close_archive(archive), 0);
}

INSTANTIATE_TEST_SUITE_P(Versions, GoldenArchiveTest,
                         ::testing::Values("flags_zstd", "images_zstd", "images_zstd_killed",
                                           "operations_dummy", "operations_zlib", "operations_lz4", "operations_zstd",
                                           "operations_brotli", "operations_zstd_killed", "features", "features_killed"),
                         [](const auto &info) { return std::string(info.param); });
