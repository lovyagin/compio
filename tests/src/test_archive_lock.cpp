// One writer or many readers: a second writer would publish over the first one, and both would report success.
#include <gtest/gtest.h>

#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <string>

#ifndef _WIN32
#include <csignal>
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "compio.h"
#include "test_util.hpp"

class ArchiveLockTest : public ::testing::Test {
protected:
    char fn[256];
    compio_config config;

    void SetUp() override {
        generate_tmp_fn(fn, sizeof(fn));
        compio_build_default_config(&config);
        compio_archive *archive = compio_open_archive(fn, "w", &config);
        ASSERT_NE(archive, nullptr);
        compio_file *file = compio_open_file("a", archive);
        ASSERT_NE(file, nullptr);
        ASSERT_EQ(compio_write("contents", 8, file), 8u);
        ASSERT_EQ(compio_close_file(file), 0);
        ASSERT_EQ(compio_close_archive(archive), 0);
    }

    void TearDown() override {
        std::remove(fn);
        std::remove((std::string(fn) + ".wal").c_str());
    }

    compio_archive *open(const char *mode) {
        errno = 0;
        return compio_open_archive(fn, mode, &config);
    }

    void expect_busy(const char *mode) {
        EXPECT_EQ(open(mode), nullptr) << mode;
        EXPECT_EQ(errno, EBUSY) << mode;
    }

    static void expect_contents(compio_archive *archive) {
        compio_file *file = compio_open_file("a", archive);
        ASSERT_NE(file, nullptr);
        EXPECT_EQ(compio_seek(file, 0, COMPIO_SEEK_SET), 0); // append modes start at the end
        char data[9] = {};
        EXPECT_EQ(compio_read(data, 8, file), 8u);
        EXPECT_STREQ(data, "contents");
        compio_close_file(file);
    }
};

TEST_F(ArchiveLockTest, WriterExcludesEveryone) {
    for (const char *mode : {"r+", "a", "a+"}) {
        compio_archive *writer = open(mode);
        ASSERT_NE(writer, nullptr) << mode;
        for (const char *other : {"r", "r+", "w", "w+", "a", "a+"}) expect_busy(other);
        expect_contents(writer); // a refused "w" must not have emptied the file
        ASSERT_EQ(compio_close_archive(writer), 0) << mode;
    }
    compio_archive *reader = open("r");
    ASSERT_NE(reader, nullptr);
    expect_contents(reader);
    compio_close_archive(reader);
}

TEST_F(ArchiveLockTest, ReadersShareAndExcludeWriters) {
    compio_archive *first = open("r");
    compio_archive *second = open("r");
    ASSERT_NE(first, nullptr);
    ASSERT_NE(second, nullptr);
    expect_busy("r+");
    expect_busy("w");
    compio_close_archive(first);
    expect_busy("r+");
    expect_contents(second);
    compio_close_archive(second);
    compio_archive *writer = open("r+");
    ASSERT_NE(writer, nullptr);
    EXPECT_EQ(compio_close_archive(writer), 0);
}

TEST_F(ArchiveLockTest, FailedOpenReleasesTheLock) {
    compio_config wrong = config;
    wrong.block_size = config.block_size * 2;
    wrong.block_size__maximum = wrong.block_size * 2;
    EXPECT_EQ(compio_open_archive(fn, "r+", &wrong), nullptr);
    compio_archive *writer = open("r+");
    ASSERT_NE(writer, nullptr);
    EXPECT_EQ(compio_close_archive(writer), 0);
}

TEST_F(ArchiveLockTest, RepairRefusesAnArchiveInUse) {
    const std::string output = std::string(fn) + "_out";
    compio_archive *writer = open("r+");
    ASSERT_NE(writer, nullptr);
    errno = 0;
    EXPECT_EQ(compio_repair(fn, output.c_str()), COMPIO_ERROR);
    EXPECT_EQ(errno, EBUSY);
    EXPECT_EQ(compio_close_archive(writer), 0);
    EXPECT_EQ(compio_repair(fn, output.c_str()), 1);
    std::filesystem::remove_all(output);
}

TEST_F(ArchiveLockTest, OpenFileCanBeCopied) {
    compio_archive *writer = open("r+");
    ASSERT_NE(writer, nullptr);
    FILE *file = std::fopen(fn, "rb");
    ASSERT_NE(file, nullptr);
    char signature[4];
    EXPECT_EQ(std::fread(signature, 1, sizeof(signature), file), sizeof(signature));
    std::fclose(file);
    EXPECT_EQ(compio_close_archive(writer), 0);
}

#ifndef _WIN32
TEST_F(ArchiveLockTest, AnotherProcessIsRefusedUntilTheWriterDies) {
    int ready[2];
    ASSERT_EQ(pipe(ready), 0);
    const pid_t child = fork();
    ASSERT_GE(child, 0);
    if (child == 0) {
        compio_archive *writer = compio_open_archive(fn, "r+", &config);
        const char answer = writer ? 'y' : 'n';
        if (write(ready[1], &answer, 1) != 1) _exit(1);
        pause();
        _exit(0);
    }
    char answer = 0;
    ASSERT_EQ(read(ready[0], &answer, 1), 1);
    EXPECT_EQ(answer, 'y');
    expect_busy("r");
    expect_busy("r+");
    kill(child, SIGKILL);
    waitpid(child, nullptr, 0);
    compio_archive *archive = open("r+");
    ASSERT_NE(archive, nullptr);
    expect_contents(archive);
    EXPECT_EQ(compio_close_archive(archive), 0);
    close(ready[0]);
    close(ready[1]);
}

// A copy of the descriptor in a child, forked or running another program, holds no lock.
TEST_F(ArchiveLockTest, ChildOfTheWriterDoesNotKeepTheArchive) {
    for (const bool runs_a_program : {false, true}) {
        compio_archive *writer = open("r+");
        ASSERT_NE(writer, nullptr);
        const pid_t child = fork();
        ASSERT_GE(child, 0);
        if (child == 0) {
            if (runs_a_program) execlp("sleep", "sleep", "30", static_cast<char *>(nullptr));
            pause();
            _exit(0);
        }
        EXPECT_EQ(compio_close_archive(writer), 0);
        writer = open("r+");
        EXPECT_NE(writer, nullptr) << runs_a_program;
        if (writer) {
            EXPECT_EQ(compio_close_archive(writer), 0);
        }
        kill(child, SIGKILL);
        waitpid(child, nullptr, 0);
    }
}

// The writer dies, so only the closing of its files at exec can free the archive.
TEST_F(ArchiveLockTest, ProgramStartedByADeadWriterDoesNotKeepTheArchive) {
    int started[2];
    ASSERT_EQ(pipe(started), 0);
    const pid_t writer = fork();
    ASSERT_GE(writer, 0);
    if (writer == 0) {
        if (!compio_open_archive(fn, "r+", &config)) _exit(1);
        const pid_t program = fork();
        if (program == 0) {
            // The end of the pipe closes at exec too, which tells the test that it happened.
            fcntl(started[1], F_SETFD, FD_CLOEXEC);
            execlp("sleep", "sleep", "5", static_cast<char *>(nullptr));
            _exit(1);
        }
        kill(getpid(), SIGKILL);
    }
    close(started[1]);
    waitpid(writer, nullptr, 0);
    char nothing;
    EXPECT_EQ(read(started[0], &nothing, 1), 0);
    close(started[0]);
    compio_archive *archive = open("r+");
    EXPECT_NE(archive, nullptr);
    if (archive) {
        EXPECT_EQ(compio_close_archive(archive), 0);
    }
}
#endif
