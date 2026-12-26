#include "gtest/gtest.h"
#include "compio.h"
#include "compio/utils.hpp"
#include <vector>
#include <string>
#include <cstdio>
#include <fstream>
#include <random>

#include "test_util.hpp"

class ChecksumTest : public ::testing::Test {
protected:
    std::string filename;
    compio_archive* archive = nullptr;

    void SetUp() override {
        char fn[256];
        generate_tmp_fn(fn, sizeof(fn));
        filename = fn;
    }

    void TearDown() override {
        if (archive) {
            compio_close_archive(archive);
            archive = nullptr;
        }
        std::remove(filename.c_str());
        std::remove((filename + ".wal").c_str());
    }
};

TEST_F(ChecksumTest, MixedChecksums) {
    compio_config config;
    
    // 1. Create archive with FNV1a explicitly
    compio_build_default_config(&config);
    config.checksum_type = COMPIO_CHECKSUM_FNV1A;
    config.wal_max_size_bytes = 0; // Disable WAL for simplicity if needed, but default is fine
    
    archive = compio_open_archive(filename.c_str(), "w", &config); // "w" creates new
    ASSERT_NE(archive, nullptr);
    
    compio_file* f1 = compio_open_file("fnv1a_file", archive);
    ASSERT_NE(f1, nullptr);
    std::string data1 = "This is FNV1a data";
    ASSERT_EQ(compio_write(data1.data(), data1.size(), f1), data1.size());
    compio_close_file(f1);
    
    compio_close_archive(archive);
    archive = nullptr;
    
    // 2. Open with default config (should be CRC32C now)
    compio_build_default_config(&config);
    ASSERT_EQ(config.checksum_type, COMPIO_CHECKSUM_CRC32C); 
    
    archive = compio_open_archive(filename.c_str(), "r+", &config); // "r+" opens existing
    ASSERT_NE(archive, nullptr);
    
    // 3. Read FNV1a data (should work via backward compatibility)
    f1 = compio_open_file("fnv1a_file", archive);
    ASSERT_NE(f1, nullptr);
    std::vector<char> buf1(data1.size());
    ASSERT_EQ(compio_read(buf1.data(), buf1.size(), f1), buf1.size());
    // Null terminate for comparison if using string constructor? No, vector constructor handles size.
    std::string read_s1(buf1.begin(), buf1.end());
    EXPECT_EQ(read_s1, data1);
    compio_close_file(f1);
    
    // 4. Write new file (should use CRC32C)
    compio_file* f2 = compio_open_file("crc32c_file", archive);
    ASSERT_NE(f2, nullptr);
    std::string data2 = "This is CRC32C data";
    ASSERT_EQ(compio_write(data2.data(), data2.size(), f2), data2.size());
    compio_close_file(f2);
    
    compio_close_archive(archive);
    archive = nullptr;
    
    // 5. Open again and read both
    archive = compio_open_archive(filename.c_str(), "r", &config);
    ASSERT_NE(archive, nullptr);
    
    f1 = compio_open_file("fnv1a_file", archive);
    ASSERT_NE(f1, nullptr);
    ASSERT_EQ(compio_read(buf1.data(), buf1.size(), f1), buf1.size());
    read_s1 = std::string(buf1.begin(), buf1.end());
    EXPECT_EQ(read_s1, data1);
    compio_close_file(f1);
    
    f2 = compio_open_file("crc32c_file", archive);
    ASSERT_NE(f2, nullptr);
    std::vector<char> buf2(data2.size());
    ASSERT_EQ(compio_read(buf2.data(), buf2.size(), f2), buf2.size());
    std::string read_s2(buf2.begin(), buf2.end());
    EXPECT_EQ(read_s2, data2);
    compio_close_file(f2);
}

static uint32_t crc32c_bitwise(const uint8_t *data, size_t size) {
    uint32_t crc = 0xFFFFFFFF;
    for (size_t i = 0; i < size; ++i) {
        crc ^= data[i];
        for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0x82F63B78 & (0u - (crc & 1)));
    }
    return ~crc;
}

TEST(Crc32cTest, MatchesBitwiseAcrossLanesAndAlignment) {
    const uint8_t check[] = {'1', '2', '3', '4', '5', '6', '7', '8', '9'};
    EXPECT_EQ(compio::crc32c(check, sizeof(check)), 0xE3069283u);

    std::mt19937 rng(7);
    std::vector<uint8_t> buf(3 * 8192 * 2 + 64);
    for (auto &b : buf) b = static_cast<uint8_t>(rng());
    for (size_t size : std::initializer_list<size_t>{0, 1, 7, 8, 255, 256, 257, 319, 320, 383, 511, 512, 767, 768, 769, 4096, 4159, 16384 + 16, 24575, 24576, 24577, 3 * 8192 * 2 + 3}) {
        for (size_t offset = 0; offset < 8; ++offset) {
            if (offset + size > buf.size()) continue;
            EXPECT_EQ(compio::crc32c(buf.data() + offset, size), crc32c_bitwise(buf.data() + offset, size))
                << "size " << size << " offset " << offset;
        }
    }
    const uint32_t head = compio::crc32c(buf.data(), 1000);
    EXPECT_EQ(compio::crc32c_continue(head, buf.data() + 1000, 30000), crc32c_bitwise(buf.data(), 31000));
}

// Which variant runs depends on the CPU, and an archive goes from one CPU to another.
TEST(Crc32cTest, EveryVariantGivesTheSameSum) {
    std::mt19937 rng(11);
    std::vector<uint8_t> buf(3 * 8192 * 2 + 64);
    for (auto &b : buf) b = static_cast<uint8_t>(rng());
    const auto variants = compio::crc32c_variants();
    ASSERT_FALSE(variants.empty());
    for (const auto &variant : variants) {
        for (size_t size = 0; size < 1200; ++size) {
            const size_t offset = size % 9;
            ASSERT_EQ(variant.compute(0, buf.data() + offset, size), crc32c_bitwise(buf.data() + offset, size))
                << variant.name << " size " << size;
        }
        for (const size_t size : {size_t{8192}, size_t{24575}, size_t{24576}, size_t{24577}, size_t{49155}}) {
            EXPECT_EQ(variant.compute(0, buf.data() + 1, size), crc32c_bitwise(buf.data() + 1, size)) << variant.name << " size " << size;
        }
        const uint32_t head = variant.compute(0, buf.data(), 1003);
        EXPECT_EQ(variant.compute(head, buf.data() + 1003, 30000), crc32c_bitwise(buf.data(), 31003)) << variant.name;
    }
}
