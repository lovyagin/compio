// A file, and with random data the archive as well, past 4 GiB: edits around the 2 and 4 GiB marks, a kill,
// recovery, compaction and compio_repair.
#include "stress.hpp"

#include <cstdio>
#include <cstring>
#include <filesystem>

namespace stress {

namespace {

constexpr uint64_t total = (uint64_t{9} << 30) / 2;
constexpr size_t portion = size_t{8} << 20;

// The original contents are computed, so the model does not need memory of its size.
void original(bool noise, uint64_t at, uint8_t *out, size_t size) {
    while (size > 0) {
        uint64_t x = at / 8;
        if (noise) {
            x += 0x9e3779b97f4a7c15;
            x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9;
            x = (x ^ (x >> 27)) * 0x94d049bb133111eb;
            x ^= x >> 31;
        } else if (x % 512 != 0) {
            x = 0x6162636465666768;
        }
        const size_t skip = at % 8, n = std::min<size_t>(size, 8 - skip);
        std::memcpy(out, reinterpret_cast<const uint8_t *>(&x) + skip, n);
        out += n;
        at += n;
        size -= n;
    }
}

struct piece {
    uint64_t from; // in the original contents, unless `own`
    uint64_t size;
    bool own;
    bytes data;
};

class piece_table {
    std::vector<piece> pieces_;
    bool noise_;
    uint64_t size_ = total;

    size_t cut(uint64_t at) {
        size_t i = 0;
        for (; i < pieces_.size() && at >= pieces_[i].size; ++i) at -= pieces_[i].size;
        if (at == 0) return i;
        piece tail = pieces_[i];
        tail.from += at;
        tail.size -= at;
        if (tail.own) {
            tail.data.erase(tail.data.begin(), tail.data.begin() + static_cast<ptrdiff_t>(at));
            pieces_[i].data.resize(at);
        }
        pieces_[i].size = at;
        pieces_.insert(pieces_.begin() + static_cast<ptrdiff_t>(i) + 1, std::move(tail));
        return i + 1;
    }

public:
    explicit piece_table(bool noise) : pieces_{{0, total, false, {}}}, noise_(noise) {}
    uint64_t size() const { return size_; }

    void insert(uint64_t at, const bytes &data) {
        const size_t i = cut(at);
        pieces_.insert(pieces_.begin() + static_cast<ptrdiff_t>(i), {0, data.size(), true, data});
        size_ += data.size();
    }
    void erase(uint64_t at, uint64_t size) {
        if (size == 0) return;
        const size_t from = cut(at), to = cut(at + size);
        pieces_.erase(pieces_.begin() + static_cast<ptrdiff_t>(from), pieces_.begin() + static_cast<ptrdiff_t>(to));
        size_ -= size;
    }
    void read(uint64_t at, uint8_t *out, size_t size) const {
        for (const auto &p : pieces_) {
            if (size == 0) return;
            if (at >= p.size) {
                at -= p.size;
                continue;
            }
            const size_t n = static_cast<size_t>(std::min<uint64_t>(size, p.size - at));
            if (p.own) std::memcpy(out, p.data.data() + at, n);
            else original(noise_, p.from + at, out, n);
            out += n;
            size -= n;
            at = 0;
        }
    }
};

void edit(compio_file *file, piece_table &model, generator &r) {
    for (int i = 0; i < 300; ++i) {
        const uint64_t marks[] = {uint64_t{1} << 31, uint64_t{1} << 32, model.size(), below(r, model.size())};
        uint64_t at = marks[below(r, 4)] + below(r, 9000);
        at = std::min(at - std::min<uint64_t>(at, below(r, 20000)), model.size());
        const uint64_t action = below(r, 5);
        bytes data = random_bytes(r, 1 + below(r, 15000));
        const uint64_t rest = std::min<uint64_t>(data.size(), model.size() - at);
        REQUIRE(compio_seek(file, static_cast<int64_t>(at), COMPIO_SEEK_SET) == 0);
        REQUIRE(compio_tell(file) == at);
        if (action < 2) {
            REQUIRE(compio_write(data.data(), data.size(), file) == data.size());
            model.erase(at, rest);
            model.insert(at, data);
        } else if (action < 3) {
            REQUIRE(compio_insert(data.data(), data.size(), file) == data.size());
            model.insert(at, data);
        } else if (action < 4) {
            REQUIRE(compio_erase(rest, file) == rest);
            model.erase(at, rest);
        } else {
            bytes expected(rest);
            model.read(at, expected.data(), expected.size());
            REQUIRE(compio_read(data.data(), data.size(), file) == rest);
            REQUIRE(std::equal(expected.begin(), expected.end(), data.begin()));
        }
        REQUIRE(compio_get_size(file) == model.size());
    }
}

template <typename F>
void compare(const piece_table &model, F &&read) {
    bytes found(portion), expected(portion);
    for (uint64_t at = 0; at < model.size();) {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(portion, model.size() - at));
        REQUIRE(read(found.data(), n) == n);
        model.read(at, expected.data(), n);
        if (std::memcmp(found.data(), expected.data(), n) != 0) fail("contents differ after %llu", static_cast<unsigned long long>(at));
        at += n;
    }
}

} // namespace

