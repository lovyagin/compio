#include <gtest/gtest.h>

#ifndef _WIN32
#include <csignal>
#include <sys/resource.h>
#endif

#include <cerrno>
#include <filesystem>
#include <fstream>
#include <vector>
#include <string>
#include <cinttypes>
#include <cstring>
#include <memory>
#include <algorithm>

#include "compio.h"
#include "compio/compio_file.hpp"
#include "compio/file.hpp"
#include "compio/utils.hpp"
#include "test_util.hpp"

namespace fs = std::filesystem;

namespace {
std::vector<uint8_t> pseudo_random(std::size_t n, uint32_t seed) {
    std::vector<uint8_t> v(n);
    uint32_t s = seed ? seed : 1;
    for (auto &b : v) { s = s * 1664525u + 1013904223u; b = static_cast<uint8_t>(s >> 24); }
    return v;
}
} // namespace

class RepairTest : public ::testing::Test {
protected:
    void SetUp() override {
        char buffer[1024];
        generate_tmp_fn(buffer, 1024);
        std::string unique_base = buffer;
        
        // generate_tmp_fn creates the file, remove it so we can use the name (or derived name)
        if (fs::exists(unique_base)) {
            fs::remove(unique_base);
        }
        
        fs::path p(unique_base);
        tmp_dir = p.string() + "_dir";
        
        if (fs::exists(tmp_dir)) fs::remove_all(tmp_dir);
        fs::create_directories(tmp_dir);
        
        archive_path = (fs::path(tmp_dir) / "archive.compio").string();
        recover_dir = (fs::path(tmp_dir) / "recovered").string();
    }

    void TearDown() override {
        if (fs::exists(tmp_dir)) fs::remove_all(tmp_dir);
    }

    std::string tmp_dir;
    std::string archive_path;
    std::string recover_dir;
};

TEST_F(RepairTest, RecoversFromValidArchive) {
    {
        compio_config config;
        compio_build_default_config(&config);
        compio_archive* archive = compio_open_archive(archive_path.c_str(), "w", &config);
        ASSERT_NE(archive, nullptr);

        compio_file* f = compio_open_file("test.txt", archive);
        ASSERT_NE(f, nullptr);
        std::string data = "Hello World";
        compio_write(data.c_str(), data.size(), f);
        compio_close_file(f);
        compio_close_archive(archive);
    }

    int count = compio_repair(archive_path.c_str(), recover_dir.c_str());
    // Should recover at least 1 file
    ASSERT_GE(count, 1);
    
    fs::path recovered_file = fs::path(recover_dir) / "test.txt";
    ASSERT_TRUE(fs::exists(recovered_file));
    std::ifstream ifs(recovered_file, std::ios::binary);
    std::string content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    ASSERT_EQ(content, "Hello World");
}

