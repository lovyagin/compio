#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <vector>

#include "compio.h"
#include "compio/btree.hpp"
#include "compio/compio_file.hpp"
#include "compio/lru_2q_cache.hpp"
#include "compio/sharded_lru_2q_cache.hpp"
#include "test_util.hpp"

namespace {

struct by_first {
    size_t operator()(const std::pair<int, int> &key) const { return static_cast<size_t>(key.first); }
};
using test_cache = cache::sharded_lru_2q_cache<std::pair<int, int>, int, std::less<>, by_first>;

void put_and_touch(test_cache &c, int shard, int item) {
    c.put({shard, item}, item);
    ASSERT_TRUE(c.get({shard, item}).has_value());
}

using plain_cache = cache::lru_2q_cache<int, int>;

// What a reader does: look the entry up, load it on a miss.
bool access(plain_cache &c, int key) {
    if (c.get(key).has_value()) return true;
    c.put(key, key);
    return false;
}

std::atomic<uint64_t> compress_calls{0};
std::atomic<uint64_t> decompress_calls{0};
compio_compressor inner;

int counting_compress(const compio_compressor *, void *dst, uint64_t *dst_size, const void *src,
                      uint64_t src_size) {
    ++compress_calls;
    return inner.compress(&inner, dst, dst_size, src, src_size);
}
int counting_decompress(const compio_compressor *, void *dst, uint64_t *dst_size, const void *src,
                        uint64_t src_size) {
    ++decompress_calls;
    return inner.decompress(&inner, dst, dst_size, src, src_size);
}
uint64_t counting_bufsize(const compio_compressor *, uint64_t src_size) {
    return inner.get_bufsize(&inner, src_size);
}

compio_config counting_config() {
    compio_config cfg;
    compio_build_default_config(&cfg);
    compio_build_lz4_compressor(&inner);
    cfg.compressor.compress = counting_compress;
    cfg.compressor.decompress = counting_decompress;
    cfg.compressor.get_bufsize = counting_bufsize;
    cfg.compressor.compression_type = COMPIO_COMPRESS_CUSTOM;
    cfg.max_files = 16;
    cfg.block_size = 4096;
    cfg.block_size__minimum = 1024;
    cfg.block_size__maximum = 8192;
    cfg.cache_size__blocks = 1024;
    cfg.fragmentation_threshold = 100;
    return cfg;
}

} // namespace

TEST(TwoQueueCacheTest, KeepsEverythingWhileThereIsRoom) {
    plain_cache c(100);
    for (int i = 0; i < 100; i++) c.put(i, i);

    EXPECT_EQ(c.size(), 100u);
    for (int i = 0; i < 100; i++) EXPECT_TRUE(c.exists(i)) << i;
}

TEST(TwoQueueCacheTest, EntriesSeenOnceLeaveInArrivalOrder) {
    plain_cache c(8);
    for (int i = 0; i < 8; i++) c.put(i, i);
    // Hits do not reorder the queue of entries seen once.
    EXPECT_TRUE(c.get(0).has_value());
    EXPECT_TRUE(c.get(0).has_value());

    c.put(8, 8);
    EXPECT_FALSE(c.exists(0));
    c.put(9, 9);
    EXPECT_FALSE(c.exists(1));
    EXPECT_TRUE(c.exists(2));
    EXPECT_EQ(c.size(), 8u);
}

TEST(TwoQueueCacheTest, ReturningEntryOutlivesAStreamOfNewOnes) {
    plain_cache c(8);
    for (int i = 0; i < 9; i++) c.put(i, i); // 0 is dropped, its key is remembered
    ASSERT_FALSE(c.exists(0));

    c.put(0, 0); // comes back: belongs to the main queue now
    for (int i = 100; i < 200; i++) {
        c.put(i, i);
        ASSERT_TRUE(c.exists(0)) << "evicted while inserting " << i;
    }
    EXPECT_EQ(c.size(), 8u);
}

TEST(TwoQueueCacheTest, ForgottenKeyStartsOver) {
    plain_cache c(8);
    for (int i = 0; i < 9; i++) c.put(i, i);
    ASSERT_FALSE(c.exists(0));

    // Far more new keys than the cache remembers: 0 is forgotten.
    for (int i = 100; i < 200; i++) c.put(i, i);
    c.put(0, 0);
    for (int i = 200; i < 208; i++) c.put(i, i);
    EXPECT_FALSE(c.exists(0));
}

