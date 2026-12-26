#include <gtest/gtest.h>
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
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

// An index node that a change needs only halfway, such as a sibling to merge with, may turn out to be
// unreadable. The change must then fail as a whole: what is on the disk stays the last good state.
TEST(DamagedIndexTest, HalfDoneChangeIsNeverPublished) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    const std::string path = fn;
    compio_config config;
    compio_build_default_config(&config);
    config.enable_wal = false;
    config.b_tree_degree = 2;
    config.block_size = 256;
    config.block_size__minimum = 128;
    config.block_size__maximum = 512;
    config.fragmentation_threshold = 100;
    std::vector<uint8_t> before(12000);
    for (size_t i = 0; i < before.size(); ++i) before[i] = static_cast<uint8_t>(i * i >> 3);

    compio_archive *archive = compio_open_archive(fn, "w", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("a", archive);
    ASSERT_NE(file, nullptr);
    ASSERT_EQ(compio_write(before.data(), before.size(), file), before.size());
    compio_flush(archive);
    uint64_t node_size = 0;
    const auto nodes = archive->index->collect_node_addresses(node_size);
    ASSERT_TRUE(nodes.has_value());
    ASSERT_GT(nodes->size(), 10u);
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    std::ifstream in(path, std::ios::binary);
    const std::string intact{std::istreambuf_iterator<char>(in), {}};
    in.close();

    size_t reported = 0;
    for (const uint64_t node : *nodes) {
        for (const bool erase : {true, false}) {
            std::string damaged = intact;
            damaged[node + 8] = static_cast<char>(damaged[node + 8] ^ 0x55);
            std::ofstream(path, std::ios::binary) << damaged;

            archive = compio_open_archive(fn, "r+", &config);
            ASSERT_NE(archive, nullptr);
            file = compio_open_file("a", archive);
            ASSERT_NE(file, nullptr);
            std::vector<uint8_t> after = before;
            compio_seek(file, 3000, COMPIO_SEEK_SET);
            uint64_t done;
            if (erase) {
                done = compio_erase(4000, file);
                after.erase(after.begin() + 3000, after.begin() + 7000);
            } else {
                const std::vector<uint8_t> more(4000, 'x');
                done = compio_insert(more.data(), more.size(), file);
                after.insert(after.begin() + 3000, more.begin(), more.end());
            }
            compio_close_file(file);
            const bool closed = compio_close_archive(archive) == COMPIO_SUCCESS;
            reported += done != 4000 || !closed;

            archive = compio_open_archive(fn, "r", &config);
            ASSERT_NE(archive, nullptr) << node;
            file = compio_open_file("a", archive);
            ASSERT_NE(file, nullptr) << node;
            std::vector<uint8_t> back(compio_get_size(file));
            const bool complete = compio_read(back.data(), back.size(), file) == back.size();
            if (done == 4000 && closed) { EXPECT_EQ(back.size(), after.size()) << node; }
            if (complete) { EXPECT_TRUE(back == before || back == after) << node << " erase " << erase; }
            compio_close_file(file);
            compio_close_archive(archive);
        }
    }
    EXPECT_GT(reported, 0u);
    remove(fn);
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

TEST(DamagedBlockTest, EraseThatFailsHalfwayIsNeverPublished) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    const std::string path = fn;
    for (const bool wal : {false, true}) {
        compio_config config;
        compio_build_default_config(&config);
        config.enable_wal = wal;
        config.block_size = 1024;
        config.block_size__minimum = 512;
        config.block_size__maximum = 2048;
        std::vector<uint8_t> before(10240);
        for (size_t i = 0; i < before.size(); ++i) before[i] = static_cast<uint8_t>(i * i >> 3);
        compio_archive *archive = compio_open_archive(fn, "w", &config);
        ASSERT_NE(archive, nullptr);
        compio_file *file = compio_open_file("a", archive);
        ASSERT_EQ(compio_write(before.data(), before.size(), file), before.size());
        compio_flush(archive);
        const auto blocks = archive->index->get_range({0, 0}, {UINT64_MAX, UINT64_MAX});
        ASSERT_TRUE(blocks.has_value());
        ASSERT_GT(blocks->size(), 5u);
        compio_close_file(file);
        ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
        std::ifstream in(path, std::ios::binary);
        const std::string intact{std::istreambuf_iterator<char>(in), {}};
        in.close();

        size_t failed = 0;
        for (const auto &[key, val] : *blocks) {
            std::string damaged = intact;
            const size_t at = val.addr + STORAGE_BLOCK_METASIZE + 3;
            damaged[at] = static_cast<char>(damaged[at] ^ 0x55);
            std::ofstream(path, std::ios::binary) << damaged;
            archive = compio_open_archive(fn, "r+", &config);
            ASSERT_NE(archive, nullptr);
            file = compio_open_file("a", archive);
            compio_seek(file, 1500, COMPIO_SEEK_SET);
            const bool erased = compio_erase(4200, file) == 4200;
            compio_close_file(file);
            const bool closed = compio_close_archive(archive) == COMPIO_SUCCESS;
            failed += !erased;
            // What was erased before the damaged block was reached exists only in memory.
            const bool first = key.pos <= 1500 && 1500 < key.pos + val.size;
            if (!erased) { EXPECT_EQ(closed, first) << key.pos; }

            archive = compio_open_archive(fn, "r", &config);
            ASSERT_NE(archive, nullptr);
            file = compio_open_file("a", archive);
            EXPECT_EQ(compio_get_size(file), erased ? before.size() - 4200 : before.size()) << key.pos;
            std::vector<uint8_t> start(1000);
            if (key.pos >= 1024) {
                EXPECT_EQ(compio_read(start.data(), start.size(), file), start.size()) << key.pos;
                EXPECT_TRUE(std::equal(start.begin(), start.end(), before.begin())) << key.pos;
            }
            compio_close_file(file);
            compio_close_archive(archive);
        }
        EXPECT_GT(failed, 2u);
    }
    remove(fn);
    remove((path + ".wal").c_str());
}

