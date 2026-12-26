#include <gtest/gtest.h>

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <string>

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

#include "compio.hpp"
#include "test_util.hpp"

class CppWrapperTest : public ::testing::Test {
protected:
    char fn[256];

    void SetUp() override { generate_tmp_fn(fn, sizeof(fn)); }
    void TearDown() override {
        remove(fn);
        remove((std::string(fn) + ".wal").c_str());
    }

    static std::string read_all(compio::File &f) {
        std::string out(f.get_size(), '\0');
        f.seek(0);
        EXPECT_EQ(f.read(out.data(), out.size()), out.size());
        return out;
    }
};

TEST_F(CppWrapperTest, InsertEraseAndSize) {
    compio::Archive ar(fn, "w");
    compio::File f = ar.open_file("data");

    const std::string base = "0123456789";
    ASSERT_EQ(f.write(base.data(), base.size()), base.size());
    EXPECT_EQ(f.get_size(), base.size());

    f.seek(4);
    const std::string ins = "ABCD";
    ASSERT_EQ(f.insert(ins.data(), ins.size()), ins.size());
    EXPECT_EQ(f.tell(), 8u);
    EXPECT_EQ(read_all(f), "0123ABCD456789");

    f.seek(2);
    ASSERT_EQ(f.erase(6), 6u);
    EXPECT_EQ(f.tell(), 2u);
    EXPECT_EQ(read_all(f), "01456789");
}

TEST_F(CppWrapperTest, DefragmentKeepsOpenFilesUsable) {
    compio::Archive ar(fn, "w");
    compio::File f = ar.open_file("data");
    const std::string data(1 << 16, 'x');
    ASSERT_EQ(f.write(data.data(), data.size()), data.size());
    EXPECT_NO_THROW(ar.defragment());
    EXPECT_EQ(f.get_size(), 1u << 16);
    std::string back(data.size(), '\0');
    f.seek(0);
    ASSERT_EQ(f.read(back.data(), back.size()), back.size());
    EXPECT_EQ(back, data);
}

TEST_F(CppWrapperTest, ClosedHandlesThrow) {
    compio::Archive ar(fn, "w");
    compio::File f = ar.open_file("data");
    f.close();
    char c = 0;
    EXPECT_THROW(f.get_size(), compio::Exception);
    EXPECT_THROW(f.insert(&c, 1), compio::Exception);
    EXPECT_THROW(f.erase(1), compio::Exception);
    ar.close();
    EXPECT_THROW(ar.defragment(), compio::Exception);
}

TEST_F(CppWrapperTest, FileMayOutliveTheArchive) {
    compio::Archive ar(fn, "w");
    compio::File f = ar.open_file("data");
    ASSERT_EQ(f.write("data", 4), 4u);
    ar.close();
    char c = 0;
    EXPECT_EQ(f.write("x", 1), 0u);
    EXPECT_EQ(f.read(&c, 1), 0u);
    f.close();
    compio::Archive again(fn, "r");
    compio::File g = again.open_file("data");
    EXPECT_EQ(read_all(g), "data");
}

TEST_F(CppWrapperTest, ConfigSetsEveryField) {
    compio::Config config;
    config.set_block_size(8192)
        .set_block_size_limits(1024, 65536)
        .set_btree_degree(7)
        .set_cache_nodes(11)
        .set_cache_blocks(12)
        .set_compression_threads(3)
        .set_defrag_step_bytes(1 << 20)
        .set_max_files(77)
        .set_checksum_type(COMPIO_CHECKSUM_FNV1A)
        .set_enable_wal(false)
        .set_wal_sync_mode(COMPIO_WAL_SYNC_ALWAYS)
        .set_wal_max_size(5000)
        .set_auto_batch_size(9);
    const compio_config &c = *config.get();
    EXPECT_EQ(c.block_size, 8192);
    EXPECT_EQ(c.block_size__minimum, 1024);
    EXPECT_EQ(c.block_size__maximum, 65536);
    EXPECT_EQ(c.b_tree_degree, 7);
    EXPECT_EQ(c.cache_size__nodes, 11);
    EXPECT_EQ(c.cache_size__blocks, 12);
    EXPECT_EQ(c.compression_threads, 3);
    EXPECT_EQ(c.defrag_step_bytes, 1u << 20);
    EXPECT_EQ(c.max_files, 77);
    EXPECT_EQ(c.checksum_type, COMPIO_CHECKSUM_FNV1A);
    EXPECT_FALSE(c.enable_wal);
    EXPECT_EQ(c.wal_sync_mode, COMPIO_WAL_SYNC_ALWAYS);
    EXPECT_EQ(c.wal_max_size_bytes, 5000u);
    EXPECT_EQ(c.auto_batch_size, 9);

    compio::Archive ar(fn, "w", config);
    compio::File f = ar.open_file("data");
    ASSERT_EQ(f.write("data", 4), 4u);
    EXPECT_FALSE(std::filesystem::exists(std::string(fn) + ".wal"));
}