TEST(TwoQueueCacheTest, MainQueueIsLeastRecentlyUsed) {
    plain_cache c(16);
    for (int i = 0; i < 16; i++) c.put(i, i);
    for (int i = 100; i < 116; i++) c.put(i, i); // 0..15 dropped, the last eight remembered
    for (int i = 8; i < 16; i++) c.put(i, i);    // they return: main queue, 8 is the oldest
    for (int i = 8; i < 16; i++) ASSERT_TRUE(c.exists(i)) << i;

    EXPECT_TRUE(c.get(8).has_value()); // now 9 is the oldest

    // More returning entries shrink the seen-once queue to its quarter; from
    // then on the main queue gives up its least recently used entry.
    for (int i = 100; i < 104; i++) c.put(i, i);
    for (int i = 8; i < 16; i++) ASSERT_TRUE(c.exists(i)) << i;

    c.put(104, 104);
    EXPECT_FALSE(c.exists(9));
    c.put(105, 105);
    EXPECT_FALSE(c.exists(10));
    EXPECT_TRUE(c.exists(8));
    EXPECT_TRUE(c.exists(11));
    EXPECT_EQ(c.size(), 16u);
}

TEST(TwoQueueCacheTest, RepeatedPassOverSetThatFitsIsAllHits) {
    plain_cache c(1024);
    for (int i = 0; i < 1024; i++) EXPECT_FALSE(access(c, i));
    for (int pass = 0; pass < 3; pass++) {
        for (int i = 0; i < 1024; i++) ASSERT_TRUE(access(c, i)) << "pass " << pass << " key " << i;
    }
}

TEST(TwoQueueCacheTest, HotSetSurvivesOneOffScan) {
    plain_cache c(64);
    // A hot set that settles in the main queue...
    for (int round = 0; round < 6; round++) {
        for (int i = 0; i < 32; i++) access(c, i);
        for (int i = 1000 + round * 100; i < 1000 + round * 100 + 40; i++) access(c, i);
    }
    for (int i = 0; i < 32; i++) ASSERT_TRUE(c.exists(i)) << i;

    // ...is still there after a scan ten times the size of the cache.
    for (int i = 5000; i < 5640; i++) access(c, i);
    for (int i = 0; i < 32; i++) EXPECT_TRUE(c.exists(i)) << i;
}

TEST(TwoQueueCacheTest, ShiftedRangeForgetsRememberedKeys) {
    plain_cache c(8);
    for (int i = 0; i < 9; i++) c.put(i, i);
    ASSERT_FALSE(c.exists(0));

    // Keys 0..8 now name other entries; what was known about key 0 is void.
    c.add_to_range(1000, 0, 8);
    EXPECT_TRUE(c.exists(1001));

    c.put(0, 0);
    for (int i = 100; i < 108; i++) c.put(i, i);
    EXPECT_FALSE(c.exists(0)) << "key 0 was treated as a returning entry";
}

TEST(TwoQueueCacheTest, ShiftKeepsQueueOrder) {
    plain_cache c(16);
    for (int i = 0; i < 16; i++) c.put(i, i);
    for (int i = 100; i < 116; i++) c.put(i, i);
    for (int i = 8; i < 16; i++) c.put(i, i);
    EXPECT_TRUE(c.get(8).has_value());
    for (int i = 100; i < 104; i++) c.put(i, i);

    // The state of MainQueueIsLeastRecentlyUsed with its main queue moved down
    // by 8; the remembered keys 104..111 lie outside the range and stay.
    c.add_to_range(-8, 8, 103);
    for (int i = 0; i < 8; i++) ASSERT_TRUE(c.exists(i)) << i;

    c.put(104, 104);
    EXPECT_FALSE(c.exists(1));
    c.put(105, 105);
    EXPECT_FALSE(c.exists(2));
    EXPECT_TRUE(c.exists(0));
    EXPECT_TRUE(c.exists(3));
    EXPECT_EQ(c.size(), 16u);
}

TEST(TwoQueueCacheTest, RemovalHookGetsShiftedKey) {
    std::vector<int> left;
    plain_cache c(8, {}, [&](const int &key, int &, plain_cache::handle h) {
        if (!h) left.push_back(key);
    });
    for (int i = 0; i < 10; i++) c.put(i, i);
    c.add_to_range(100, 5, 9);
    for (int i = 200; i < 210; i++) c.put(i, i);

    for (int key : {105, 106, 107, 108, 109}) {
        EXPECT_NE(std::find(left.begin(), left.end(), key), left.end()) << key;
    }
    for (int key : {5, 6, 7, 8, 9}) {
        EXPECT_EQ(std::find(left.begin(), left.end(), key), left.end()) << key;
    }

    left.clear();
    c.clear();
    std::sort(left.begin(), left.end());
    EXPECT_EQ(left, (std::vector<int>{202, 203, 204, 205, 206, 207, 208, 209}));
}

