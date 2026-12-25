#include <gtest/gtest.h>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

#include "compio.h"
#include "compio/compio_file.hpp"
#include "compio/file.hpp"
#include "test_util.hpp"

class DataIntegrityStrictTest : public ::testing::Test {
protected:
    char fn[256];
    std::string wal_fn;

    void SetUp() override {
        generate_tmp_fn(fn, sizeof(fn));
        wal_fn = std::string(fn) + ".wal";
    }

    void TearDown() override {
        remove(fn);
        remove(wal_fn.c_str());
    }

    void CreateArchiveWithData(const std::string& filename, const std::string& content) {
        compio_config cfg;
        compio_build_default_config(&cfg);
        cfg.max_files = 10;
        cfg.block_size = 4096;
        
        // Use dummy compression to ensure data is plaintext on disk
        // This makes corruption deterministic (we can find the content string)
        compio_build_dummy_compressor(&cfg.compressor);

        compio_archive* ar = compio_open_archive(fn, "w+", &cfg);
        ASSERT_NE(ar, nullptr);

        compio_file* f = compio_open_file(filename.c_str(), ar);
        ASSERT_NE(f, nullptr);

        ASSERT_EQ(compio_write(content.data(), content.size(), f), content.size());

        compio_close_file(f);
        compio_close_archive(ar);
    }
};

TEST_F(DataIntegrityStrictTest, ReadFailsOnCorruptedBlock) {
    const std::string filename = "test.txt";
    const std::string content = "This is some test data that will be corrupted.";
    CreateArchiveWithData(filename, content);

    // Corrupt the data on disk
    FILE* f = fopen(fn, "r+b");
    ASSERT_NE(f, nullptr);

    std::vector<uint8_t> file_content;
    fseek(f, 0, SEEK_END);
    long fsize = ftell(f);
    rewind(f);
    file_content.resize(fsize);
    ASSERT_EQ(fread(file_content.data(), 1, fsize, f), static_cast<size_t>(fsize));

    // Find content
    size_t found_pos = std::string(file_content.begin(), file_content.end()).find(content);
    ASSERT_NE(found_pos, std::string::npos) << "Could not find content in archive file (compression might be interfering)";

    // Corrupt one byte of the content
    fseek(f, found_pos, SEEK_SET);
    uint8_t byte;
    ASSERT_EQ(fread(&byte, 1, 1, f), static_cast<size_t>(1));
    byte ^= 0xFF; // Flip bits
    fseek(f, found_pos, SEEK_SET);
    fwrite(&byte, 1, 1, f);
    fclose(f);

    // Now try to read it back
    compio_config cfg;
    compio_build_default_config(&cfg);
    cfg.max_files = 10; // Match creation config
    cfg.block_size = 0; // Auto-detect from file
    
    // Use dummy compressor for reading too
    compio_build_dummy_compressor(&cfg.compressor);
    
    compio_archive* ar = compio_open_archive(fn, "r", &cfg);
    ASSERT_NE(ar, nullptr);

    compio_file* cf = compio_open_file(filename.c_str(), ar);
    ASSERT_NE(cf, nullptr);

    char buffer[1024];
    // This should fail now!
    
    // Reset errno
    errno = 0;
    uint64_t bytes_read = compio_read(buffer, sizeof(buffer), cf);
    
    EXPECT_EQ(bytes_read, 0) << "Should not read corrupted data";
    EXPECT_EQ(errno, EIO) << "Errno should be set to EIO";

    compio_close_file(cf);
    compio_close_archive(ar);
}

// The unpacked size of a block is not covered by a checksum: a wrong one must not lead a read
// past the data or into a huge allocation.
TEST(DamagedBlockTest, ImpossibleOriginalSizeFailsTheRead) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    const std::string path = fn;
    for (const auto type : {COMPIO_COMPRESS_DUMMY, COMPIO_COMPRESS_LZ4}) {
        for (const bool noise : {false, true}) {
            compio_config config;
            compio_build_default_config(&config);
            config.enable_wal = false;
            compio_build_compressor_by_type(&config.compressor, type);
            std::vector<uint8_t> data(10000);
            uint32_t x = 1;
            for (auto &byte : data) byte = noise ? static_cast<uint8_t>((x = x * 1664525 + 1013904223) >> 24) : 'a';
            compio_archive *archive = compio_open_archive(fn, "w", &config);
            ASSERT_NE(archive, nullptr);
            compio_file *file = compio_open_file("a", archive);
            ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
            compio_flush(archive);
            const auto blocks = archive->index->get_range({0, 0}, {UINT64_MAX, UINT64_MAX});
            ASSERT_TRUE(blocks.has_value());
            const uint64_t addr = blocks->front().second.addr;
            compio_close_file(file);
            ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);

            for (const uint64_t size : {uint64_t{0}, uint64_t{1}, uint64_t{10001}, uint64_t{1} << 27, uint64_t{1} << 50, UINT64_MAX}) {
                std::fstream io(path, std::ios::binary | std::ios::in | std::ios::out);
                io.seekp(static_cast<std::streamoff>(addr + 1 + 4 + 8)); // signature, codec, stored size
                for (int i = 0; i < 8; ++i) io.put(static_cast<char>(size >> (8 * i)));
                io.close();
                archive = compio_open_archive(fn, "r", &config);
                ASSERT_NE(archive, nullptr);
                file = compio_open_file("a", archive);
                std::vector<uint8_t> back(data.size());
                EXPECT_EQ(compio_read(back.data(), back.size(), file), 0u) << type << " " << size;
                compio_close_file(file);
                compio_close_archive(archive);
            }
        }
    }
    remove(fn);
}
