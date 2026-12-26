#include <algorithm>
#include <cerrno>
#include <cinttypes>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <vector>

#include "compio.h"
#include "compio/allocator.hpp"
#include "compio/compio_file.hpp"
#include "compio/compressor_set.hpp"
#include "compio/debug_print.hpp"
#include "compio/file.hpp"
#include "compio/utils.hpp"

namespace fs = std::filesystem;

namespace compio {

namespace {

using file_ptr = std::unique_ptr<FILE, int (*)(FILE *)>;

file_ptr open_stream(const fs::path &path, bool writing) {
#ifdef _WIN32
    return {_wfopen(path.c_str(), writing ? L"wb" : L"rb"), fclose};
#else
    return {fopen(path.c_str(), writing ? "wb" : "rb"), fclose};
#endif
}

// Without a header the degree is unknown; it only bounds the number of keys a node may have.
constexpr uint32_t assumed_degree = 4096;

// A stored block as its own metadata describes it.
struct found_block {
    tree_key key; // the position may be stale: a shift of the file does not rewrite its blocks
    uint64_t size;
    uint64_t stored_size;
    uint32_t codec;
};

// A piece of a file.
struct part {
    uint64_t pos;
    uint64_t addr;
    uint64_t size;
};
using file_parts = std::map<uint64_t, std::vector<part>>; // by file id

// What one index tree says.
struct tree {
    file_parts files;
    std::set<uint64_t> nodes;
    std::set<uint64_t> blocks;
    uint64_t bytes = 0;
    bool complete = true;
};

class salvage {
public:
    salvage(FILE *file, std::string path) : file_(file), path_(std::move(path)) {}

    int run(const fs::path &out_dir);

private:
    void read_header();
    void scan();
    void walk(uint64_t addr, uint64_t shift, tree &t) const;
    void drop_free_space();
    std::vector<tree> detached_trees(const tree &known) const;
    file_parts from_index();
    file_parts from_any_tree();
    static void place(std::vector<part> &known, std::vector<part> &loose, std::optional<uint64_t> file_size);
    bool settle(storage_block &b, std::vector<uint8_t> &plain) const;
    void check_blocks();
    bool codecs_known(const file_parts &files) const;
    fs::path create(const fs::path &out_dir, uint64_t id, file_ptr &out);
    bool write(const std::vector<part> &parts, FILE *out) const;