void large(const std::string &path, uint64_t seed) {
    generator r(seed);
    const bool noise = seed % 2 == 0;
    compio_config config;
    compio_build_default_config(&config);
    compio_build_lz4_compressor(&config.compressor);
    piece_table model(noise);

    compio_archive *archive = compio_open_archive(path.c_str(), "w", &config);
    REQUIRE(archive);
    compio_file *file = compio_open_file("f", archive);
    REQUIRE(file);
    bytes data(portion);
    for (uint64_t at = 0; at < total; at += data.size()) {
        data.resize(static_cast<size_t>(std::min<uint64_t>(portion, total - at)));
        original(noise, at, data.data(), data.size());
        REQUIRE(compio_write(data.data(), data.size(), file) == data.size());
    }
    data = {};
    REQUIRE(compio_flush(archive) == 0);
    REQUIRE(!noise || std::filesystem::file_size(path) > uint64_t{1} << 32);

    edit(file, model, r);
    REQUIRE(compio_close_file(file) == 0);
    const std::string killed = path + "_killed";
    copy_archive(path, killed);
    REQUIRE(compio_close_archive(archive) == 0);
    remove_archive(path);

    archive = compio_open_archive(killed.c_str(), "r+", &config);
    REQUIRE(archive);
    file = compio_open_file("f", archive);
    REQUIRE(file);
    REQUIRE(compio_get_size(file) == model.size());
    compare(model, [&](uint8_t *out, size_t n) { return compio_read(out, n, file); });
    const uint64_t third = model.size() / 3;
    REQUIRE(compio_seek(file, 1000, COMPIO_SEEK_SET) == 0);
    REQUIRE(compio_erase(third, file) == third);
    model.erase(1000, third);
    REQUIRE(compio_defragment(archive) == 0);
    edit(file, model, r);
    REQUIRE(compio_seek(file, 0, COMPIO_SEEK_SET) == 0);
    compare(model, [&](uint8_t *out, size_t n) { return compio_read(out, n, file); });
    REQUIRE(compio_close_file(file) == 0);
    REQUIRE(compio_close_archive(archive) == 0);

    const std::string output = path + "_out";
    std::filesystem::create_directory(output);
    REQUIRE(compio_repair(killed.c_str(), output.c_str()) == 1);
    remove_archive(killed);
    FILE *repaired = std::fopen((output + "/f").c_str(), "rb");
    REQUIRE(repaired);
    compare(model, [&](uint8_t *out, size_t n) { return std::fread(out, 1, n, repaired); });
    REQUIRE(std::fgetc(repaired) == EOF);
    std::fclose(repaired);
    std::filesystem::remove_all(output);
}

} // namespace stress
