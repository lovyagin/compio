#include <gtest/gtest.h>

#include <cstdio>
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