    FILE *file_;
    std::string path_;
    uint64_t file_size_ = 0;
    header header_;
    bool has_header_ = false;
    uint32_t degree_ = assumed_degree;
    compressor_set compressors_;
    std::map<uint64_t, found_block> blocks_;
    std::map<uint64_t, index_node> nodes_;
    uint64_t largest_block_ = 0; // that the index names
    std::map<uint64_t, std::string> names_;
    std::map<uint64_t, uint64_t> sizes_; // of files, empty if the current files table is lost
    std::set<std::string> used_names_;
};

void salvage::read_header() {
    header slots[2];
    bool whole[2];
    for (int i = 0; i < 2; ++i) whole[i] = slots[i].load_and_validate(file_, i * slots[i].disk_size(), true);
    // The fields are set once the slot itself is valid, even if the files table it refers to is not.
    const int newest = slots[1].sequence_id > slots[0].sequence_id ? 1 : 0;
    if (slots[newest].sequence_id == 0) {
        WARNING_PRINT("warning: no valid header; file names are lost\n");
        return;
    }
    has_header_ = true;
    degree_ = slots[newest].b_tree_degree;
    const int table = whole[newest] ? newest : 1 - newest;
    if (whole[table]) {
        for (const auto &file : slots[table].ftable.files) {
            names_.emplace(file.file_id, file.name);
            if (table == newest) sizes_.emplace(file.file_id, file.size);
        }
    }
    header_ = std::move(slots[newest]);
}

void salvage::scan() {
    constexpr size_t window = 1 << 20;
    std::vector<uint8_t> buffer(window);
    uint64_t start = 0;
    size_t filled = 0;
    for (uint64_t at = header_.reserved_size(); at < file_size_; ++at) {
        if (at < start || at >= start + filled) {
            start = at;
            filled = fseek64(file_, static_cast<int64_t>(at), SEEK_SET) == 0 ? fread(buffer.data(), 1, window, file_) : 0;
            clearerr(file_);
            // An unreadable stretch is skipped, what follows may be intact.
            if (filled == 0) {
                at += 4095;
                continue;
            }
        }
        const uint8_t signature = buffer[at - start];
        if (signature == index_node::signature) {
            index_node node(static_cast<int>(degree_));
            node.quiet = true;
            if (node.read_from(file_, at)) {
                // Nothing inside of a node is a block, though its bytes can look like one.
                const uint64_t used = INDEX_NODE_METASIZE + node.num_keys * (sizeof(tree_key) + sizeof(tree_val)) +
                                      (node.is_leaf ? 0 : (node.num_keys + uint64_t{1}) * 2 * sizeof(uint64_t));
                nodes_.emplace(at, std::move(node));
                at += used - 1;
            }
        } else if (signature == storage_block::signature || signature == storage_block::signature_crc32c) {
            storage_block b;
            b.quiet = b.any_meta = true;
            if (b.read_from(file_, at)) {
                const uint64_t stored_size = STORAGE_BLOCK_METASIZE + b.size;
                blocks_.emplace(at, found_block{b.src_key, b.original_size, stored_size, b.codec});
                // Its data may be an archive itself, whose blocks must not be mistaken for ones of this archive.
                at += stored_size - 1;
            }
        }
    }
}

// The checksum of a block does not cover its codec and its unpacked size. Finds the ones that give the
// data the block was made of, sets them and leaves the data in plain.
bool salvage::settle(storage_block &b, std::vector<uint8_t> &plain) const {
    static thread_local std::vector<uint8_t> packed; // still rearranged, if the codec says so
    const auto decompress = [&](uint32_t type, uint64_t room) {
        const compio_compressor *compressor = room == 0 || room > storage_block::max_size ? nullptr : compressors_.find(type);
        if (!compressor) return false;
        packed.resize(static_cast<size_t>(room));
        uint64_t size = room;
        if (compressor->decompress(compressor, packed.data(), &size, b.data.get(), b.size) != 0 || size == 0 || size > room) return false;
        packed.resize(static_cast<size_t>(size));
        return true;
    };
    const auto restore = [&](unsigned width) {
        plain.resize(packed.size());
        byte_shuffle::undo(packed.data(), packed.size(), width, plain.data());
    };
    const auto matches = [&](uint32_t type, unsigned width) {
        if (width != 0) restore(width);
        const std::vector<uint8_t> &data = width != 0 ? plain : packed;
        if (storage_block::compute_data_checksum(b.checksum_type, data.data(), data.size()) != b.data_checksum) return false;
        b.codec = storage_block::make_codec(type, width);
        b.original_size = data.size();
        if (width == 0) plain.swap(packed);
        return true;
    };
    const uint32_t type = storage_block::compression_type(b.codec);
    const unsigned width = storage_block::shuffle_width(b.codec);
    const bool known = compressors_.knows(b.codec);
    if (known && decompress(type, b.original_size) && matches(type, width)) return true;
    // A stored block has no checksum of unpacked data.
    if (b.data_checksum == 0 && (b.codec == storage_block::codec_stored || b.original_size == b.size)) {
        plain.assign(b.data.get(), b.data.get() + b.size);
        b.codec = storage_block::codec_stored;
        b.original_size = b.size;
        return true;
    }
    for (const uint64_t room : {std::max<uint64_t>(largest_block_, 1 << 16), uint64_t{1} << 22}) {
        for (const uint32_t other : {COMPIO_COMPRESS_DUMMY, COMPIO_COMPRESS_ZLIB, COMPIO_COMPRESS_LZ4, COMPIO_COMPRESS_ZSTD,
                                     COMPIO_COMPRESS_BROTLI}) {
            if (!decompress(other, room)) continue;
            if (matches(other, 0)) return true;
            if (other == COMPIO_COMPRESS_DUMMY) continue; // nothing to gain from rearranging
            for (unsigned w = byte_shuffle::min_width; w <= byte_shuffle::max_width; ++w) {
                if (matches(other, w)) return true;
            }
        }
    }
    // The checksum of the packed bytes is right, so if they give as much as the block says they should,
    // only the checksum of the data is damaged.
    if (!known || !decompress(type, b.original_size) || packed.size() != b.original_size) return false;
    if (width != 0) restore(width);
    else plain.swap(packed);
    return true;
}

// Corrects the blocks that the index contradicts, or does not know, before they are put in order.
void salvage::check_blocks() {
    std::map<uint64_t, std::set<uint64_t>> named; // sizes by address
    for (const auto &[addr, node] : nodes_) {
        for (const tree_val &val : node.values) {
            named[val.addr].insert(val.size);
            if (blocks_.count(val.addr) != 0) largest_block_ = std::max(largest_block_, val.size);
        }
    }
    std::vector<uint8_t> plain;
    for (auto it = blocks_.begin(); it != blocks_.end();) {
        found_block &block = it->second;
        const auto sizes = named.find(it->first);
        const bool known = block.codec == storage_block::codec_stored || compressors_.knows(block.codec);
        const bool agreed = sizes != named.end() && sizes->second.count(block.size) != 0;
        const bool consistent = block.codec == storage_block::codec_stored
                                    ? block.size == block.stored_size - STORAGE_BLOCK_METASIZE
                                    : known && agreed;
        storage_block b;
        b.quiet = b.any_meta = true;
        if (consistent || !b.read_from(file_, it->first)) {
            ++it;
        } else if (settle(b, plain)) {
            block.codec = b.codec;
            block.size = b.original_size;
            ++it;
        } else if (!known) {
            ++it; // of an external compressor
        } else if (sizes != named.end()) {
            block.size = *sizes->second.rbegin(); // lost, but it leaves a hole of the right size
            ++it;
        } else {
            it = blocks_.erase(it); // its size would only misplace what follows
        }
    }
}

// Collects the entries below a node. The shift is what its ancestors still have to add to its keys.
void salvage::walk(uint64_t addr, uint64_t shift, tree &t) const {
    const auto found = nodes_.find(addr);
    if (found == nodes_.end() || !t.nodes.insert(addr).second) {
        t.complete = false;
        return;
    }
    const index_node &node = found->second;
    for (size_t i = 0; i <= node.num_keys; ++i) {
        if (!node.is_leaf) walk(node.children[i], shift + static_cast<uint64_t>(node.key_additions[i]), t);
        if (i == node.num_keys) break;
        const tree_val &val = node.values[i];
        const auto block = blocks_.find(val.addr);
        if (block == blocks_.end() || block->second.size != val.size) {
            t.complete = false;
            continue;
        }
        t.blocks.insert(val.addr);
        t.bytes += val.size;
        t.files[node.keys[i].hash].push_back({node.keys[i].pos + shift, val.addr, val.size});
    }
}

// Forgets the old copies in the free space, which look like live blocks and nodes.
void salvage::drop_free_space() {
    const uint64_t size = header_.allocator_state_size;
    if (!has_header_ || size == 0 || size > file_size_ || header_.allocator_state_offset > file_size_ - size) return;
    std::vector<uint8_t> state(static_cast<size_t>(size));
    free_blocks_manager free_space(&header_.file_size);
    if (fseek64(file_, static_cast<int64_t>(header_.allocator_state_offset), SEEK_SET) != 0 ||
        fread(state.data(), 1, state.size(), file_) != state.size() ||
        !free_space.deserialize(state.data(), static_cast<uint32_t>(size))) {
        clearerr(file_);
        return;
    }
    const auto drop = [&](auto &found) {
        for (auto it = found.begin(); it != found.end();) {
            it = it->first >= header_.file_size || free_space.is_free(it->first) ? found.erase(it) : std::next(it);
        }
    };
    drop(blocks_);
    drop(nodes_);
}

// The trees whose roots nothing refers to, without what is known already.
std::vector<tree> salvage::detached_trees(const tree &known) const {
    std::set<uint64_t> children;
    for (const auto &[addr, node] : nodes_) {
        if (known.nodes.count(addr) == 0) children.insert(node.children.begin(), node.children.end());
    }
    std::vector<tree> trees;
    for (const auto &[addr, node] : nodes_) {
        if (known.nodes.count(addr) != 0 || children.count(addr) != 0) continue;
        walk(addr, 0, trees.emplace_back());
    }
    return trees;
}

file_parts salvage::from_index() {
    tree known;
    walk(header_.index_root, 0, known);
    if (known.complete) return std::move(known.files);

    WARNING_PRINT("warning: the index is damaged, using what the blocks say about themselves\n");
    file_parts loose;
    std::set<uint64_t> claimed = known.blocks;
    for (const tree &t : detached_trees(known)) {
        for (const auto &[id, parts] : t.files) {
            for (const part &p : parts) {
                if (known.blocks.count(p.addr) != 0) continue;
                loose[id].push_back(p);
                claimed.insert(p.addr);
            }
        }
    }
    for (const auto &[addr, block] : blocks_) {
        if (claimed.count(addr) == 0) loose[block.key.hash].push_back({block.key.pos, addr, block.size});
    }

    for (auto &[id, parts] : loose) {
        const auto size = sizes_.find(id);
        place(known.files[id], parts, size == sizes_.end() ? std::nullopt : std::optional(size->second));
    }
    return std::move(known.files);
}

// Without a header nothing tells the current tree from older ones: the largest whole one comes first.
file_parts salvage::from_any_tree() {
    std::vector<tree> trees = detached_trees({});
    std::stable_sort(trees.begin(), trees.end(), [](const tree &a, const tree &b) {
        return a.complete != b.complete ? a.complete : a.bytes > b.bytes;
    });
    file_parts files;
    std::set<uint64_t> claimed;
    for (tree &t : trees) {
        claimed.insert(t.blocks.begin(), t.blocks.end());
        for (auto &[id, parts] : t.files) {
            if (t.complete) files.try_emplace(id, std::move(parts));
        }
    }
    file_parts loose;
    for (const tree &t : trees) {
        if (t.complete) continue;
        for (const auto &[id, parts] : t.files) {
            if (files.count(id) == 0) loose[id].insert(loose[id].end(), parts.begin(), parts.end());
        }
    }
    for (const auto &[addr, block] : blocks_) {
        if (claimed.count(addr) == 0 && files.count(block.key.hash) == 0) {
            loose[block.key.hash].push_back({block.key.pos, addr, block.size});
        }
    }
    for (auto &[id, parts] : loose) place(files[id], parts, std::nullopt);
    return files;
}

// Fits pieces with unreliable positions between those with known ones. The blocks of a file follow
// one another without gaps and shifts keep their order, so pieces that do not fit where they claim
// to be are laid out one after another.
void salvage::place(std::vector<part> &known, std::vector<part> &loose, std::optional<uint64_t> file_size) {
    const auto by_pos = [](const part &a, const part &b) { return a.pos < b.pos; };
    std::stable_sort(known.begin(), known.end(), by_pos);
    std::stable_sort(loose.begin(), loose.end(), by_pos);

    struct gap {
        uint64_t begin, end;
    };
    std::vector<gap> gaps;
    uint64_t end = 0;
    for (const part &p : known) {
        if (p.pos > end) gaps.push_back({end, p.pos});
        end = std::max(end, p.pos + p.size);
    }
    const uint64_t limit = file_size.value_or(UINT64_MAX);
    if (end < limit) gaps.push_back({end, limit});

    // An unknown file size leaves nothing to check a leading or an inner hole against.
    bool fits = file_size.has_value() || !known.empty();
    size_t in = 0;
    uint64_t used = 0;
    for (const part &p : loose) {
        while (in < gaps.size() && p.pos >= gaps[in].end) ++in;
        fits = fits && in < gaps.size() && p.pos >= std::max(gaps[in].begin, used) && p.size <= gaps[in].end - p.pos;
        if (!fits) break;
        used = p.pos + p.size;
    }
    if (!fits) {
        std::vector<part> placed;
        in = 0;
        for (part p : loose) {
            while (in < gaps.size() && p.size > gaps[in].end - gaps[in].begin) ++in;
            if (in == gaps.size()) break;
            p.pos = gaps[in].begin;
            gaps[in].begin += p.size;
            placed.push_back(p);
        }
        loose = std::move(placed);
    }
    known.insert(known.end(), loose.begin(), loose.end());
    std::sort(known.begin(), known.end(), by_pos);
}

bool salvage::codecs_known(const file_parts &files) const {
    for (const auto &[id, parts] : files) {
        for (const part &p : parts) {
            const uint32_t codec = blocks_.at(p.addr).codec;
            if (codec != storage_block::codec_stored && !compressors_.knows(codec)) {
                WARNING_PRINT("error: block at %" PRIu64 " uses codec %u, which is not built in\n", p.addr, codec);
                return false;
            }
        }
    }
    return true;
}

// Opens the output file. Only the last component of a name is used, so that nothing is written
// outside of the directory; names that become equal by that get the file id appended.
fs::path salvage::create(const fs::path &out_dir, uint64_t id, file_ptr &out) {
    const std::string fallback = "file_" + std::to_string(id);
    std::string name = fallback;
    if (const auto known = names_.find(id); known != names_.end()) {
        const std::string last = fs::path(known->second).filename().string();
        if (!last.empty() && last != "." && last != "..") name = last;
    }
    // Some file systems do not tell cases apart. The archive and its journal may be in the same directory.
    const auto claim = [&](std::string candidate) {
        for (const std::string &own : {path_, path_ + ".wal"}) {
            std::error_code ec;
            if (fs::equivalent(out_dir / candidate, own, ec) && !ec) return false;
        }
        std::transform(candidate.begin(), candidate.end(), candidate.begin(),
                       [](char c) { return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c; });
        return used_names_.insert(candidate).second;
    };
    while (!claim(name)) name += "_" + std::to_string(id);

    fs::path path = out_dir / name;
    out = open_stream(path, true);
    if (!out && name != fallback && claim(fallback)) {
        // The archive may come from a system with other rules for names.
        path = out_dir / fallback;
        out = open_stream(path, true);
    }
    return path;
}

bool salvage::write(const std::vector<part> &parts, FILE *out) const {
    std::vector<uint8_t> unpacked;
    for (const part &p : parts) {
        storage_block b;
        b.any_meta = true;
        if (!b.read_from(file_, p.addr)) continue;
        const uint8_t *data = b.data.get();
        const found_block &checked = blocks_.at(p.addr);
        b.codec = checked.codec;
        b.original_size = checked.size;
        if (b.is_compressed()) {
            if (!settle(b, unpacked) || unpacked.size() != p.size) {
                WARNING_PRINT("warning: decompression failed for block at %" PRIu64 "\n", p.addr);
                continue;
            }
            data = unpacked.data();
        }
        errno = 0;
        if (fseek64(out, static_cast<int64_t>(p.pos), SEEK_SET) != 0 || fwrite(data, 1, p.size, out) != p.size) {
            if (errno == 0) errno = EIO;
            return false;
        }
    }
    return true;
}

int salvage::run(const fs::path &out_dir) {
    if (fseek64(file_, 0, SEEK_END) != 0) return COMPIO_ERROR;
    const int64_t end = ftell64(file_);
    if (end < static_cast<int64_t>(header::slot_bytes)) {
        WARNING_PRINT("error: file too small to contain header\n");
        return COMPIO_ERROR;
    }
    file_size_ = static_cast<uint64_t>(end);

    read_header();
    scan();
    drop_free_space();
    check_blocks();
    file_parts files = has_header_ ? from_index() : from_any_tree();
    if (!codecs_known(files)) return COMPIO_ERROR;

    for (const auto &[id, size] : sizes_) {
        if (size == 0) files.try_emplace(id);
    }

    int recovered = 0;
    for (auto &[id, parts] : files) {
        const auto size = sizes_.find(id);
        if (parts.empty() && (size == sizes_.end() || size->second != 0)) continue;
        std::sort(parts.begin(), parts.end(), [](const part &a, const part &b) { return a.pos < b.pos; });

        file_ptr out(nullptr, fclose);
        const fs::path path = create(out_dir, id, out);
        if (!out) {
            const int error = errno;
            WARNING_PRINT("error: failed to create output file: %s (errno=%d)\n", path.string().c_str(), error);
            errno = error;
            return COMPIO_ERROR;
        }
        errno = 0;
        const bool written = write(parts, out.get()) && fflush(out.get()) == 0;
        const int error = errno;
        // A sparse file may be larger than this file system can hold; the others still fit.
        if (!written && (error == EFBIG || error == EINVAL)) {
            WARNING_PRINT("error: %s is too large for the file system\n", path.string().c_str());
            out.reset();
            std::error_code ignored;
            fs::remove(path, ignored);
            continue;
        }
        if (fclose(out.release()) != 0 || !written) {
            if (!written) errno = error;
            WARNING_PRINT("error: failed to write %s (errno=%d)\n", path.string().c_str(), errno);
            return COMPIO_ERROR;
        }
        // Lost blocks at the end leave a hole like those in the middle.
        std::error_code ec;
        if (size != sizes_.end() && fs::file_size(path, ec) != size->second) fs::resize_file(path, size->second, ec);
        if (ec) {
            errno = ec.value();
            return COMPIO_ERROR;
        }
        ++recovered;
    }
    return recovered;
}

} // namespace

} // namespace compio