TEST(TwoQueueCacheTest, KeyOfFollowsShift) {
    std::vector<plain_cache::handle> placed;
    plain_cache c(16, {}, [&](const int &, int &, plain_cache::handle h) {
        if (h) placed.push_back(h);
    });
    for (int i = 0; i < 10; i++) c.put(i, i);
    ASSERT_EQ(placed.size(), 10u);
    const auto h = placed[5];
    EXPECT_EQ(c.live_key(h, 0), 5);

    c.add_to_range(100, 5, 9);
    EXPECT_EQ(c.live_key(h, 0), 105);
    EXPECT_EQ(c.live_key(nullptr, 42), 42);
    EXPECT_EQ(c.get(105), std::optional<int>(5));
    EXPECT_FALSE(c.exists(5));
}

// A key as the block cache has it: the file picks the shard, a shift moves the
// position.
struct file_pos {
    int file;
    int64_t pos;
    bool operator<(const file_pos &o) const { return file != o.file ? file < o.file : pos < o.pos; }
    file_pos operator+(int64_t addition) const { return {file, pos + addition}; }
};
struct by_file {
    size_t operator()(const file_pos &key) const { return static_cast<size_t>(key.file); }
};

TEST(SharedCacheBudgetTest, ShiftMovesOnlyItsShard) {
    cache::sharded_lru_2q_cache<file_pos, int, std::less<>, by_file> c(128);
    for (int item = 0; item < 8; item++) {
        c.put({1, item}, item);
        c.put({2, item}, item);
    }
    c.add_to_range(100, {1, 4}, {1, 7});
    for (int item = 0; item < 4; item++) EXPECT_TRUE(c.exists({1, item})) << item;
    for (int item = 4; item < 8; item++) {
        EXPECT_FALSE(c.exists({1, item})) << item;
        EXPECT_EQ(c.get({1, item + 100}), std::optional<int>(item));
    }
    for (int item = 0; item < 8; item++) EXPECT_TRUE(c.exists({2, item})) << item;
}

// Files whose hashes collide share a shard, so a shift there has another
// file's keys above it.
TEST(SharedCacheBudgetTest, ShiftLeavesFileInSameShardAlone) {
    cache::sharded_lru_2q_cache<file_pos, int, std::less<>, by_file> c(128);
    const int neighbour = 1 + 64;
    for (int item = 0; item < 8; item++) {
        c.put({1, item}, item);
        c.put({neighbour, item}, 100 + item);
    }
    c.add_to_range(100, {1, 4}, {1, 7});
    c.add_to_range(-2, {1, 104}, {1, 107});
    for (int item = 0; item < 4; item++) EXPECT_EQ(c.get({1, item}), std::optional<int>(item)) << item;
    for (int item = 4; item < 8; item++) EXPECT_EQ(c.get({1, item + 98}), std::optional<int>(item)) << item;
    for (int item = 0; item < 8; item++) EXPECT_EQ(c.get({neighbour, item}), std::optional<int>(100 + item)) << item;
    EXPECT_EQ(c.size(), 16u);
}

TEST(SharedCacheBudgetTest, ShiftAcrossFilesReachesEveryShard) {
    cache::sharded_lru_2q_cache<file_pos, int, std::less<>, by_file> c(128);
    for (int item = 0; item < 8; item++) {
        c.put({1, item}, item);
        c.put({2, item}, 100 + item);
    }
    c.add_to_range(100, {1, 4}, {2, 7});
    for (int item = 0; item < 4; item++) EXPECT_EQ(c.get({1, item}), std::optional<int>(item)) << item;
    for (int item = 4; item < 8; item++) EXPECT_EQ(c.get({1, item + 100}), std::optional<int>(item)) << item;
    for (int item = 0; item < 8; item++) EXPECT_EQ(c.get({2, item + 100}), std::optional<int>(100 + item)) << item;
}

TEST(SharedCacheBudgetTest, SingleShardCanUseWholeCache) {
    test_cache c(128);
    for (int i = 0; i < 128; i++) put_and_touch(c, 7, i);

    EXPECT_EQ(c.size(), 128u);
    for (int i = 0; i < 128; i++) EXPECT_TRUE(c.exists({7, i})) << i;
}

TEST(SharedCacheBudgetTest, TotalSizeNeverExceedsBudget) {
    test_cache c(128);
    for (int shard = 0; shard < 8; shard++) {
        for (int i = 0; i < 100; i++) {
            put_and_touch(c, shard, i);
            ASSERT_LE(c.size(), 128u);
        }
    }
    EXPECT_EQ(c.size(), 128u);
}

