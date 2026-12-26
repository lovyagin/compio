// One archive has one journal, whatever path it is opened by, and a refused open costs nothing.
#include <gtest/gtest.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <string>

#include "compio.h"
#include "test_util.hpp"

namespace fs = std::filesystem;

namespace {

class ArchivePathsTest : public ::testing::Test {
protected:
    const fs::path before = fs::current_path();
    fs::path directory;
    compio_config config;

    void SetUp() override {
        directory = fs::absolute(tmp_name());
        fs::remove(directory);
        fs::create_directories(directory / "sub");
        fs::current_path(directory);
        compio_build_default_config(&config);
        config.auto_batch_size = 0;
    }

    void TearDown() override {
        fs::current_path(before);
        std::error_code ignored;
        fs::remove_all(directory, ignored);
    }

    void append(const char *path, const char *mode, const std::string &text) {
        compio_archive *archive = compio_open_archive(path, mode, &config);
        ASSERT_NE(archive, nullptr) << strerror(errno);
        append(archive, text);
        ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    }

    static void append(compio_archive *archive, const std::string &text) {
        compio_file *file = compio_open_file("x", archive);
        ASSERT_NE(file, nullptr);
        ASSERT_EQ(compio_seek(file, 0, COMPIO_SEEK_END), COMPIO_SUCCESS);
        ASSERT_EQ(compio_write(text.data(), text.size(), file), text.size());
        compio_close_file(file);
    }

    std::string contents(const char *path) {
        compio_archive *archive = compio_open_archive(path, "r+", &config);
        if (!archive) return std::string("cannot open: ") + strerror(errno);
        compio_file *file = compio_open_file("x", archive);
        std::string text(compio_get_size(file), '\0');
        EXPECT_EQ(compio_read(text.data(), text.size(), file), text.size());
        compio_close_file(file);
        compio_close_archive(archive);
        return text;
    }
};

} // namespace

TEST_F(ArchivePathsTest, SymbolicLinkLeadsToTheSameJournal) {
    append("archive", "w", "one");
    std::error_code error;
    fs::create_symlink(fs::path("..") / "archive", fs::path("sub") / "link", error);
    if (error) GTEST_SKIP() << "no symbolic links: " << error.message();

    const char *const paths[] = {"archive", "sub/link"};
    for (int writer = 0; writer < 2; ++writer) {
        // Copies made while the archive is open are what a killed writer leaves.
        fs::create_directory("killed");
        compio_archive *archive = compio_open_archive(paths[writer], "r+", &config);
        ASSERT_NE(archive, nullptr);
        append(archive, "two");
        fs::copy_file("archive", "killed/archive");
        ASSERT_TRUE(fs::exists("archive.wal"));
        fs::copy_file("archive.wal", "killed/archive.wal");
        ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
        EXPECT_FALSE(fs::exists("sub/link.wal"));

        fs::rename("killed/archive", "archive");
        fs::rename("killed/archive.wal", "archive.wal");
        fs::remove("killed");
        EXPECT_EQ(contents(paths[1 - writer]), writer == 0 ? "onetwo" : "onetwotwo");
    }
}

TEST_F(ArchivePathsTest, JournalStaysWhenTheWorkingDirectoryChanges) {
    compio_archive *archive = compio_open_archive("archive", "w", &config);
    ASSERT_NE(archive, nullptr);
    append(archive, "one");
    fs::current_path("sub");
    ASSERT_EQ(compio_flush(archive), COMPIO_SUCCESS);
    append(archive, "two");
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    fs::current_path("..");
    EXPECT_TRUE(fs::is_empty("sub"));
    EXPECT_EQ(contents("archive"), "onetwo");
}

TEST_F(ArchivePathsTest, ArchiveIsNotEmptiedWhenItsJournalCannotBeWritten) {
    append("archive", "w", "precious");
    fs::remove("archive.wal");
    fs::create_directory("archive.wal");
    for (const char *mode : {"w", "w+", "a", "a+", "r+"}) {
        errno = 0;
        EXPECT_EQ(compio_open_archive("archive", mode, &config), nullptr) << mode;
        EXPECT_NE(errno, 0) << mode;
    }
    fs::remove("archive.wal");
    EXPECT_EQ(contents("archive"), "precious");
}

TEST_F(ArchivePathsTest, DirectoryIsNotAnEmptyArchive) {
    for (const char *mode : {"r", "r+", "w", "a"}) {
        errno = 0;
        EXPECT_EQ(compio_open_archive("sub", mode, &config), nullptr) << mode;
        EXPECT_NE(errno, 0) << mode;
    }
#ifndef _WIN32
    errno = 0;
    EXPECT_EQ(compio_open_archive("sub", "r", &config), nullptr);
    EXPECT_EQ(errno, EISDIR);
    EXPECT_EQ(compio_open_archive("/dev/null", "r", &config), nullptr);
    EXPECT_EQ(errno, EINVAL);
#endif
}