TEST_F(CppWrapperTest, ExceptionsCarryTheErrorCode) {
    const std::string missing = std::string(fn) + ".missing";
    try {
        compio::Archive ar(missing, "r");
        FAIL();
    } catch (const compio::Exception &e) {
        EXPECT_EQ(e.code(), ENOENT);
        EXPECT_NE(std::string(e.what()).find(missing), std::string::npos);
    }
    compio::Archive ar(fn, "w");
    try {
        ar.remove_file("nothing");
        FAIL();
    } catch (const compio::Exception &e) {
        EXPECT_EQ(e.code(), ENOENT);
    }
    try {
        ar.open_file(std::string(COMPIO_FNAME_MAX_SIZE, 'n'));
        FAIL();
    } catch (const compio::Exception &e) {
        EXPECT_EQ(e.code(), ENAMETOOLONG);
    }
    try {
        ar.commit_transaction();
        FAIL();
    } catch (const compio::Exception &e) {
        EXPECT_EQ(e.code(), EINVAL);
    }
}

TEST_F(CppWrapperTest, TransactionIsAbortedUnlessCommitted) {
    compio::Archive ar(fn, "w");
    compio::File f = ar.open_file("data");
    ASSERT_EQ(f.write("base", 4), 4u);

    try {
        compio::Transaction tx(ar);
        f.write("lost", 4);
        throw std::runtime_error("stop");
    } catch (const std::runtime_error &) {
    }
    EXPECT_EQ(read_all(f), "base");

    {
        compio::Transaction tx(ar);
        f.seek(0, COMPIO_SEEK_END);
        ASSERT_EQ(f.write("kept", 4), 4u);
        tx.commit();
        EXPECT_THROW(tx.commit(), compio::Exception);
        EXPECT_THROW(tx.abort(), compio::Exception);
    }
    EXPECT_EQ(read_all(f), "basekept");

    {
        compio::Transaction tx(ar);
        f.seek(0);
        ASSERT_EQ(f.erase(4), 4u);
        tx.abort();
        EXPECT_EQ(read_all(f), "basekept");
    }
    // The next one can start: none of the above left a transaction open.
    compio::Transaction next(ar);
    EXPECT_THROW(compio::Transaction nested(ar), compio::Exception);
    f.seek(0);
    ASSERT_EQ(f.write("gone", 4), 4u);
    f.close();
    ar.close();
    compio::Archive again(fn, "r");
    compio::File g = again.open_file("data");
    EXPECT_EQ(read_all(g), "basekept");
}

TEST_F(CppWrapperTest, BatchesInsideATransaction) {
    compio::Archive ar(fn, "w");
    compio::File f = ar.open_file("data");
    {
        compio::Transaction tx(ar);
        {
            compio::Batch batch(ar);
            ASSERT_EQ(f.write("one", 3), 3u);
            try {
                tx.commit();
                FAIL();
            } catch (const compio::Exception &e) {
                EXPECT_EQ(e.code(), EBUSY);
            }
        }
        tx.commit();
    }
    EXPECT_EQ(read_all(f), "one");
    {
        compio::Transaction tx(ar);
        compio::Batch batch(ar);
        ASSERT_EQ(f.write("two", 3), 3u);
        tx.abort();
    }
    EXPECT_EQ(read_all(f), "one");
    {
        compio::Batch outer(ar);
        {
            compio::Batch inner(ar);
            ASSERT_EQ(f.write("two", 3), 3u);
            inner.end();
            EXPECT_THROW(inner.end(), compio::Exception);
        }
        EXPECT_THROW(ar.defragment(), compio::Exception);
        ASSERT_EQ(f.write("three", 5), 5u);
    }
    EXPECT_NO_THROW(ar.defragment());
    EXPECT_EQ(read_all(f), "onetwothree");
    f.close();
    ar.close();
    compio::Archive again(fn, "r");
    compio::File g = again.open_file("data");
    EXPECT_EQ(read_all(g), "onetwothree");
}