TEST(SharedCacheBudgetTest, LeastRecentlyUsedShardIsEvictedFirst) {
    test_cache c(128);
    for (int i = 0; i < 64; i++) put_and_touch(c, 1, i); // goes idle
    for (int i = 0; i < 64; i++) put_and_touch(c, 2, i);

    // Shard 2 keeps working and needs room: it is taken from the idle shard.
    for (int i = 64; i < 128; i++) put_and_touch(c, 2, i);

    for (int i = 0; i < 128; i++) EXPECT_TRUE(c.exists({2, i})) << i;
    for (int i = 0; i < 64; i++) EXPECT_FALSE(c.exists({1, i})) << i;
}

TEST(BlockCacheTest, EraseDoesNotRedirectReadsAfterOperationEnds) {
    for (const bool nested : {false, true}) {
        SCOPED_TRACE(nested);
        char fn[256];
        generate_tmp_fn(fn, sizeof(fn));
        auto cfg = counting_config();
        cfg.auto_batch_size = 0;
        compio_archive *ar = compio_open_archive(fn, "w+", &cfg);
        ASSERT_NE(ar, nullptr);
        auto *file = compio_open_file("data", ar);
        ASSERT_NE(file, nullptr);
        const std::string data = "checkpoint data";
        const compio::tree_key key{file->hash, 0};
        ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
        compio_flush(ar);
        const auto old = ar->index->get(key);
        ASSERT_TRUE(old);
        if (nested) ar->block_reader->enable_temporary_index();
        ASSERT_EQ(compio_seek(file, 1, COMPIO_SEEK_SET), COMPIO_SUCCESS);
        ASSERT_EQ(compio_erase(1, file), 1u);
        ASSERT_EQ(compio_close_file(file), COMPIO_SUCCESS);
        ASSERT_TRUE(ar->block_reader->clear_cache());
        const auto current = ar->index->get(key);
        ASSERT_TRUE(current);
        ASSERT_NE(current->addr, old->addr);
        if (nested) {
            auto redirected = ar->block_reader->read_block(old->addr, key);
            ASSERT_NE(redirected, nullptr);
            EXPECT_EQ(redirected->addr(), current->addr);
            redirected.reset();
            ar->block_reader->disable_temporary_index();
            ASSERT_TRUE(ar->block_reader->clear_cache());
        }
        auto snapshot = ar->block_reader->read_block(old->addr, key);
        ASSERT_NE(snapshot, nullptr);
        EXPECT_EQ(snapshot->size(), data.size());
        const auto *bytes = static_cast<const compio::block &>(*snapshot).data();
        EXPECT_EQ(std::string(reinterpret_cast<const char *>(bytes), snapshot->size()), data);
        snapshot.reset();
        EXPECT_EQ(compio_close_archive(ar), COMPIO_SUCCESS);
        remove(fn);
        remove((std::string(fn) + ".wal").c_str());
    }
}

TEST(BlockCacheTest, GrowReusesSpareCapacity) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    const auto cfg = counting_config();
    compio_archive *ar = compio_open_archive(fn, "w+", &cfg);
    ASSERT_NE(ar, nullptr);
    auto *file = compio_open_file("data", ar);
    ASSERT_NE(file, nullptr);
    const std::string data(256, 'a');
    ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
    compio_flush(ar);
    const compio::tree_key key{file->hash, 0};
    const auto val = ar->index->get(key);
    ASSERT_TRUE(val);
    {
        auto b = ar->block_reader->read_block(val->addr, key);
        ASSERT_NE(b, nullptr);
        b->grow(512);
        const uint8_t *buffer = static_cast<const compio::block &>(*b).data();
        b->shrink(384);
        b->grow(512);
        EXPECT_EQ(static_cast<const compio::block &>(*b).data(), buffer);
        EXPECT_EQ(std::string(reinterpret_cast<const char *>(buffer), data.size()), data);
        b->shrink(data.size());
    }
    EXPECT_EQ(compio_close_file(file), COMPIO_SUCCESS);
    EXPECT_EQ(compio_close_archive(ar), COMPIO_SUCCESS);
    remove(fn);
    remove((std::string(fn) + ".wal").c_str());
}

