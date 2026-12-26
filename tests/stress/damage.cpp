// Damages an archive or its journal and uses it. Any error is fine; a crash, a hang or
// silently wrong data is not.
#include "stress.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>

namespace stress {

namespace {

constexpr size_t file_count = 3;

bytes load(const std::string &path) {
    bytes data;
    if (FILE *file = std::fopen(path.c_str(), "rb")) {
        std::array<uint8_t, 4096> buffer;
        for (size_t n; (n = std::fread(buffer.data(), 1, buffer.size(), file)) > 0;) {
            data.insert(data.end(), buffer.begin(), buffer.begin() + n);
        }
        std::fclose(file);
    }
    return data;
}

void save(const std::string &path, const bytes &data) {
    FILE *file = std::fopen(path.c_str(), "wb");
    REQUIRE(file);
    if (!data.empty()) REQUIRE(std::fwrite(data.data(), 1, data.size(), file) == data.size());
    REQUIRE(std::fclose(file) == 0);
}

void spoil(bytes &data, generator &r) {
    for (uint64_t times = 1 + below(r, 3); times > 0 && !data.empty(); --times) {
        const size_t at = below(r, one_in(r, 3) ? std::min<size_t>(data.size(), 8192) : data.size());
        const size_t rest = data.size() - at;
        switch (below(r, 6)) {
        case 0: data[at] ^= static_cast<uint8_t>(1u << below(r, 8)); break;
        case 1: data[at] = static_cast<uint8_t>(r()); break;
        case 2:
            for (size_t i = 0, n = std::min<size_t>(rest, 1 + below(r, 64)); i < n; ++i) data[at + i] = static_cast<uint8_t>(r());
            break;
        case 3: std::memset(&data[at], 0xFF, std::min<size_t>(rest, 8)); break;
        case 4: {
            const size_t from = below(r, data.size());
            std::memmove(&data[at], &data[from], std::min({static_cast<size_t>(1 + below(r, 600)), rest, data.size() - from}));
            break;
        }
        default: data.resize(at);
        }
    }
}

} // namespace

void damage(const std::string &path, uint64_t seed) {
    generator r(seed);
    compio_config config = random_config(r);
    std::array<std::vector<bytes>, file_count> states;
    compio_archive *archive = compio_open_archive(path.c_str(), "w", &config);
    REQUIRE(archive);
    const auto name = [](size_t i) { return "f" + std::to_string(i); };
    for (size_t i = 0; i < file_count; ++i) {
        bytes data = random_bytes(r, 1000 + below(r, 30000));
        compio_file *file = compio_open_file(name(i).c_str(), archive);
        REQUIRE(file);
        states[i].push_back({});
        REQUIRE(compio_write(data.data(), data.size(), file) == data.size());
        states[i].push_back(data);
        if (i == 1) {
            REQUIRE(compio_flush(archive) == 0);
            REQUIRE(compio_seek(file, 100, COMPIO_SEEK_SET) == 0);
            REQUIRE(compio_erase(500, file) == 500);
            model_erase(data, 100, 500);
            states[i].push_back(data);
        }
        REQUIRE(compio_close_file(file) == 0);
    }
    // As a killed process leaves it: a journal with the last operations.
    const bytes good = load(path), good_journal = load(path + ".wal");
    REQUIRE(compio_close_archive(archive) == 0);

    const std::string output = path + "_out";
    for (int round = 0; round < 20; ++round) {
        bytes data = good, journal = good_journal;
        if (!one_in(r, 4)) spoil(data, r);
        if (one_in(r, 4) || data == good) spoil(journal, r);
        save(path, data);
        save(path + ".wal", journal);
        if (one_in(r, 4)) {
            std::filesystem::create_directory(output);
            compio_repair(path.c_str(), output.c_str());
            std::filesystem::remove_all(output);
            continue;
        }
        archive = compio_open_archive(path.c_str(), one_in(r, 2) ? "r+" : "r", &config);
        if (!archive) continue;
        for (size_t i = 0; i < file_count; ++i) {
            compio_file *file = compio_open_file(name(i).c_str(), archive);
            if (!file) continue;
            const uint64_t size = compio_get_size(file);
            if (size < 1000000) {
                bytes found(size + 1);
                const uint64_t got = compio_read(found.data(), size, file);
                found.pop_back();
                if (got == size && std::find(states[i].begin(), states[i].end(), found) == states[i].end()) {
                    fail("round %d: file %zu was read without an error, but its contents never existed", round, i);
                }
                compio_seek(file, static_cast<int64_t>(size / 2), COMPIO_SEEK_SET);
                compio_write("some new data", 13, file);
                compio_insert("xyz", 3, file);
                compio_erase(5, file);
            }
            compio_close_file(file);
        }
        compio_flush(archive);
        compio_defragment(archive);
        compio_remove_file(archive, "f0");
        compio_close_archive(archive);
    }
}

} // namespace stress
