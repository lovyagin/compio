#include <gtest/gtest.h>

#include <string>
#include <tuple>

#include "compio.h"
#include "compio/file.hpp" // for header details (optional)
#include "compio/compio_file.hpp"
#include "test_util.hpp"

// We need access to internal archive struct for verification if needed, 
// but integration test via public API is sufficient for validation check.

class HeaderValidationTest : public ::testing::Test {
protected:
    std::string filename = tmp_name();

    void SetUp() override {
        remove(filename.c_str());
    }

    void TearDown() override {
        // cleanup
        remove(filename.c_str());
        remove((filename + ".wal").c_str());
    }
};

TEST_F(HeaderValidationTest, ValidateMaxFilesMismatch) {
    compio_config config;
    compio_build_default_config(&config);
    config.max_files = 10;
    config.block_size = 4096;

    // Create archive
    auto* archive = compio_open_archive(filename.c_str(), "w", &config);
    ASSERT_NE(archive, nullptr);
    compio_close_archive(archive);

    // Try open with different max_files
    config.max_files = 64;
    archive = compio_open_archive(filename.c_str(), "r", &config);
    
    // v5: max_files mismatch is allowed (dynamic capacity).
    // So we expect SUCCESS.
    if (archive != nullptr) {
        // Verify that we are indeed v5
        EXPECT_EQ(archive->header->magic_number, COMPIO_MAGIC_NUMBER);
        compio_close_archive(archive);
    } else {
        // If v4, failure is expected.
        // But since we write default (v5), this branch shouldn't be taken unless we reverted to v4.
        // So we fail if we expected success.
        FAIL() << "v5 archive should open even with max_files mismatch";
    }
}

TEST_F(HeaderValidationTest, ValidateBlockSizeMismatch) {
    compio_config config;
    compio_build_default_config(&config);
    config.max_files = 10;
    config.block_size = 4096;

    // Create archive
    auto* archive = compio_open_archive(filename.c_str(), "w", &config);
    ASSERT_NE(archive, nullptr);
    compio_close_archive(archive);

    // Try open with different block_size
    config.block_size = 1024;
    archive = compio_open_archive(filename.c_str(), "r", &config);
    
    // Expect failure due to mismatch
    EXPECT_EQ(archive, nullptr);
    if (archive) compio_close_archive(archive);
}

TEST_F(HeaderValidationTest, ValidateBTreeDegreeMismatch) {
    compio_config config;
    compio_build_default_config(&config);
    config.b_tree_degree = 16;
    
    // Create archive
    auto* archive = compio_open_archive(filename.c_str(), "w", &config);
    ASSERT_NE(archive, nullptr);
    compio_close_archive(archive);

    // Try open with different degree
    config.b_tree_degree = 8;
    archive = compio_open_archive(filename.c_str(), "r", &config);
    
    // Expect failure due to mismatch
    EXPECT_EQ(archive, nullptr);
    if (archive) compio_close_archive(archive);
}

TEST_F(HeaderValidationTest, SmartOpenAutoDetect) {
    compio_config config;
    compio_build_default_config(&config);
    config.max_files = 10;
    config.block_size = 4096;
    config.b_tree_degree = 8;

    // Create archive with specific parameters
    auto* archive = compio_open_archive(filename.c_str(), "w", &config);
    ASSERT_NE(archive, nullptr);
    compio_close_archive(archive);

    // Now open with all zeroes (auto-detect)
    config.max_files = 0;
    config.block_size = 0;
    config.b_tree_degree = 0;

    // Open for reading - should succeed and adopt values
    archive = compio_open_archive(filename.c_str(), "r", &config);
    ASSERT_NE(archive, nullptr) << "Smart Open failed to auto-detect parameters";
    
    // Verify that the archive adopted the file's parameters
    EXPECT_EQ(archive->config.block_size, 4096);
    EXPECT_EQ(archive->config.b_tree_degree, 8);
    
    if (archive) compio_close_archive(archive);
}

// One configuration used to take over the degree of the first archive it opened.
TEST_F(HeaderValidationTest, OpeningLeavesTheConfigurationAlone) {
    const std::string other = tmp_name();
    compio_config config;
    compio_build_default_config(&config);
    for (const auto &[name, degree, block_size] : {std::tuple{filename, 5, 4096}, {other, 40, 8192}}) {
        config.b_tree_degree = degree;
        config.block_size = block_size;
        compio_archive *archive = compio_open_archive(name.c_str(), "w", &config);
        ASSERT_NE(archive, nullptr);
        ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    }
    config.b_tree_degree = 0;
    config.block_size = 0;
    for (const std::string &name : {filename, other, filename}) {
        compio_archive *archive = compio_open_archive(name.c_str(), "r+", &config);
        ASSERT_NE(archive, nullptr) << name;
        EXPECT_EQ(config.b_tree_degree, 0);
        EXPECT_EQ(config.block_size, 0);
        ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    }
}

// Whoever lets the block size be found from the archive cannot set limits that fit it.
TEST_F(HeaderValidationTest, BlockLimitsFollowTheArchive) {
    for (const int block_size : {64, 1 << 18, 1 << 20}) {
        for (const bool deduplicate : {false, true}) {
            SCOPED_TRACE(std::to_string(block_size) + (deduplicate ? " deduplicated" : ""));
            compio_config config;
            compio_build_default_config(&config);
            config.block_size = block_size;
            config.block_size__minimum = 16;
            config.block_size__maximum = 4 * block_size;
            compio_archive *archive = compio_open_archive(filename.c_str(), "w", &config);
            ASSERT_NE(archive, nullptr);
            ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);

            compio_build_default_config(&config);
            config.block_size = 0;
            config.deduplicate = deduplicate;
            archive = compio_open_archive(filename.c_str(), "r+", &config);
            ASSERT_NE(archive, nullptr);
            EXPECT_LE(archive->config.block_size__minimum, block_size);
            EXPECT_GE(archive->config.block_size__maximum, 2 * block_size);
            compio_file *file = compio_open_file("data", archive);
            ASSERT_NE(file, nullptr);
            std::string expected(3 * block_size + 7, '\0');
            for (size_t i = 0; i < expected.size(); ++i) expected[i] = static_cast<char>(i * i >> 7);
            ASSERT_EQ(compio_write(expected.data(), expected.size(), file), expected.size());
            const std::string inserted(block_size / 2, 'i');
            ASSERT_EQ(compio_seek(file, block_size / 3, COMPIO_SEEK_SET), 0);
            ASSERT_EQ(compio_insert(inserted.data(), inserted.size(), file), inserted.size());
            expected.insert(block_size / 3, inserted);
            ASSERT_EQ(compio_erase(block_size, file), static_cast<uint64_t>(block_size));
            expected.erase(block_size / 3 + inserted.size(), block_size);
            compio_close_file(file);
            ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);

            archive = compio_open_archive(filename.c_str(), "r", &config);
            ASSERT_NE(archive, nullptr);
            file = compio_open_file("data", archive);
            ASSERT_NE(file, nullptr);
            std::string back(expected.size(), '\0');
            EXPECT_EQ(compio_get_size(file), expected.size());
            EXPECT_EQ(compio_read(back.data(), back.size(), file), back.size());
            EXPECT_TRUE(back == expected);
            compio_close_file(file);
            compio_close_archive(archive);
        }
    }
}