// One logical file used to get 1/64 of cache_size__blocks, because the cache is
// sharded by file and every shard had a fixed share.
TEST(BlockCacheTest, SingleFileUsesWholeBlockCache) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));

    const compio_config cfg = counting_config();

    constexpr size_t TOTAL = 600 * 4096;
    std::vector<uint8_t> data(TOTAL);
    for (size_t i = 0; i < TOTAL; i++) data[i] = static_cast<uint8_t>((i / 7) ^ (i >> 9));

    compio_archive *ar = compio_open_archive(fn, "w", &cfg);
    ASSERT_NE(ar, nullptr);
    compio_file *f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(compio_write(data.data(), TOTAL, f), TOTAL);
    compio_close_file(f);
    compio_close_archive(ar);

    // Reopened: the reads below start cold.
    ar = compio_open_archive(fn, "r", &cfg);
    ASSERT_NE(ar, nullptr);
    f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);

    auto read_all = [&]() {
        std::vector<uint8_t> chunk(1024);
        compio_seek(f, 0, COMPIO_SEEK_SET);
        for (size_t off = 0; off < TOTAL; off += chunk.size()) {
            ASSERT_EQ(compio_read(chunk.data(), chunk.size(), f), chunk.size());
            ASSERT_EQ(memcmp(chunk.data(), data.data() + off, chunk.size()), 0);
        }
    };

    decompress_calls = 0;
    read_all();
    const uint64_t cold = decompress_calls;
    EXPECT_GE(cold, 600u);
    EXPECT_LE(cold, 1024u) << "more blocks than the cache holds: the test needs retuning";

    decompress_calls = 0;
    read_all();
    EXPECT_EQ(decompress_calls, 0u) << "every block of the file must still be cached";

    compio_close_file(f);
    compio_close_archive(ar);
    remove(fn);
    remove((std::string(fn) + ".wal").c_str());
}

// The file fits in the cache and every block is touched once per pass. Blocks
// seen once used to be limited to a quarter of the cache, so the second pass
// found none of the blocks from the first three quarters of the file.
TEST(BlockCacheTest, RepeatedSequentialReadIsServedFromCache) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    const compio_config cfg = counting_config();

    constexpr size_t BLOCKS = 800;
    constexpr size_t TOTAL = BLOCKS * 4096;
    std::vector<uint8_t> data(TOTAL);
    for (size_t i = 0; i < TOTAL; i++) data[i] = static_cast<uint8_t>((i / 3) ^ (i >> 10));

    compio_archive *ar = compio_open_archive(fn, "w", &cfg);
    ASSERT_NE(ar, nullptr);
    compio_file *f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(compio_write(data.data(), TOTAL, f), TOTAL);
    compio_close_file(f);
    compio_close_archive(ar);

    ar = compio_open_archive(fn, "r", &cfg);
    ASSERT_NE(ar, nullptr);
    f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);

    auto read_all = [&]() {
        std::vector<uint8_t> chunk(4096);
        compio_seek(f, 0, COMPIO_SEEK_SET);
        for (size_t off = 0; off < TOTAL; off += chunk.size()) {
            ASSERT_EQ(compio_read(chunk.data(), chunk.size(), f), chunk.size());
            ASSERT_EQ(memcmp(chunk.data(), data.data() + off, chunk.size()), 0);
        }
    };

    decompress_calls = 0;
    read_all();
    EXPECT_EQ(decompress_calls, BLOCKS);

    decompress_calls = 0;
    read_all();
    EXPECT_EQ(decompress_calls, 0u);

    compio_close_file(f);
    compio_close_archive(ar);
    remove(fn);
    remove((std::string(fn) + ".wal").c_str());
}

// A flush writes the modified blocks out and keeps them (and everything else)
// cached, so the reads that follow do not go back to the file.
TEST(BlockCacheTest, FlushKeepsCacheWarm) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    const compio_config cfg = counting_config();

    constexpr size_t TOTAL = 300 * 4096;
    std::vector<uint8_t> data(TOTAL);
    for (size_t i = 0; i < TOTAL; i++) data[i] = static_cast<uint8_t>((i / 11) ^ (i >> 7));

    compio_archive *ar = compio_open_archive(fn, "w", &cfg);
    ASSERT_NE(ar, nullptr);
    compio_file *f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);
    compress_calls = 0;
    ASSERT_EQ(compio_write(data.data(), TOTAL, f), TOTAL);
    compio_flush(ar);
    EXPECT_GE(compress_calls, 300u);

    decompress_calls = 0;
    std::vector<uint8_t> back(TOTAL);
    compio_seek(f, 0, COMPIO_SEEK_SET);
    ASSERT_EQ(compio_read(back.data(), TOTAL, f), TOTAL);
    EXPECT_EQ(back, data);
    EXPECT_EQ(decompress_calls, 0u);

    // Nothing changed since: a second flush has nothing to write.
    compress_calls = 0;
    compio_flush(ar);
    EXPECT_EQ(compress_calls, 0u);

    compio_close_file(f);
    compio_close_archive(ar);
    remove(fn);
    remove((std::string(fn) + ".wal").c_str());
}

