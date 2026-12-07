#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <vector>

#include "compio/file.hpp"

#if defined(__linux__)
#include <fstream>
#include <string>

namespace {

// Read system calls this process has made so far, including the one that
// reads the counter.
long reads_so_far() {
    std::ifstream io("/proc/self/io");
    std::string name;
    long value = 0;
    while (io >> name >> value) {
        if (name == "syscr:") return value;
    }
    return -1;
}

// Read system calls made by run, without those of the counter itself.
template <typename F>
long reads_by(F &&run) {
    const long first = reads_so_far();
    const long before = reads_so_far();
    run();
    return reads_so_far() - before - (before - first);
}

struct stream_closer {
    void operator()(FILE *f) const { fclose(f); }
};

// Unbuffered, as the archive stream is: every fread reaches the kernel. Data
// follows the objects, as in an archive: a read that ends at end of file costs
// glibc a second call to see it.
std::unique_ptr<FILE, stream_closer> open_unbuffered() {
    FILE *f = tmpfile();
    setvbuf(f, nullptr, _IONBF, 0);
    const char tail = 0;
    fseek(f, 1 << 20, SEEK_SET);
    fwrite(&tail, 1, 1, f);
    return std::unique_ptr<FILE, stream_closer>(f);
}

compio::storage_block stored_block(uint64_t size) {
    compio::storage_block b(size);
    for (uint64_t i = 0; i < size; ++i) b.data[i] = static_cast<uint8_t>(i * 7);
    b.original_size = size;
    b.checksum_type = COMPIO_CHECKSUM_CRC32C;
    b.src_key = {3, 4096};
    return b;
}

TEST(ObjectReadTest, SmallBlockTakesOneRead) {
    auto f = open_unbuffered();
    ASSERT_TRUE(stored_block(1000).write_to(f.get(), 64));
    compio::storage_block back;
    bool read = false;
    EXPECT_EQ(reads_by([&] { read = back.read_from(f.get(), 64); }), 1);
    ASSERT_TRUE(read);
    EXPECT_EQ(back.size, 1000u);
    EXPECT_EQ(back.src_key.pos, 4096u);
    EXPECT_EQ(std::memcmp(back.data.get(), stored_block(1000).data.get(), 1000), 0);
}

TEST(ObjectReadTest, LargeBlockTakesTwoReads) {
    auto f = open_unbuffered();
    ASSERT_TRUE(stored_block(20000).write_to(f.get(), 64));
    ASSERT_TRUE(stored_block(100).write_to(f.get(), 64 + STORAGE_BLOCK_METASIZE + 20000));
    compio::storage_block back;
    bool read = false;
    EXPECT_EQ(reads_by([&] { read = back.read_from(f.get(), 64); }), 2);
    ASSERT_TRUE(read);
    EXPECT_EQ(back.size, 20000u);
    EXPECT_EQ(std::memcmp(back.data.get(), stored_block(20000).data.get(), 20000), 0);
}

TEST(ObjectReadTest, IndexNodeTakesOneRead) {
    const int degree = 16;
    for (bool leaf : {true, false}) {
        auto f = open_unbuffered();
        compio::index_node node(degree);
        node.is_leaf = leaf;
        node.num_keys = 3;
        for (uint64_t i = 0; i < 3; ++i) {
            node.keys.push_back({1, i * 4096});
            node.values.push_back({100 + i, 4096});
        }
        if (!leaf) {
            node.children = {10, 20, 30, 40};
            node.key_additions = {0, 5, -5, 0};
        }
        ASSERT_TRUE(node.write_to(f.get(), 128));
        compio::index_node back(degree);
        bool read = false;
        EXPECT_EQ(reads_by([&] { read = back.read_from(f.get(), 128); }), 1) << leaf;
        ASSERT_TRUE(read) << leaf;
        EXPECT_EQ(back.num_keys, 3u);
        EXPECT_EQ(back.keys[2].pos, 2u * 4096);
        EXPECT_EQ(back.values[1].addr, 101u);
        if (!leaf) {
            EXPECT_EQ(back.children[3], 40u);
            EXPECT_EQ(back.key_additions[2], -5);
        }
    }
}

} // namespace

#endif