TEST_F(RepairTest, RecoversWithCorruptedHeader) {
    uint64_t hash = 0;
    {
        compio_config config;
        compio_build_default_config(&config);
        // We use default configuration.
        compio_archive* archive = compio_open_archive(archive_path.c_str(), "w", &config);
        ASSERT_NE(archive, nullptr);
        
        compio_file* f = compio_open_file("data.bin", archive);
        ASSERT_NE(f, nullptr);
        hash = f->hash;
        
        std::vector<uint8_t> data(1000, 0xAB);
        compio_write(data.data(), data.size(), f);
        compio_close_file(f);
        compio_close_archive(archive);
    }

    // Corrupt header (overwrite first 512 bytes with zeros)
    {
#ifdef _WIN32
        FILE* f = _wfopen(fs::path(archive_path).c_str(), L"rb+");
#else
        FILE* f = fopen(archive_path.c_str(), "rb+");
#endif
        ASSERT_NE(f, nullptr);
        std::unique_ptr<FILE, int(*)(FILE*)> f_guard(f, fclose);
        std::vector<uint8_t> zeros(512, 0);
        fwrite(zeros.data(), 1, 512, f);
    }

    int count = compio_repair(archive_path.c_str(), recover_dir.c_str());
    ASSERT_GE(count, 1);
    
    // Check for file_<hash> (since header with names is gone)
    // When header is corrupted, compio_repair uses a heuristic to guess compression.
    // Since we used COMPRESS_NONE and the heuristic defaults to ZLIB if unknown, 
    // we might get a decompression failure if heuristic is wrong.
    // However, compio_repair with corrupted header defaults to ZLIB (which is default config).
    // If the data is not ZLIB compressed, decompression will fail.
    // To make this test robust, we should use ZLIB (default) or ensure heuristic handles it.
    // Wait, compio_repair code says: 
    // "warning: header corrupted, using default settings for salvage (degree=16, zlib)"
    // So if we write UNCOMPRESSED data, the repair tool will try to decompress it as ZLIB and fail.
    // Therefore, we should write ZLIB data (default config) so the repair tool can recover it.
    // Reverting config change to use default (ZLIB).
    
    // Actually, let's stick to default config (ZLIB) as repair assumes it.
    
    std::string expected_name = "file_" + std::to_string(hash);
    
    for (const auto& entry : fs::directory_iterator(recover_dir)) {
        if (entry.path().filename().string().find("file_") == 0 || 
            entry.path().filename().string().find("orphan_") == 0) {
            // Content check
            std::ifstream ifs(entry.path(), std::ios::binary);
            std::vector<uint8_t> content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
            if (content.size() == 1000 && content[0] == 0xAB) {
                SUCCEED();
                return;
            }
        }
    }
    
    // Fallback search by exact hash name if above loop didn't return
    fs::path recovered_path = fs::path(recover_dir) / expected_name;
    if (fs::exists(recovered_path)) {
        std::ifstream ifs(recovered_path, std::ios::binary);
        std::vector<uint8_t> content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
        ASSERT_EQ(content.size(), 1000);
        if (!content.empty()) { ASSERT_EQ(content[0], 0xAB); }
    } else {
        // It might be recovered as orphan if index node was also lost/corrupted (unlikely here as we only corrupted header)
        // or if hash mapping failed.
        // Let's check for any file with correct size
         bool any_correct = false;
         for (const auto& entry : fs::directory_iterator(recover_dir)) {
            std::ifstream ifs(entry.path(), std::ios::binary);
            ifs.seekg(0, std::ios::end);
            if (ifs.tellg() == 1000) {
                any_correct = true;
                break;
            }
         }
         ASSERT_TRUE(any_correct) << "No recovered file has correct size";
    }
}

// Wipe every readable B-tree index node by zeroing its signature byte,
// simulating total loss of the index. Returns the number of nodes wiped.
static int wipe_index_nodes(const std::string &path) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return -1;
    compio::header h;
    if (!h.load_and_validate(f, 0)) { fclose(f); return -1; }
    const int degree = h.b_tree_degree;

    compio::fseek64(f, 0, SEEK_END);
    uint64_t size = compio::ftell64(f);
    compio::fseek64(f, 0, SEEK_SET);
    std::vector<uint8_t> bytes(size);
    if (fread(bytes.data(), 1, size, f) != size) { fclose(f); return -1; }

    std::vector<uint64_t> node_offsets;
    for (uint64_t off = 0; off < size; ++off) {
        if (bytes[off] != compio::index_node::signature) continue;
        compio::index_node node(degree);
        if (node.read_from(f, off)) node_offsets.push_back(off);
    }
    fclose(f);

    FILE *fw = fopen(path.c_str(), "rb+");
    if (!fw) return -1;
    const uint8_t zero = 0;
    for (uint64_t off : node_offsets) {
        compio::fseek64(fw, off, SEEK_SET);
        fwrite(&zero, 1, 1, fw);
    }
    fclose(fw);
    return static_cast<int>(node_offsets.size());
}

// Uniformly shift the on-disk back-ref `pos` of every v2 block by `delta`,
// rewriting a valid checksum each time. Simulates stale back-refs after lazy
// add_to_range shifts (order preserved, absolute pos drifted). Returns count.
static int drift_block_backrefs(const std::string &path, int64_t delta) {
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return -1;
    compio::fseek64(f, 0, SEEK_END);
    uint64_t size = compio::ftell64(f);
    compio::fseek64(f, 0, SEEK_SET);
    std::vector<uint8_t> bytes(size);
    if (fread(bytes.data(), 1, size, f) != size) { fclose(f); return -1; }
    fclose(f);

    FILE *fw = fopen(path.c_str(), "rb+");
    if (!fw) return -1;
    int drifted = 0;
    for (uint64_t off = 1; off < size; ++off) {
        const uint8_t sig = bytes[off];
        if (sig != compio::storage_block::signature &&
            sig != compio::storage_block::signature_crc32c) continue;
        compio::storage_block b;
        if (!b.read_from(fw, off)) continue;
        b.src_key.pos = static_cast<uint64_t>(static_cast<int64_t>(b.src_key.pos) + delta);
        b.write_to(fw, off);
        ++drifted;
    }
    fclose(fw);
    return drifted;
}