// Blocks that were written out by a flush keep being modified, flushed again
// and read; compressible and incompressible ones take different paths there.
TEST(BlockCacheTest, FlushedBlocksStayUsable) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    const compio_config cfg = counting_config();

    constexpr size_t TOTAL = 200 * 4096;
    std::vector<uint8_t> data(TOTAL);
    uint32_t state = 12345;
    auto noise = [&state]() {
        state = state * 1664525u + 1013904223u;
        return static_cast<uint8_t>(state >> 24);
    };
    for (size_t i = 0; i < TOTAL; i++) {
        // Alternate 16 KiB of text-like data with 16 KiB of noise.
        data[i] = (i / 16384) % 2 == 0 ? static_cast<uint8_t>('a' + (i / 13) % 7) : noise();
    }

    compio_archive *ar = compio_open_archive(fn, "w", &cfg);
    ASSERT_NE(ar, nullptr);
    compio_file *f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(compio_write(data.data(), TOTAL, f), TOTAL);

    std::vector<uint8_t> back(TOTAL);
    for (int round = 0; round < 5; round++) {
        compio_flush(ar);

        compio_seek(f, 0, COMPIO_SEEK_SET);
        ASSERT_EQ(compio_read(back.data(), TOTAL, f), TOTAL);
        ASSERT_EQ(back, data) << "round " << round;

        // Patch a spread of places, noise over text and text over noise.
        for (size_t pos = 1000 + round * 700; pos + 3000 < TOTAL; pos += 37000) {
            std::vector<uint8_t> patch(3000);
            for (auto &byte : patch) byte = (pos / 37000) % 2 == 0 ? noise() : static_cast<uint8_t>('k');
            std::copy(patch.begin(), patch.end(), data.begin() + static_cast<long>(pos));
            compio_seek(f, static_cast<int64_t>(pos), COMPIO_SEEK_SET);
            ASSERT_EQ(compio_write(patch.data(), patch.size(), f), patch.size());
        }

        compio_seek(f, 0, COMPIO_SEEK_SET);
        ASSERT_EQ(compio_read(back.data(), TOTAL, f), TOTAL);
        ASSERT_EQ(back, data) << "round " << round;
    }
    compio_close_file(f);
    compio_close_archive(ar);

    ar = compio_open_archive(fn, "r", &cfg);
    ASSERT_NE(ar, nullptr);
    f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(compio_get_size(f), TOTAL);
    ASSERT_EQ(compio_read(back.data(), TOTAL, f), TOTAL);
    EXPECT_EQ(back, data);
    compio_close_file(f);
    compio_close_archive(ar);

    remove(fn);
    remove((std::string(fn) + ".wal").c_str());
}

// An insert shifts the positions of all following blocks. The cached ones used
// to be marked modified by that and were compressed and rewritten again,
// although their data had not changed.
TEST(BlockCacheTest, InsertDoesNotRewriteShiftedBlocks) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    const compio_config cfg = counting_config();

    constexpr size_t BLOCKS = 100;
    constexpr size_t TOTAL = BLOCKS * 4096;
    std::vector<uint8_t> data(TOTAL);
    for (size_t i = 0; i < TOTAL; i++) data[i] = static_cast<uint8_t>((i / 5) ^ (i >> 8));

    compio_archive *ar = compio_open_archive(fn, "w", &cfg);
    ASSERT_NE(ar, nullptr);
    compio_file *f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(compio_write(data.data(), TOTAL, f), TOTAL);
    compio_flush(ar);

    // Bring every block into the cache.
    std::vector<uint8_t> back(TOTAL);
    compio_seek(f, 0, COMPIO_SEEK_SET);
    ASSERT_EQ(compio_read(back.data(), TOTAL, f), TOTAL);

    compress_calls = 0;
    const uint8_t byte = 0xEE;
    compio_seek(f, 0, COMPIO_SEEK_SET);
    ASSERT_EQ(compio_insert(&byte, 1, f), 1u);
    compio_flush(ar);
    EXPECT_LE(compress_calls, 2u) << "only the block that received the byte has new data";

    data.insert(data.begin(), byte);
    back.resize(data.size());
    compio_seek(f, 0, COMPIO_SEEK_SET);
    ASSERT_EQ(compio_read(back.data(), back.size(), f), back.size());
    EXPECT_EQ(back, data);
    compio_close_file(f);
    compio_close_archive(ar);

    // The shifted blocks must also be readable from a cold start.
    ar = compio_open_archive(fn, "r", &cfg);
    ASSERT_NE(ar, nullptr);
    f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(compio_read(back.data(), back.size(), f), back.size());
    EXPECT_EQ(back, data);
    compio_close_file(f);
    compio_close_archive(ar);

    remove(fn);
    remove((std::string(fn) + ".wal").c_str());
}