TEST_F(CppWrapperTest, CompressorsWithLevels) {
    EXPECT_EQ(compio::compressors::zlib(9).level, 9);
    EXPECT_EQ(compio::compressors::lz4(4).level, 4);
    EXPECT_EQ(compio::compressors::zstd(1).level, 1);
    EXPECT_EQ(compio::compressors::brotli(3).level, 3);
    EXPECT_THROW(compio::compressors::by_type(COMPIO_COMPRESS_CUSTOM), compio::Exception);

    const std::string data(100000, 'z');
    {
        compio::Archive ar(fn, "w", compio::Config().set_compressor(compio::compressors::zstd(1)));
        ASSERT_EQ(ar.open_file("data").write(data.data(), data.size()), data.size());
    }
    const auto type = compio::compression_type(fn);
    EXPECT_EQ(type, COMPIO_COMPRESS_ZSTD);
    compio::Archive ar(fn, "r", compio::Config().set_compressor(compio::compressors::by_type(type)));
    compio::File f = ar.open_file("data");
    EXPECT_EQ(read_all(f), data);
}

TEST_F(CppWrapperTest, StatisticsAndFeatures) {
    compio::Archive ar(fn, "w", compio::Config().set_deduplicate(true).set_fragmentation_threshold(100));
    EXPECT_EQ(ar.features().incompat, 0u);
    std::string data(1 << 18, '\0');
    uint32_t x = 1;
    for (char &c : data) c = static_cast<char>((x = x * 1664525 + 1013904223) >> 24);
    compio::File first = ar.open_file("first");
    ASSERT_EQ(first.write(data.data(), data.size()), data.size());
    EXPECT_GE(first.auto_batch_count(), 0);
    ar.flush();
    EXPECT_FALSE(first.is_auto_batching());
    compio::File second = ar.open_file("second");
    ASSERT_EQ(second.write(data.data(), data.size()), data.size());
    ar.flush();
    EXPECT_EQ(ar.features().incompat, COMPIO_INCOMPAT_SHARED_BLOCKS);
    EXPECT_EQ(ar.features().compat, 0u);

    first.close();
    second.close();
    ar.remove_file("first");
    ar.remove_file("second");
    ar.flush();
    const auto stats = ar.fragmentation_stats();
    EXPECT_GT(stats.num_free_regions, 0u);
    EXPECT_GE(stats.total_free_bytes, stats.largest_free_region);
    EXPECT_NE(ar.get(), nullptr);
    ar.close();
    EXPECT_EQ(ar.get(), nullptr);
    EXPECT_THROW(ar.features(), compio::Exception);
    EXPECT_THROW(ar.fragmentation_stats(), compio::Exception);
    EXPECT_THROW(ar.begin_batch(), compio::Exception);
}

TEST_F(CppWrapperTest, Repair) {
    const std::string dir = std::string(fn) + ".out";
    {
        compio::Archive ar(fn, "w");
        ASSERT_EQ(ar.open_file("data").write("text", 4), 4u);
    }
    EXPECT_EQ(compio::repair(fn, dir), 1);
    std::ifstream in(std::filesystem::path(dir) / "data", std::ios::binary);
    std::string text;
    in >> text;
    in.close();
    EXPECT_EQ(text, "text");
    std::filesystem::remove_all(dir);
    EXPECT_THROW(compio::repair(std::string(fn) + ".missing", dir), compio::Exception);
    std::filesystem::remove_all(dir);
}

#ifndef _WIN32
// A limit on the file size stands in for a full disk.
TEST_F(CppWrapperTest, FlushThrowsWhenNothingCanBeWritten) {
    compio::Archive ar(fn, "w");
    compio::File f = ar.open_file("data");
    ASSERT_EQ(f.write("data", 4), 4u);
    EXPECT_NO_THROW(ar.flush());
    ASSERT_EQ(f.write("more", 4), 4u);

    rlimit saved{};
    ASSERT_EQ(getrlimit(RLIMIT_FSIZE, &saved), 0);
    const rlimit full{0, saved.rlim_max};
    auto *const handler = std::signal(SIGXFSZ, SIG_IGN);
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &full), 0);
    EXPECT_THROW(ar.flush(), compio::Exception);
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &saved), 0);
    std::signal(SIGXFSZ, handler);

    f.close();
    try {
        ar.close();
    } catch (const compio::Exception &) {
    }
    compio::Archive again(fn, "r+");
    compio::File g = again.open_file("data");
    const std::string left = read_all(g);
    EXPECT_TRUE(left == "data" || left == "datamore") << left;
}
#endif