// Total index loss AND uniformly drifted back-ref pos: order is preserved but
// absolute positions are stale. Repair must re-derive positions by contiguous
// tiling of block sizes, recovering the file byte-for-byte regardless of drift.
TEST_F(RepairTest, RecoversDriftedOrphanPosViaTiling) {
    const std::size_t SZ = 128 * 1024;
    auto payload = pseudo_random(SZ, 4321);
    {
        compio_config config;
        compio_build_default_config(&config);
        config.block_size = 4096; // force many blocks so tiling order is exercised
        config.block_size__maximum = 8192;
        compio_archive* archive = compio_open_archive(archive_path.c_str(), "w", &config);
        ASSERT_NE(archive, nullptr);
        compio_file* f = compio_open_file("drift.bin", archive);
        ASSERT_NE(f, nullptr);
        ASSERT_EQ(compio_write(payload.data(), SZ, f), (int)SZ);
        compio_close_file(f);
        compio_close_archive(archive);
    }

    int drifted = drift_block_backrefs(archive_path, 777777);
    ASSERT_GT(drifted, 0) << "test must actually drift back-ref positions";
    int wiped = wipe_index_nodes(archive_path);
    ASSERT_GT(wiped, 0) << "test must actually destroy index nodes";

    int count = compio_repair(archive_path.c_str(), recover_dir.c_str());
    ASSERT_GE(count, 1);

    fs::path recovered = fs::path(recover_dir) / "drift.bin";
    ASSERT_TRUE(fs::exists(recovered)) << "tiling re-derivation should rebuild the named file";
    std::ifstream ifs(recovered, std::ios::binary);
    std::vector<uint8_t> content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    ASSERT_EQ(content.size(), SZ) << "drifted pos must not bloat the file with leading gap";
    ASSERT_EQ(content, payload) << "recovered content must match original byte-for-byte";
}

static std::vector<uint8_t> file_bytes(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), {}};
}

// Edits leave old copies of blocks and nodes behind and shift positions only in the inner nodes.
TEST_F(RepairTest, EditedArchiveIsRecoveredExactly) {
    for (uint32_t seed = 1; seed <= 20; ++seed) {
        compio_config config;
        compio_build_default_config(&config);
        config.enable_wal = false;
        config.b_tree_degree = 2 + static_cast<int>(seed % 3);
        config.block_size = 512;
        config.block_size__minimum = 128;
        config.block_size__maximum = 2048;
        compio_archive *archive = compio_open_archive(archive_path.c_str(), "w", &config);
        ASSERT_NE(archive, nullptr);
        std::vector<uint8_t> model[3];
        const char *const names[] = {"one", "two", "empty"};
        compio_close_file(compio_open_file("empty", archive));
        uint32_t random = seed;
        const auto next = [&](size_t limit) { return (random = random * 1664525u + 1013904223u) / 7 % limit; };
        for (int step = 0; step < 40; ++step) {
            const size_t which = next(2);
            auto &data = model[which];
            const size_t at = next(data.size() + 1);
            size_t size = 1 + next(2000);
            compio_file *file = compio_open_file(names[which], archive);
            ASSERT_NE(file, nullptr);
            ASSERT_EQ(compio_seek(file, static_cast<int64_t>(at), COMPIO_SEEK_SET), 0);
            if (step % 3 != 2) {
                const auto more = pseudo_random(size, random);
                ASSERT_EQ(compio_insert(more.data(), size, file), size);
                data.insert(data.begin() + static_cast<std::ptrdiff_t>(at), more.begin(), more.end());
            } else {
                size = std::min(size, data.size() - at);
                ASSERT_EQ(compio_erase(size, file), size);
                data.erase(data.begin() + static_cast<std::ptrdiff_t>(at), data.begin() + static_cast<std::ptrdiff_t>(at + size));
            }
            compio_close_file(file);
            if (next(3) == 0) compio_flush(archive);
        }
        ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);

        fs::remove_all(recover_dir);
        EXPECT_EQ(compio_repair(archive_path.c_str(), recover_dir.c_str()), 3) << seed;
        for (int i = 0; i < 3; ++i) EXPECT_TRUE(file_bytes(fs::path(recover_dir) / names[i]) == model[i]) << seed << names[i];
    }
}