// Blocks written out by one flush used to land in arbitrary (in practice
// reverse) order, so a freshly written file read backwards on disk.
TEST(BlockCacheTest, FlushPlacesNewBlocksInLogicalOrder) {
    char fn[256];
    generate_tmp_fn(fn, sizeof(fn));
    const compio_config cfg = counting_config();

    constexpr size_t TOTAL = 64 * 4096;
    std::vector<uint8_t> data(TOTAL);
    for (size_t i = 0; i < TOTAL; i++) data[i] = static_cast<uint8_t>((i / 3) ^ (i >> 10));

    compio_archive *ar = compio_open_archive(fn, "w", &cfg);
    ASSERT_NE(ar, nullptr);
    compio_file *f = compio_open_file("data", ar);
    ASSERT_NE(f, nullptr);
    ASSERT_EQ(compio_write(data.data(), TOTAL, f), TOTAL);
    compio_flush(ar);

    auto range = ar->index->get_range({f->hash, 0}, {f->hash, UINT64_MAX});
    ASSERT_TRUE(range.has_value());
    ASSERT_GE(range->size(), 32u);
    for (size_t i = 1; i < range->size(); i++) {
        EXPECT_LT((*range)[i - 1].second.addr, (*range)[i].second.addr)
            << "block at position " << (*range)[i].first.pos << " is placed before its predecessor";
    }

    compio_close_file(f);
    compio_close_archive(ar);
    remove(fn);
    remove((std::string(fn) + ".wal").c_str());
}

TEST(TwoQueueCacheTest, GuardRetainsRejectedEntriesAndEvictsOtherCandidates) {
    plain_cache c(2, [](const int &value) { return value != 0; });
    c.put(0, 0);
    c.put(1, 1);
    c.put(2, 2);
    EXPECT_TRUE(c.exists(0));
    EXPECT_FALSE(c.exists(1));
    EXPECT_TRUE(c.exists(2));
    EXPECT_EQ(c.size(), 2u);
}

TEST(TwoQueueCacheTest, RejectedEntriesCanExceedBudgetUntilEvictionSucceeds) {
    bool allow_eviction = false;
    plain_cache c(2, [&](const int &) { return allow_eviction; });
    for (int i = 0; i < 4; ++i) c.put(i, i);
    EXPECT_EQ(c.size(), 4u);
    EXPECT_FALSE(c.evict_one());
    allow_eviction = true;
    c.put(4, 4);
    EXPECT_EQ(c.size(), 2u);
    EXPECT_TRUE(c.exists(3));
    EXPECT_TRUE(c.exists(4));
}

TEST(SharedCacheBudgetTest, RejectedShardDoesNotPreventEvictionFromOtherShards) {
    test_cache c(2, by_first{}, [](const int &value) { return value != 0; });
    c.put({0, 0}, 0);
    c.put({1, 1}, 1);
    c.put({1, 2}, 2);
    EXPECT_EQ(c.size(), 2u);
    EXPECT_TRUE(c.exists({0, 0}));
    EXPECT_FALSE(c.exists({1, 1}));
    EXPECT_TRUE(c.exists({1, 2}));
}

namespace {

constexpr size_t kBlock = 4096;

struct two_block_archive {
    char name[256];
    compio_archive *archive = nullptr;
    compio_file *file = nullptr;

    explicit two_block_archive(int cache_blocks) {
        compio_config cfg;
        compio_build_default_config(&cfg);
        cfg.cache_size__blocks = cache_blocks;
        // A write through the journal ends with the blocks written out.
        cfg.enable_wal = false;
        cfg.block_size = kBlock;
        cfg.block_size__minimum = 512;
        cfg.block_size__maximum = 4 * kBlock;
        generate_tmp_fn(name, sizeof(name));
        archive = compio_open_archive(name, "w+", &cfg);
        file = compio_open_file("data", archive);
        const std::string content = std::string(kBlock, 'a') + std::string(kBlock, 'x');
        compio_write(content.data(), content.size(), file);
        compio_flush(archive);
    }
    ~two_block_archive() {
        compio_close_file(file);
        compio_close_archive(archive);
        remove(name);
        remove((std::string(name) + ".wal").c_str());
    }
};

std::string read_at(compio_file *file, uint64_t pos, size_t size) {
    std::string out(size, '\0');
    compio_seek(file, pos, COMPIO_SEEK_SET);
    out.resize(compio_read(out.data(), size, file));
    return out;
}

} // namespace