int compio_repair(const char *path, const char *output_dir) {
    if (!path || !output_dir) {
        WARNING_PRINT("error: a path is null\n");
        errno = EINVAL;
        return COMPIO_ERROR;
    }
    // No C++ exception may leave the C API.
    try {
        std::error_code ec;
        const fs::path out_dir(output_dir);
        fs::create_directories(out_dir, ec);
        if (!fs::is_directory(out_dir, ec)) {
            WARNING_PRINT("error: failed to create output directory: %s\n", output_dir);
            errno = ec ? ec.value() : ENOTDIR;
            return COMPIO_ERROR;
        }
        const auto file = compio::open_stream(path, false);
        if (!file) {
            WARNING_PRINT("error: failed to open file: %s (errno=%d)\n", path, errno);
            return COMPIO_ERROR;
        }
        if (!compio::lock_file(file.get(), false)) {
            WARNING_PRINT("error: the archive is open for writing: %s\n", path);
            return COMPIO_ERROR;
        }
        return compio::salvage(file.get(), path).run(out_dir);
    } catch (const std::bad_alloc &) {
        errno = ENOMEM;
    } catch (const std::exception &e) {
        WARNING_PRINT("error: exception during repair: %s\n", e.what());
        UNUSED(e);
        errno = EIO;
    }
    return COMPIO_ERROR;
}