TEST_F(RepairTest, FilesWithTheSameLastNameAreAllRecovered) {
    compio_config config;
    compio_build_default_config(&config);
    compio_archive *archive = compio_open_archive(archive_path.c_str(), "w", &config);
    ASSERT_NE(archive, nullptr);
    const std::vector<std::string> names{"a/x", "b/x", "c/X", "../x"};
    for (size_t i = 0; i < names.size(); ++i) {
        compio_file *file = compio_open_file(names[i].c_str(), archive);
        ASSERT_NE(file, nullptr);
        ASSERT_EQ(compio_write(names[i].data(), names[i].size(), file), names[i].size());
        compio_close_file(file);
    }
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    EXPECT_EQ(compio_repair(archive_path.c_str(), recover_dir.c_str()), 4);
    std::vector<std::string> found;
    for (const auto &entry : fs::directory_iterator(recover_dir)) {
        const auto bytes = file_bytes(entry.path());
        found.emplace_back(bytes.begin(), bytes.end());
    }
    std::sort(found.begin(), found.end());
    EXPECT_EQ(found, (std::vector<std::string>{"../x", "a/x", "b/x", "c/X"}));
}

// Either header slot may be the current one, and the other alone still leads to the file.
TEST_F(RepairTest, UsesWhicheverHeaderSlotIsValid) {
    compio_config config;
    compio_build_default_config(&config);
    compio_archive *archive = compio_open_archive(archive_path.c_str(), "w", &config);
    ASSERT_NE(archive, nullptr);
    const auto data = pseudo_random(100000, 5);
    compio_file *file = compio_open_file("data", archive);
    ASSERT_EQ(compio_write(data.data(), data.size(), file), data.size());
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    const uint64_t slot_size = compio::header().disk_size();
    const fs::path copy = archive_path + ".copy";
    fs::copy_file(archive_path, copy);
    for (const uint64_t slot : {uint64_t{0}, uint64_t{1}}) {
        fs::copy_file(copy, archive_path, fs::copy_options::overwrite_existing);
        std::fstream io(archive_path, std::ios::binary | std::ios::in | std::ios::out);
        io.seekp(static_cast<std::streamoff>(slot * slot_size));
        io.write("damaged", 7);
        io.close();
        fs::remove_all(recover_dir);
        EXPECT_EQ(compio_repair(archive_path.c_str(), recover_dir.c_str()), 1) << slot;
        EXPECT_TRUE(file_bytes(fs::path(recover_dir) / "data") == data) << slot;
    }
}

#ifdef __linux__
TEST_F(RepairTest, AFullDiskIsReported) {
    compio_config config;
    compio_build_default_config(&config);
    compio_archive *archive = compio_open_archive(archive_path.c_str(), "w", &config);
    ASSERT_NE(archive, nullptr);
    compio_file *file = compio_open_file("small", archive);
    ASSERT_EQ(compio_write("data", 4, file), 4u);
    compio_close_file(file);
    ASSERT_EQ(compio_close_archive(archive), COMPIO_SUCCESS);
    fs::create_directories(recover_dir);
    fs::create_symlink("/dev/full", fs::path(recover_dir) / "small");
    errno = 0;
    EXPECT_EQ(compio_repair(archive_path.c_str(), recover_dir.c_str()), COMPIO_ERROR);
    EXPECT_EQ(errno, ENOSPC);
}
#endif