// An index node writes only the part it uses, so the file may end inside the space of the last one.
TEST(DamagedAllocatorStateTest, NewDataStaysClearOfTheIndex) {
    using compio::index_node, compio::tree_key, compio::tree_val;
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    const std::string path = fn;
    compio_config config;
    compio_build_default_config(&config);
    config.enable_wal = false;
    config.b_tree_degree = 2;
    config.block_size = 256;
    config.block_size__minimum = 128;
    config.block_size__maximum = 512;
    config.fragmentation_threshold = 100;
    std::vector<uint8_t> data(4096);
    for (size_t i = 0; i < data.size(); ++i) data[i] = static_cast<uint8_t>(i * i >> 3);
    compio_archive *archive = compio_open_archive(fn, "w", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("a", archive);
    for (int i = 0; i < 3; ++i) {
        compio_seek(file, 0, COMPIO_SEEK_SET);
        ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
        compio_flush(archive);
    }
    // With the free space used up the copy of the first leaf goes to the end of the container.
    const auto container = [&] { return readonly(archive->header, compio::header)->file_size; };
    const uint64_t end = container();
    const uint64_t node_size = INDEX_NODE_SIZE(config.b_tree_degree);
    while (archive->allocator->allocate(node_size) < end) {}
    const auto blocks = archive->index->get_range({0, 0}, {UINT64_MAX, UINT64_MAX});
    ASSERT_TRUE(blocks.has_value());
    ASSERT_TRUE(archive->index->update(blocks->front().first, blocks->front().second));
    compio_flush(archive);
    uint64_t found_size = 0;
    const auto nodes = archive->index->collect_node_addresses(found_size);
    ASSERT_TRUE(nodes.has_value());
    ASSERT_EQ(nodes->back() + node_size, container());
    ASSERT_LT(std::filesystem::file_size(path), container());
    const uint64_t state = readonly(archive->header, compio::header)->allocator_state_offset;
    const std::string copy = path + ".copy";
    std::filesystem::copy_file(path, copy);
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    std::filesystem::rename(copy, path);

    std::fstream io(path, std::ios::binary | std::ios::in | std::ios::out);
    io.seekp(static_cast<std::streamoff>(state));
    io.write("\xff\xff\xff\xff\xff\xff\xff\xff", 8);
    io.close();
    archive = compio_open_archive(fn, "r+", &config);
    ASSERT_NE(archive, nullptr);
    file = compio_open_file("b", archive);
    ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
    compio_close_file(file);
    compio_flush(archive);
    EXPECT_EQ(compio_defragment(archive), COMPIO_SUCCESS);
    for (const char *name : {"a", "b"}) {
        file = compio_open_file(name, archive);
        std::vector<uint8_t> back(data.size());
        EXPECT_EQ(compio_read(back.data(), back.size(), file), back.size()) << name;
        EXPECT_TRUE(back == data) << name;
        compio_close_file(file);
    }
    EXPECT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    remove(fn);
}