// A read can evict a modified block, which moves it; the next read must not
// follow the address the previous one saw.
TEST(BlockCacheCoherency, ReadAfterAReadThatMovedABlock) {
    for (int cache_blocks : {0, 1}) {
        two_block_archive a(cache_blocks);
        const std::string patch(kBlock, 'b');
        compio_seek(a.file, 0, COMPIO_SEEK_SET);
        ASSERT_EQ(compio_write(patch.data(), patch.size(), a.file), patch.size());

        EXPECT_EQ(read_at(a.file, kBlock, 16), std::string(16, 'x')) << "cache_blocks=" << cache_blocks;
        EXPECT_EQ(read_at(a.file, 0, 16), std::string(16, 'b')) << "cache_blocks=" << cache_blocks;
    }
}

TEST(BlockCacheCoherency, ReadAfterAnInsertThroughAnotherHandle) {
    two_block_archive a(8);
    compio_file *other = compio_open_file("data", a.archive);
    ASSERT_NE(other, nullptr);
    ASSERT_EQ(read_at(other, 0, 16), std::string(16, 'a'));

    const std::string head(kBlock, 'c');
    compio_seek(a.file, 0, COMPIO_SEEK_SET);
    ASSERT_EQ(compio_insert(head.data(), head.size(), a.file), head.size());

    EXPECT_EQ(read_at(other, kBlock, 16), std::string(16, 'a'));
    compio_close_file(other);
}

TEST(BlockCacheCoherency, HandlesOfOneFileShareItsSize) {
    two_block_archive a(8);
    compio_file *other = compio_open_file("data", a.archive);
    ASSERT_NE(other, nullptr);

    const std::string tail(kBlock, 't');
    compio_seek(a.file, 0, COMPIO_SEEK_END);
    ASSERT_EQ(compio_write(tail.data(), tail.size(), a.file), tail.size());
    EXPECT_EQ(compio_get_size(other), 3 * kBlock);

    ASSERT_EQ(compio_write("o", 1, other), 1u);
    EXPECT_EQ(compio_get_size(a.file), 3 * kBlock);
    EXPECT_EQ(read_at(a.file, 2 * kBlock, 16), std::string(16, 't'));

    compio_seek(a.file, 0, COMPIO_SEEK_SET);
    ASSERT_EQ(compio_erase(kBlock, a.file), kBlock);
    EXPECT_EQ(compio_get_size(other), 2 * kBlock);
    compio_close_file(other);
}

// A sequential read reads the blocks ahead of it in one go; a modified block
// that this evicts is written elsewhere, and the bytes it left in the window
// must not come back as its content.
TEST(BlockCacheCoherency, ReadAheadSkipsBlocksMovedWhileItRuns) {
    constexpr size_t kBlocks = 96;
    char name[256];
    generate_tmp_fn(name, sizeof(name));
    compio_config cfg;
    compio_build_default_config(&cfg);
    cfg.block_size = kBlock;
    cfg.block_size__minimum = 512;
    cfg.block_size__maximum = 4 * kBlock;
    cfg.cache_size__blocks = 64;

    std::string expected;
    for (size_t i = 0; i < kBlocks; ++i) expected += std::string(kBlock, static_cast<char>('0' + i % 64));
    {
        compio_archive *archive = compio_open_archive(name, "w+", &cfg);
        ASSERT_NE(archive, nullptr);
        compio_file *file = compio_open_file("data", archive);
        ASSERT_EQ(compio_write(expected.data(), expected.size(), file), expected.size());
        compio_close_file(file);
        compio_close_archive(archive);
    }

    compio_archive *archive = compio_open_archive(name, "r+", &cfg);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("data", archive);
    // A transaction keeps blocks 3 and 4 modified in the cache, oldest there.
    ASSERT_EQ(compio_begin_transaction(archive), COMPIO_SUCCESS);
    const std::string patch(100, 'Z');
    for (size_t at : {3 * kBlock + 10, 4 * kBlock + 10}) {
        compio_seek(file, at, COMPIO_SEEK_SET);
        ASSERT_EQ(compio_write(patch.data(), patch.size(), file), patch.size());
        expected.replace(at, patch.size(), patch);
    }
    // Blocks read backwards, which reads nothing ahead, fill the cache, so
    // the second block read ahead from block 1 evicts block 3.
    for (size_t i = kBlocks - 1; i >= kBlocks - 60; --i) {
        ASSERT_EQ(read_at(file, i * kBlock, 16), expected.substr(i * kBlock, 16));
    }

    compio_seek(file, 0, COMPIO_SEEK_SET);
    std::string got;
    std::string part(kBlock / 2, '\0');
    while (compio_read(part.data(), part.size(), file) == part.size()) got += part;
    EXPECT_TRUE(got == expected);
    ASSERT_EQ(compio_commit_transaction(archive), COMPIO_SUCCESS);

    compio_close_file(file);
    compio_close_archive(archive);
    remove(name);
    remove((std::string(name) + ".wal").c_str());
}