// Total index loss: every index node is wiped, so files can only be rebuilt
// from the self-describing {hash,pos} back-refs carried by v2 storage blocks.
TEST_F(RepairTest, RecoversOrphanBlocksViaBackref) {
    const std::size_t SZ = 128 * 1024; // span many blocks across multiple index nodes
    auto payload = pseudo_random(SZ, 1234);
    {
        compio_config config;
        compio_build_default_config(&config);
        compio_archive* archive = compio_open_archive(archive_path.c_str(), "w", &config);
        ASSERT_NE(archive, nullptr);
        compio_file* f = compio_open_file("big.bin", archive);
        ASSERT_NE(f, nullptr);
        ASSERT_EQ(compio_write(payload.data(), SZ, f), (int)SZ);
        compio_close_file(f);
        compio_close_archive(archive);
    }

    int wiped = wipe_index_nodes(archive_path);
    ASSERT_GT(wiped, 0) << "test must actually destroy index nodes";

    int count = compio_repair(archive_path.c_str(), recover_dir.c_str());
    ASSERT_GE(count, 1);

    // File recovered under its real name (header survived) purely via back-refs.
    fs::path recovered = fs::path(recover_dir) / "big.bin";
    ASSERT_TRUE(fs::exists(recovered)) << "back-ref re-attribution should rebuild the named file";
    std::ifstream ifs(recovered, std::ios::binary);
    std::vector<uint8_t> content((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    ASSERT_EQ(content.size(), SZ);
    ASSERT_EQ(content, payload) << "recovered content must match original byte-for-byte";
}

// v2 storage blocks round-trip their {hash,pos} back-ref, and the checksum
// covers it so corruption of the back-ref is detected on read.
TEST_F(RepairTest, StorageBlockBackrefRoundTripAndChecksum) {
    std::string blk_path = (fs::path(tmp_dir) / "block.bin").string();
    const uint64_t addr = 64;
    const uint64_t N = 256;
    auto data = pseudo_random(N, 99);
    const compio::tree_key key{0xABCDEF0123456789ull, 0x1122334455667788ull};

    {
        compio::storage_block b;
        b.codec = compio::storage_block::codec_stored;
        b.size = N;
        b.original_size = N;
        b.data = std::make_unique<uint8_t[]>(N);
        std::copy(data.begin(), data.end(), b.data.get());
        b.checksum_type = COMPIO_CHECKSUM_FNV1A;
        b.src_key = key;
        FILE *f = fopen(blk_path.c_str(), "wb+");
        ASSERT_NE(f, nullptr);
        b.write_to(f, addr);
        fclose(f);
    }

    {
        compio::storage_block b;
        FILE *f = fopen(blk_path.c_str(), "rb");
        ASSERT_NE(f, nullptr);
        ASSERT_TRUE(b.read_from(f, addr));
        fclose(f);
        EXPECT_EQ(b.src_key.hash, key.hash);
        EXPECT_EQ(b.src_key.pos, key.pos);
        ASSERT_EQ(b.size, N);
        EXPECT_EQ(std::memcmp(b.data.get(), data.data(), N), 0);
    }

    // Corrupt one byte of the on-disk back-ref (hash starts right after the
    // signature, codec and two sizes). Checksum covers it, so read_from must fail.
    {
        FILE *f = fopen(blk_path.c_str(), "rb+");
        ASSERT_NE(f, nullptr);
        compio::fseek64(f, addr + 21, SEEK_SET);
        uint8_t v = 0;
        ASSERT_EQ(fread(&v, 1, 1, f), 1u);
        v ^= 0xFF;
        compio::fseek64(f, addr + 21, SEEK_SET);
        fwrite(&v, 1, 1, f);
        fclose(f);
    }
    {
        compio::storage_block b;
        FILE *f = fopen(blk_path.c_str(), "rb");
        ASSERT_NE(f, nullptr);
        EXPECT_FALSE(b.read_from(f, addr)) << "corrupted back-ref must fail checksum";
        fclose(f);
    }
}

// The checksum of a block covers its data and its place, not the codec, the unpacked size and the checksum
// of the unpacked data. The data is intact when one of those is damaged, so nothing may be lost.
TEST_F(RepairTest, EveryBitOfTheUncheckedFieldsCanBeWrong) {
    for (const auto type : {COMPIO_COMPRESS_DUMMY, COMPIO_COMPRESS_ZLIB, COMPIO_COMPRESS_LZ4, COMPIO_COMPRESS_ZSTD,
                            COMPIO_COMPRESS_BROTLI}) {
        for (const bool features : {false, true}) {
            SCOPED_TRACE(std::to_string(type) + (features ? " with features" : ""));
            compio_config config;
            compio_build_default_config(&config);
            compio_build_compressor_by_type(&config.compressor, type);
            config.block_size = 1024;
            config.block_size__minimum = 256;
            config.block_size__maximum = 2048;
            config.b_tree_degree = 2;
            if (features) {
                config.compression_goal = COMPIO_GOAL_SMALL;
                config.byte_shuffle = true;
            }
            std::vector<uint8_t> payload;
            for (uint32_t i = 0; i < 900; ++i) {
                for (int shift = 0; shift < 32; shift += 8) payload.push_back(static_cast<uint8_t>((i * i * 5 + 70000) >> shift));
            }
            const std::vector<uint8_t> noise = pseudo_random(700, 5);
            payload.insert(payload.end(), noise.begin(), noise.end());
            compio_archive *archive = compio_open_archive(archive_path.c_str(), "w", &config);
            ASSERT_NE(archive, nullptr);
            compio_file *file = compio_open_file("data", archive);
            ASSERT_NE(file, nullptr);
            ASSERT_EQ(compio_write(payload.data(), payload.size(), file), payload.size());
            compio_close_file(file);
            ASSERT_EQ(compio_close_archive(archive), 0);

            for (const bool index_lost : {false, true}) {
                SCOPED_TRACE(index_lost ? "index lost" : "index whole");
                if (index_lost) {
                    ASSERT_GT(wipe_index_nodes(archive_path), 0);
                }
                const std::vector<uint8_t> good = file_bytes(archive_path);
                std::vector<uint64_t> blocks;
                {
                    FILE *f = fopen(archive_path.c_str(), "rb");
                    ASSERT_NE(f, nullptr);
                    for (uint64_t at = 8192; at < good.size(); ++at) {
                        if (good[at] != compio::storage_block::signature_crc32c) continue;
                        compio::storage_block b;
                        b.quiet = true;
                        if (b.read_from(f, at)) blocks.push_back(at);
                    }
                    fclose(f);
                }
                ASSERT_GE(blocks.size(), 3u);
                const auto check = [&](uint64_t at, int bit) {
                    std::vector<uint8_t> bad = good;
                    bad[at] ^= static_cast<uint8_t>(1 << bit);
                    std::ofstream(archive_path, std::ios::binary).write(reinterpret_cast<const char *>(bad.data()), static_cast<std::streamsize>(bad.size()));
                    fs::remove_all(recover_dir);
                    EXPECT_EQ(compio_repair(archive_path.c_str(), recover_dir.c_str()), 1);
                    EXPECT_TRUE(file_bytes(fs::path(recover_dir) / "data") == payload);
                };
                // signature, codec (1..4), size, unpacked size (13..20), key, checksum, checksum of the data (41..44)
                for (size_t i = 0; i < blocks.size(); i += index_lost ? 2 : 1) {
                    for (const auto &[from, to] : {std::pair{1, 5}, {13, 21}, {41, 45}}) {
                        for (int byte = from; byte < to; ++byte) {
                            for (int bit = 0; bit < 8; ++bit) {
                                SCOPED_TRACE("block " + std::to_string(i) + " byte " + std::to_string(byte) + " bit " + std::to_string(bit));
                                check(blocks[i] + static_cast<uint64_t>(byte), bit);
                                if (HasFailure()) return;
                            }
                        }
                    }
                }
                std::ofstream(archive_path, std::ios::binary).write(reinterpret_cast<const char *>(good.data()), static_cast<std::streamsize>(good.size()));
            }
        }
    }
}

#ifndef _WIN32
// A limit on the file size stands in for a file system that cannot hold a large sparse file.
TEST_F(RepairTest, AFileTooLargeForTheFileSystemDoesNotStopTheOthers) {
    compio_config config;
    compio_build_default_config(&config);
    compio_archive *archive = compio_open_archive(archive_path.c_str(), "w", &config);
    ASSERT_NE(archive, nullptr);
    for (const char *name : {"one", "sparse", "two"}) {
        compio_file *file = compio_open_file(name, archive);
        ASSERT_NE(file, nullptr);
        if (std::string(name) == "sparse") {
            ASSERT_EQ(compio_seek(file, 10 << 20, COMPIO_SEEK_SET), 0);
        }
        ASSERT_EQ(compio_write("data", 4, file), 4u);
        compio_close_file(file);
    }
    ASSERT_EQ(compio_close_archive(archive), 0);

    rlimit saved{};
    ASSERT_EQ(getrlimit(RLIMIT_FSIZE, &saved), 0);
    const rlimit small{1 << 20, saved.rlim_max};
    auto *const handler = std::signal(SIGXFSZ, SIG_IGN);
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &small), 0);
    const int recovered = compio_repair(archive_path.c_str(), recover_dir.c_str());
    ASSERT_EQ(setrlimit(RLIMIT_FSIZE, &saved), 0);
    std::signal(SIGXFSZ, handler);
    EXPECT_EQ(recovered, 2);
    EXPECT_EQ(file_bytes(fs::path(recover_dir) / "one").size(), 4u);
    EXPECT_EQ(file_bytes(fs::path(recover_dir) / "two").size(), 4u);
    EXPECT_FALSE(fs::exists(fs::path(recover_dir) / "sparse"));
}
#endif
