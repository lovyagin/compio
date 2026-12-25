#include <gtest/gtest.h>

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "compio.h"
#include "test_util.hpp"

namespace {

enum class call { none, read, seek };

// Fails one call of the given kind, after `skip` others. Every later call works again.
struct passing_error {
    call kind = call::none;
    int skip = 0;
    bool hit = false;
} error;

bool fails(call kind) {
    if (error.kind != kind || error.hit || error.skip-- > 0) return false;
    error.hit = true;
    errno = EIO;
    return true;
}

} // namespace

extern "C" {
int __real_fseeko(FILE *, off_t, int);
size_t __real_fread(void *, size_t, size_t, FILE *);

int __wrap_fseeko(FILE *stream, off_t offset, int whence) {
    return fails(call::seek) ? -1 : __real_fseeko(stream, offset, whence);
}

size_t __wrap_fread(void *data, size_t size, size_t count, FILE *stream) {
    return fails(call::read) ? 0 : __real_fread(data, size, count, stream);
}
}

class ReadErrorTest : public ::testing::TestWithParam<call> {
protected:
    char name[256];
    std::string path, journal, saved;
    compio_config config;

    void SetUp() override {
        generate_tmp_fn(name, sizeof(name));
        path = name;
        journal = path + ".wal";
        saved = path + ".saved";
        compio_build_default_config(&config);
        config.block_size = 256;
        config.block_size__minimum = 128;
        config.block_size__maximum = 512;
        config.b_tree_degree = 2;
        config.cache_size__nodes = 4;
        config.cache_size__blocks = 4;
        config.auto_batch_size = 0;
        config.fragmentation_threshold = 100;
    }

    void TearDown() override {
        error = {};
        for (const auto &file : {path, journal, saved, saved + ".wal"}) std::filesystem::remove(file);
    }

    static std::vector<uint8_t> bytes(size_t size, uint32_t seed) {
        std::vector<uint8_t> data(size);
        for (auto &byte : data) byte = static_cast<uint8_t>((seed = seed * 1664525 + 1013904223) >> 24);
        return data;
    }

    void save() const {
        const auto options = std::filesystem::copy_options::overwrite_existing;
        std::filesystem::copy_file(path, saved, options);
        if (config.enable_wal) std::filesystem::copy_file(journal, saved + ".wal", options);
    }

    void restore() const {
        const auto options = std::filesystem::copy_options::overwrite_existing;
        std::filesystem::copy_file(saved, path, options);
        if (config.enable_wal) std::filesystem::copy_file(saved + ".wal", journal, options);
    }

    std::vector<uint8_t> contents(compio_archive *archive) const {
        compio_file *file = compio_open_file("a", archive);
        std::vector<uint8_t> data(compio_get_size(file));
        EXPECT_EQ(compio_read(data.data(), data.size(), file), data.size());
        compio_close_file(file);
        return data;
    }
};

// What a killed process leaves: a journal that holds the only copy of the last operations.
TEST_P(ReadErrorTest, OpeningAnArchiveWithAJournalLosesNothing) {
    config.enable_wal = true;
    config.wal_sync_mode = COMPIO_WAL_SYNC_ALWAYS;
    config.wal_max_size_bytes = 0;
    auto expected = bytes(3000, 1);
    compio_archive *archive = compio_open_archive(name, "w", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("a", archive);
    ASSERT_EQ(compio_write(expected.data(), expected.size(), file), expected.size());
    compio_flush(archive);
    const auto more = bytes(700, 2);
    compio_seek(file, 1000, COMPIO_SEEK_SET);
    ASSERT_EQ(compio_insert(more.data(), more.size(), file), more.size());
    expected.insert(expected.begin() + 1000, more.begin(), more.end());
    save();
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);

    int skip = 0;
    for (bool hit = true; hit; ++skip) {
        restore();
        error = {GetParam(), skip, false};
        archive = compio_open_archive(name, "r+", &config);
        hit = error.hit;
        error = {};
        if (archive) compio_close_archive(archive);
        archive = compio_open_archive(name, "r+", &config);
        ASSERT_NE(archive, nullptr) << skip;
        EXPECT_TRUE(contents(archive) == expected) << skip;
        EXPECT_EQ(compio_close_archive(archive), COMPIO_SUCCESS) << skip;
    }
    EXPECT_GT(skip, 5);
}

TEST_P(ReadErrorTest, ChangeLeavesAWholeArchive) {
    config.enable_wal = false;
    const auto before = bytes(9000, 1);
    compio_archive *archive = compio_open_archive(name, "w", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("a", archive);
    ASSERT_EQ(compio_write(before.data(), before.size(), file), before.size());
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    save();

    constexpr size_t length = 1500;
    const auto more = bytes(length, 3);
    for (const bool erase : {true, false}) {
        for (const size_t at : {size_t{0}, size_t{4100}, before.size() - length - 100}) {
            auto after = before;
            const auto begin = after.begin() + static_cast<std::ptrdiff_t>(at);
            if (erase) {
                after.erase(begin, begin + length);
            } else {
                after.insert(begin, more.begin(), more.end());
            }
            int skip = 0;
            for (bool hit = true; hit; ++skip) {
                restore();
                archive = compio_open_archive(name, "r+", &config);
                ASSERT_NE(archive, nullptr);
                file = compio_open_file("a", archive);
                compio_seek(file, static_cast<int64_t>(at), COMPIO_SEEK_SET);
                error = {GetParam(), skip, false};
                const uint64_t done = erase ? compio_erase(length, file) : compio_insert(more.data(), length, file);
                hit = error.hit;
                error = {};
                compio_close_file(file);
                const bool closed = compio_close_archive(archive) == COMPIO_SUCCESS;

                archive = compio_open_archive(name, "r+", &config);
                ASSERT_NE(archive, nullptr);
                const auto found = contents(archive);
                EXPECT_TRUE(found == after || (found == before && (done != length || !closed)))
                    << (erase ? "erase at " : "insert at ") << at << " call " << skip;
                EXPECT_EQ(compio_defragment(archive), COMPIO_SUCCESS) << at << " call " << skip;
                EXPECT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
            }
            EXPECT_GT(skip, 5);
        }
    }
}

INSTANTIATE_TEST_SUITE_P(Calls, ReadErrorTest, ::testing::Values(call::read, call::seek),
                         [](const auto &info) { return info.param == call::read ? "read" : "seek"; });
