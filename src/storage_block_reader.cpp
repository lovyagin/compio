#define __STDC_FORMAT_MACROS
#include "compio/storage_block_reader.hpp"
#include "compio/file.hpp"
#include "compio/utils.hpp"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstring>
#include <mutex>
#include <cinttypes>
#include <memory>
#include <vector>

#include "compio/debug_print.hpp"

namespace compio {

static thread_local bool tl_maintenance_mode = false;

#ifdef COMPIO_BENCHMARK_BLOCKS_COUNTER
long long bm_n_blocks = 0;
#endif

#ifdef COMPIO_BENCHMARK_COMPRESSION_BYTES
std::atomic<long long> bm_n_compressed_bytes{0};
std::atomic<long long> bm_n_decompressed_bytes{0};
#endif

block::block(context_t &context, const tree_key &key, uint64_t addr)
    : context(context),
      _key(key),
      _addr(addr),
      _c_size(0),
      _data(nullptr),
      _size(0),
      _is_modified(false),
      _is_removed(false),
      _is_valid(true) {

    storage_block b;
    {
        std::unique_lock<std::mutex> lock;
        if (context.io_mutex)
            lock = std::unique_lock<std::mutex>(*context.io_mutex);
        if (!b.read_from(context.file, addr)) {
            WARNING_PRINT("warning: failed to read storage block at addr %" PRIu64 "\n", addr);
            _is_valid = false;
            return;
        }
    }
    load(b);
}

block::block(context_t &context, const tree_key &key, uint64_t addr, storage_block &stored)
    : context(context),
      _key(key),
      _addr(addr),
      _c_size(0),
      _data(nullptr),
      _size(0),
      _is_modified(false),
      _is_removed(false),
      _is_valid(true) {
    load(stored);
}

void block::load(storage_block &b) {
    // Only the hash (file identity) is checked: pos legitimately drifts when
    // add_to_range/shift moves keys without rewriting on-disk blocks, so a pos
    // mismatch is expected. A hash mismatch means the index points at a block
    // of a different file: genuine corruption, reject it.
    // A shared block names the owner that wrote it, which need not be this one.
    if (b.src_key.hash != _key.hash && !context.allocator->sharing().possible()) {
        WARNING_PRINT("warning: storage block at addr %" PRIu64 " hash mismatch: "
                      "index {%" PRIu64 ",%" PRIu64 "} != block {%" PRIu64 ",%" PRIu64 "}\n",
                      _addr, _key.hash, _key.pos, b.src_key.hash, b.src_key.pos);
        _is_valid = false;
        return;
    }

    _codec = b.codec;
    _c_size = b.size;
    _size = b.original_size;

    // A dummy payload is the plain data, which the block checksum has just verified.
    if (b.is_compressed() && !(b.codec == COMPIO_COMPRESS_DUMMY && b.size == b.original_size)) {
        if (!context.compressors->knows(b.codec)) {
            WARNING_PRINT("warning: no compressor registered for codec %u of the block at addr %" PRIu64 "\n",
                          b.codec, _addr);
            _is_valid = false;
            return;
        }
        _data.reset(new uint8_t[_size]);
        if (!context.compressors->decode(b, _data.get())) {
            WARNING_PRINT("warning: block at addr %" PRIu64 " does not decompress to %" PRIu64 " bytes\n", _addr,
                          b.original_size);
            _is_valid = false;
            return;
        }
        if (storage_block::compute_data_checksum(b.checksum_type, _data.get(), _size) != b.data_checksum) {
            WARNING_PRINT("warning: decompressed data of the block at addr %" PRIu64 " fails its checksum\n", _addr);
            errno = EIO;
            _is_valid = false;
            return;
        }
#ifdef COMPIO_BENCHMARK_COMPRESSION_BYTES
        bm_n_decompressed_bytes += _size;
#endif
    } else {
        _data = std::move(b.data);
    }
    _capacity = _size;
}

block::block(context_t &context, const tree_key &key, uint64_t size, bool unused)
    : context(context),
      _key(key),
      _addr(0),
      _c_size(0),
      _data(new uint8_t[size]),  // every caller fills the whole block
      _size(size),
      _capacity(size),
      _is_modified(true),
      _is_removed(false),
      _is_valid(true) {
    context.mark_dirty(this);
    UNUSED(unused);
}

bool block::write_back() {
    if (!_is_valid) {
        errno = EIO;
        return false;
    }
    if (!needs_write_back()) return true;
    const uint64_t content = context.deduplicate ? this->content() : 0;
    if (context.deduplicate && share_duplicate(content)) return true;
    storage_block packed;
    pack_as_planned(packed);
    if (!store(packed)) return false;
    if (context.deduplicate) offer(content);
    return true;
}

void block::pack_as_planned(storage_block &packed) const {
    const tree_key key = this->key();
    const auto how = context.chooser ? context.chooser->next(key.hash) : codec_chooser::plan{};
    const auto result = pack(packed, key, how);
    if (context.chooser) context.chooser->learn(key.hash, how, result);
}

bool block::share_duplicate(uint64_t content) {
    // Only what this block could be packed to by itself, so that a recompression leaves no other codec.
    const auto suits = [this](uint32_t codec) {
        return codec == storage_block::codec_stored ||
               (context.chooser ? context.chooser->produces(codec)
                                : codec == static_cast<uint32_t>(context.compressors->active()->compression_type));
    };
    const auto found = context.allocator->sharing().pin(content, _size, suits, _addr);
    if (!found) return false;
    context.allocator->allow_shared_blocks();
    const block twin(context, key(), found->addr);
    if (!twin.is_valid() || twin._size != _size || std::memcmp(twin._data.get(), _data.get(), _size) != 0) {
        context.allocator->deallocate(found->addr, found->c_size + STORAGE_BLOCK_METASIZE, false);
        return false;
    }
    return index_at(found->addr, found->c_size, found->codec);
}

void block::offer(uint64_t content) const {
    context.allocator->sharing().remember(content, {_addr, _c_size, _size, _codec});
}

codec_chooser::outcome block::pack(storage_block &b, const tree_key &key, codec_chooser::plan how) const {
    if (context.chooser) {
        b = storage_block();
        b.original_size = _size;
        b.checksum_type = context.checksum_type;
        b.src_key = key;
        const auto result = context.chooser->pack(how, _data.get(), _size, b);
        if (b.is_compressed()) b.data_checksum = storage_block::compute_data_checksum(b.checksum_type, _data.get(), _size);
        return result;
    }
    const compio_compressor *compressor = context.compressors->active();
    b = storage_block(compressor->get_bufsize(compressor, _size));
    b.original_size = _size;
    b.checksum_type = context.checksum_type;
    b.src_key = key;

    int ret = compressor->compress(compressor, b.data.get(), &b.size, _data.get(), _size);
    if (ret != 0 || b.size > _size) {
        if (ret != 0) {
            WARNING_PRINT("warning: compressor->compress returned %d\n", ret);
        }

        b.codec = storage_block::codec_stored;
        b.data.reset(new uint8_t[_size]);
        std::memcpy(b.data.get(), _data.get(), _size);
        b.size = _size;
    } else {
        b.codec = static_cast<uint32_t>(compressor->compression_type);
        b.data_checksum = storage_block::compute_data_checksum(b.checksum_type, _data.get(), _size);
    }
    return {};
}

uint64_t block::place(const storage_block &b) {
#ifdef COMPIO_BENCHMARK_COMPRESSION_BYTES
    if (b.codec != storage_block::codec_stored) bm_n_compressed_bytes += _size;
#endif
    const uint64_t addr = context.allocator->allocate(STORAGE_BLOCK_METASIZE + b.size);
    if (addr == UINT64_MAX && !errno) errno = ENOSPC;
    if (addr != UINT64_MAX && storage_block::shuffle_width(b.codec) != 0) {
        context.allocator->require_feature(COMPIO_INCOMPAT_SHUFFLED_BLOCKS);
    }
    return addr;
}

bool block::store(storage_block &b) {
    const uint64_t new_addr = place(b);
    if (new_addr == UINT64_MAX) return false;

    bool written;
    if (context.io_mutex) {
        std::lock_guard<std::mutex> lock(*context.io_mutex);
        written = b.write_to(context.file, new_addr);
    } else {
        written = b.write_to(context.file, new_addr);
    }
    if (!written) {
        const int error = errno ? errno : EIO;
        context.allocator->deallocate(new_addr, STORAGE_BLOCK_METASIZE + b.size, false);
        errno = error;
        return false;
    }
    return index_at(new_addr, b.size, b.codec);
}

bool block::index_at(uint64_t new_addr, uint64_t c_size, uint32_t codec) {
    const tree_key key = this->key();
    const bool updated = tl_maintenance_mode
        ? context.index->_update_impl(key, {new_addr, _size})
        : context.index->update(key, {new_addr, _size});
    if (!updated) {
        const int error = errno ? errno : EIO;
        context.allocator->deallocate(new_addr, STORAGE_BLOCK_METASIZE + c_size, false);
        errno = error;
        return false;
    }
    // Preserve the old allocation until the replacement is written and indexed.
    if (_addr != 0) {
        context.allocator->deallocate(_addr, _c_size + STORAGE_BLOCK_METASIZE, false);
    }

    {
        std::lock_guard<std::mutex> lock(context.temp_index_mutex);
        if (context.temp_index_refcount > 0) {
            // save allocated address to temporary_index
            context.temporary_index[key] = new_addr;
        }
    }

    _addr = new_addr;
    _c_size = c_size;
    _codec = codec;
    _is_modified = false;
    context.clear_dirty(this);
    return true;
}

const uint8_t *block::data() const { return _data.get(); }

uint8_t *block::data() {
    set_modified();
    return _data.get();
}

bool block::is_valid() const { return _is_valid; }

void block::shrink(uint64_t new_size) {
    assert(new_size < _size);
    set_modified();
    _size = new_size;
    // Range operations need the new logical size before write-back.
    if (!context.index->update(key(), {_addr, new_size})) context.index->set_damaged("resize");
}

void block::grow(uint64_t new_size) {
    assert(new_size > _size);

    if (new_size > _capacity) {
        const uint64_t capacity = std::max(new_size, 2 * _capacity);
        std::unique_ptr<uint8_t[]> new_data(new uint8_t[capacity]);
        std::copy_n(_data.get(), _size, new_data.get());
        _data = std::move(new_data);
        _capacity = capacity;
    }

    set_modified();
    _size = new_size;
    if (!context.index->update(key(), {_addr, new_size})) context.index->set_damaged("resize");
}

void block::remove() {
    _is_removed = true;
    context.clear_dirty(this);
}

void block::set_key(const tree_key &new_key) {
    // A cached block's key lives in the cache, which would overwrite this one.
    assert(!_handle);
    if (key() != new_key) {
        set_modified();
        _key = new_key;
    }
}

tree_key block::key() const { return context.cache ? context.cache->live_key(_handle, _key) : _key; }

// The hash never changes and is read without the cache lock to pick the shard,
// so only the position is written here.
void block::placed(const tree_key &key, block_cache::handle h) {
    assert(key.hash == _key.hash);
    _key.pos = key.pos;
    _handle = h;
}

uint64_t block::size() const { return _size; }

uint64_t block::addr() const { return _addr; }

uint64_t block::c_size() const { return _c_size; }

storage_block_reader::storage_block_reader(FILE *file, block_allocator *allocator, btree *index,
                                           compressor_set *compressors, int max_size,
                                           std::mutex *io_mutex,
                                           compio_checksum_type checksum_type,
                                           compio_compression_goal goal, unsigned compression_threads, bool byte_shuffle)
    : context{file, allocator, index, compressors, io_mutex, checksum_type},
      cache(max_size, shard_by_hash{},
            [this](const std::shared_ptr<block> &b) { return prepare_eviction(b); },
            [](const tree_key &key, std::shared_ptr<block> &b, block_cache::handle h) { b->placed(key, h); }),
      coders(compression_threads),
      max_blocks(max_size > 0 ? static_cast<size_t>(max_size) : 0) {
    context.cache = &cache;
    set_goal(goal, byte_shuffle);
}

void storage_block_reader::set_goal(compio_compression_goal goal, bool byte_shuffle) {
    context.chooser = goal == COMPIO_GOAL_NONE ? nullptr : std::make_unique<codec_chooser>(goal, byte_shuffle);
}

std::shared_ptr<block> storage_block_reader::read_block(uint64_t addr, tree_key key) {
    DEBUG_PRINT("[SBR][read_block]: addr=%" PRIu64 ", key.hash=%" PRIu64 ", key.pos=%" PRIu64 "\n", addr, key.hash,
                key.pos);
#if !defined(NDEBUG) && defined(COMPIO_DEBUG_PRINT)
    {
        auto keys = cache.debug_keys();
        DEBUG_PRINT("[SBR][CACHE]: cache contents (%zu entries):\n", keys.size());
        for (const auto &k : keys) {
            DEBUG_PRINT("\t{%lu, %lu}\n", k.hash, k.pos);
        }
    }
#endif

    auto b_cached = cache.get(key);
    if (b_cached.has_value()) {
        DEBUG_PRINT("[SBR][read_block]: cache hit\n");
        return b_cached.value();
    }
    DEBUG_PRINT("[SBR][read_block]: cache miss\n");
    
    if (context.temp_index_refcount.load(std::memory_order_acquire) > 0) {
        // Only lock if temporary index is active (double-checked optimization)
        std::lock_guard<std::mutex> lock(context.temp_index_mutex);
        // check in temporary index first
        auto it = context.temporary_index.find(key);
        if (it != context.temporary_index.end()) {
            addr = it->second;
            DEBUG_PRINT("[SBR][read_block]: getting addr from temporary_index: addr=%" PRIu64 "\n", (uint64_t)addr);
        }
    }
    
    if (addr == 0) {
        // If addr is 0 and not in cache, it might have been evicted and flushed by another thread.
        // Re-query index to get the authoritative address.
        auto val = context.index->get(key);
        if (val.has_value()) {
            addr = val.value().addr;
             DEBUG_PRINT("[SBR][read_block]: re-queried index for stale addr=0, got addr=%" PRIu64 "\n", addr);
        }
    }

    auto b = std::make_shared<block>(context, key, addr);
    if (!b->is_valid()) {
        return nullptr;
    }
    cache.put(key, b);
    return b;
}

bool storage_block_reader::decodes_in_parallel() const {
    const uint32_t active = context.compressors->active()->compression_type;
    return coders.threads() > 1 &&
           (context.chooser || (active != COMPIO_COMPRESS_DUMMY && active < COMPIO_COMPRESS_CUSTOM));
}

// Time to decompress a block, in bytes of LZ4 output: LZ4 decompresses several
// times faster than zstd, and zstd faster than zlib and brotli.
static uint64_t decode_cost(uint32_t codec, uint64_t size) {
    // Shuffling back takes about as long as LZ4.
    if (storage_block::shuffle_width(codec) != 0) return size + decode_cost(storage_block::compression_type(codec), size);
    switch (codec) {
    case storage_block::codec_stored:
    case COMPIO_COMPRESS_DUMMY: return 0;
    case COMPIO_COMPRESS_LZ4: return size;
    case COMPIO_COMPRESS_ZSTD: return 4 * size;
    default: return 8 * size;
    }
}

// Below this a window decompresses faster on one thread than waking the workers
// takes, and a block below the second costs less to decompress than to hand over.
static constexpr uint64_t min_parallel_decode_cost = 128 * 1024;
static constexpr uint64_t min_parallel_block_cost = 8 * 1024;

std::shared_ptr<block> storage_block_reader::read_block_ahead(tree_key key, tree_val val, const tree_key *next_keys,
                                                            const tree_val *next_vals, size_t count,
                                                            uint64_t until_pos, size_t max_window,
                                                            uint64_t index_version) {
    const uint64_t addr = val.addr;
    if (auto cached = cache.get(key)) return *cached;
    // A block that was never stored has no place in the file to read along from.
    if (addr == 0) return read_block(addr, key);
    // The blocks that follow this one in the file. The index gives their original sizes,
    // which bound the stored ones, so a block further away than that is not adjacent.
    // More blocks would push out the ones read ahead before they are read.
    count = std::min(count, max_blocks / 2);
    // Each worker gets a share of the window to decompress. The blocks of a file
    // are mostly stored with the codec now in use, so that one decides.
    if (decodes_in_parallel()) max_window *= std::min(coders.threads(), 8u);
    uint64_t window = STORAGE_BLOCK_METASIZE + val.size;
    uint64_t prev = addr;
    uint64_t prev_size = val.size;
    size_t ahead = 0;
    for (; ahead < count; ++ahead) {
        const tree_key &k = next_keys[ahead];
        const tree_val &v = next_vals[ahead];
        if (k.hash != key.hash || k.pos >= until_pos || !stored_next_to(prev, prev_size, v.addr)) break;
        const uint64_t end = v.addr - addr + STORAGE_BLOCK_METASIZE + v.size;
        if (end > max_window) break;
        window = end;
        prev = v.addr;
        prev_size = v.size;
    }
    if (ahead == 0) return read_block(addr, key);

    bool temporary = false;
    if (context.temp_index_refcount.load(std::memory_order_acquire) > 0) {
        std::lock_guard<std::mutex> lock(context.temp_index_mutex);
        temporary = !context.temporary_index.empty();
    }
    // A temporary address would have to be looked up for every block of the window.
    if (temporary) return read_block(addr, key);

    thread_local std::vector<uint8_t> bytes;
    bytes.resize(window);
    size_t got;
    {
        std::unique_lock<std::mutex> lock;
        if (context.io_mutex) lock = std::unique_lock<std::mutex>(*context.io_mutex);
        // read_block takes the lock itself, so nothing is read here and it is called below.
        const bool found = fseek64(context.file, static_cast<int64_t>(addr), SEEK_SET) == 0;
        got = found ? fread(bytes.data(), 1, window, context.file) : 0;
    }

    auto stored_at = [&](uint64_t at) -> const uint8_t * {
        if (at - addr + STORAGE_BLOCK_METASIZE > got) return nullptr;
        const uint8_t *p = bytes.data() + (at - addr);
        // A damaged size can wrap around below the header size.
        const uint64_t stored = storage_block::stored_size(p);
        return stored >= STORAGE_BLOCK_METASIZE && stored <= got - (at - addr) ? p : nullptr;
    };

    const uint8_t *first = stored_at(addr);
    if (!first) return read_block(addr, key);

    // The window is parsed here and its blocks decompressed together: on the workers
    // when there is more work than waking them costs and all blocks have built-in
    // codecs, as an external codec is called from one thread.
    struct window_block {
        tree_key key;
        uint64_t addr;
        const uint8_t *bytes;
        std::shared_ptr<block> b;
    };
    std::vector<window_block> items;
    items.reserve(ahead + 1);
    items.push_back({key, addr, first, nullptr});
    const uint32_t first_codec = storage_block::stored_codec(first);
    uint64_t cost = decode_cost(first_codec, val.size);
    bool built_in = first_codec < COMPIO_COMPRESS_CUSTOM;
    for (size_t i = 0; i < ahead; ++i) {
        const uint8_t *p = stored_at(next_vals[i].addr);
        if (!p) break;
        if (cache.exists(next_keys[i])) continue;
        items.push_back({next_keys[i], next_vals[i].addr, p, nullptr});
        const uint32_t codec = storage_block::stored_codec(p);
        cost += decode_cost(codec, next_vals[i].size);
        built_in = built_in && codec < COMPIO_COMPRESS_CUSTOM;
    }
    auto decode = [&](size_t i) {
        window_block &item = items[i];
        storage_block stored;
        if (!stored.read_from(item.bytes, item.addr)) return;
        auto b = std::make_shared<block>(context, item.key, item.addr, stored);
        if (b->is_valid()) item.b = std::move(b);
    };
    if (built_in && cost >= std::max(min_parallel_decode_cost, items.size() * min_parallel_block_cost)) {
        coders.try_run(items.size(), decode);
    } else {
        for (size_t i = 0; i < items.size(); ++i) decode(i);
    }

    const std::shared_ptr<block> b = items[0].b;
    if (!b) {
        errno = EIO;
        return nullptr;
    }
    cache.put(key, b);
    for (size_t i = 1; i < items.size(); ++i) {
        if (!items[i].b) break;
        // A write-back since the entries were taken (an eviction, even one by this loop)
        // may have moved a block that the window still holds in its old place.
        if (context.index->version() != index_version) break;
        if (cache.exists(items[i].key)) continue;
        cache.put_new(items[i].key, items[i].b);
    }
    return b;
}

std::shared_ptr<block> storage_block_reader::create_block(uint64_t size, tree_key key) {
    DEBUG_PRINT("[SBR][create_block]: size=%" PRIu64 ", key.hash=%" PRIu64 ", key.pos=%" PRIu64 "\n", 
                (uint64_t)size, (uint64_t)key.hash, (uint64_t)key.pos);
    auto b_cached = cache.get(key);
    if (b_cached.has_value()) {
        WARNING_PRINT("warning: trying to create block with key (%llu, %llu), that "
                      "already exists in storage_block_reader.cache\n",
                      (unsigned long long)key.hash, (unsigned long long)key.pos);
        return b_cached.value();
    }
    auto b = std::make_shared<block>(context, key, size, false);
    cache.put(key, b);

    // adding element to btree, but without file address (we didn't allocate memory block yet)
    // Checked write-back fills in the address before eviction or checkpoint.
    context.index->insert(key, {0, size});
#ifdef COMPIO_BENCHMARK_BLOCKS_COUNTER
    ++bm_n_blocks;
#endif
    return b;
}

// Order in which blocks are written out. Blocks that already have a place go
// first, by address. New blocks
// follow in logical order, so that a file written in one go is laid out front
// to back and reads sequentially on disk.
struct write_back_item {
    block *b;
    tree_key key;
    codec_chooser::plan how{};                          // decided before the block is packed
    codec_chooser::outcome result{};                    // what packing it showed
    uint64_t content = 0; // hash of the data, if duplicates are looked for
    bool duplicate = false; // a block with that hash is stored already
    bool packed = false;
};

static void sort_for_write_back(std::vector<write_back_item> &items) {
    std::sort(items.begin(), items.end(), [](const write_back_item &x, const write_back_item &y) {
        const uint64_t a = x.b->addr();
        const uint64_t b = y.b->addr();
        if ((a != 0) != (b != 0)) {
            return a != 0;
        }
        if (a != 0) {
            return a < b;
        }
        return x.key < y.key;
    });
}

bool storage_block_reader::prepare_eviction(const std::shared_ptr<block> &b) {
    if (b.use_count() != 1) return false;
    if (b->write_back()) return true;
    int expected = 0;
    write_error.compare_exchange_strong(expected, errno ? errno : EIO);
    return false;
}

bool storage_block_reader::clear_cache() {
    if (!flush_cache()) {
        int expected = 0;
        write_error.compare_exchange_strong(expected, errno ? errno : EIO);
        return false;
    }
    // Keep externally held blocks canonical: callers may still modify them.
    for (const auto &b : cache.values()) {
        if (b.use_count() == 2) cache.remove(b->key());
    }
    return true;
}

namespace {

// Blocks placed one after another go out in one write: the stream is unbuffered,
// so writing them one by one costs a seek and a write system call per block.
class run_writer {
public:
    explicit run_writer(context_t &context) : context(context) {}

    /** @param content hash of the data, 0 unless duplicates are looked for */
    bool add(block *b, storage_block &packed, uint64_t content) {
        const uint64_t addr = b->place(packed);
        if (addr == UINT64_MAX) return false;
        const uint64_t disk_size = STORAGE_BLOCK_METASIZE + packed.size;
        bool ok = true;
        if (!pending.empty() && (addr != start + used || used + disk_size > max_run_bytes)) {
            ok = finish();
        }
        if (pending.empty()) start = addr;
        reserve(used + disk_size);
        packed.pack_to(bytes.get() + used);
        used += disk_size;
        pending.push_back({b, addr, packed.size, packed.codec, content});
        return ok;
    }

    /** @brief Whether a block with this content waits to be written */
    bool holds(uint64_t content) const {
        return std::any_of(pending.begin(), pending.end(), [&](const placed &p) { return p.content == content; });
    }

    bool finish() {
        if (pending.empty()) return true;
        bool written;
        if (context.io_mutex) {
            std::lock_guard<std::mutex> lock(*context.io_mutex);
            written = write_run();
        } else {
            written = write_run();
        }
        int error = 0;
        if (!written) {
            error = errno ? errno : EIO;
            for (const placed &p : pending) {
                context.allocator->deallocate(p.addr, STORAGE_BLOCK_METASIZE + p.c_size, false);
            }
        } else {
            for (const placed &p : pending) {
                if (p.b->index_at(p.addr, p.c_size, p.codec)) {
                    if (context.deduplicate) p.b->offer(p.content);
                } else if (!error) {
                    error = errno ? errno : EIO;
                }
            }
        }
        pending.clear();
        used = 0;
        if (error) errno = error;
        return error == 0;
    }

private:
    static constexpr size_t max_run_bytes = 1 << 20;

    struct placed {
        block *b;
        uint64_t addr;
        uint64_t c_size;
        uint32_t codec;
        uint64_t content;
    };

    bool write_run() {
        FILE *file = context.file;
        clearerr(file);
        if (fseek64(file, start, SEEK_SET) != 0) return false;
        if (fwrite(bytes.get(), 1, used, file) != used || ferror(file)) {
            if (!errno) errno = EIO;
            return false;
        }
        return fflush(file) == 0;
    }

    // Grown without zero fill: pack_to writes every byte.
    void reserve(size_t size) {
        if (size <= capacity) return;
        const size_t grown = std::max(size, std::min(2 * capacity, max_run_bytes));
        std::unique_ptr<uint8_t[]> next(new uint8_t[grown]);
        if (used) std::memcpy(next.get(), bytes.get(), used);
        bytes = std::move(next);
        capacity = grown;
    }

    context_t &context;
    std::unique_ptr<uint8_t[]> bytes;
    size_t capacity = 0;
    size_t used = 0;
    std::vector<placed> pending;
    uint64_t start = 0;
};

} // namespace

bool storage_block_reader::flush_cache() {
    int error = write_error.exchange(0);
    std::vector<block *> dirty;
    {
        std::lock_guard<std::mutex> lock(context.dirty_mutex);
        dirty.assign(context.dirty.begin(), context.dirty.end());
    }
    // Keys are taken once here: the workers below read them, not the cache.
    std::vector<write_back_item> blocks;
    blocks.reserve(dirty.size());
    for (block *b : dirty) blocks.push_back({b, b->key()});
    sort_for_write_back(blocks);

    // Blocks are compressed in parallel, then placed and indexed in order. An
    // external compressor is called from one thread: it need not be reentrant.
    // The dummy codec only copies, which costs less than waking the workers.
    const uint32_t codec = context.compressors->active()->compression_type;
    const bool parallel = coders.threads() > 1 &&
                          (context.chooser || (codec != COMPIO_COMPRESS_DUMMY && codec < COMPIO_COMPRESS_CUSTOM));
    run_writer run(context);
    auto check_duplicate = [this](write_back_item &item) {
        item.content = item.b->content();
        item.duplicate = context.allocator->sharing().known(item.content);
    };
    auto pack = [&](size_t index, storage_block &packed) {
        write_back_item &item = blocks[index];
        if (!item.b->needs_write_back()) return;
        if (context.deduplicate && !context.chooser) check_duplicate(item);
        // Most likely a duplicate, which needs no packing; store() makes sure.
        if (item.duplicate) return;
        item.result = item.b->pack(packed, item.key, item.how);
        item.packed = true;
    };
    // Codecs are decided and results taken into account in block order, on this
    // thread, so that the layout does not depend on how the workers are scheduled.
    auto plan = [&](size_t first, size_t count) {
        if (!context.chooser) return;
        for (size_t i = first; i < first + count; ++i) {
            write_back_item &item = blocks[i];
            if (!item.b->needs_write_back()) continue;
            if (context.deduplicate) check_duplicate(item);
            if (!item.duplicate) item.how = context.chooser->next(item.key.hash);
        }
    };
    auto learn = [&](size_t first, size_t count) {
        if (!context.chooser) return;
        for (size_t i = first; i < first + count; ++i) {
            if (blocks[i].packed) context.chooser->learn(blocks[i].key.hash, blocks[i].how, blocks[i].result);
        }
    };
    auto store = [&](size_t index, storage_block &packed) {
        block *b = blocks[index].b;
        bool ok;
        if (!b->is_valid()) {
            errno = EIO;
            ok = false;
        } else if (!b->needs_write_back()) {
            ok = true;
        } else {
            write_back_item &item = blocks[index];
            // A duplicate in the same run is found once the run is written.
            ok = !context.deduplicate || !run.holds(item.content) || run.finish();
            if (!context.deduplicate || !b->share_duplicate(item.content)) {
                if (!item.packed) b->pack_as_planned(packed);
                ok = run.add(b, packed, item.content) && ok;
            }
        }
        if (!ok && !error) error = errno ? errno : EIO;
    };
    if (!parallel) {
        for (size_t i = 0; i < blocks.size(); ++i) {
            storage_block packed;
            plan(i, 1);
            pack(i, packed);
            learn(i, 1);
            store(i, packed);
        }
    } else {
        // While the calling thread places and writes one group, the workers compress
        // the next: packing touches only its own blocks, storing only blocks packed.
        const size_t group = 8 * static_cast<size_t>(coders.threads());
        auto group_size = [&](size_t first) { return std::min(group, blocks.size() - first); };
        std::vector<storage_block> packed(blocks.empty() ? 0 : group_size(0));
        std::vector<storage_block> next;
        plan(0, packed.size());
        coders.run(packed.size(), [&](size_t i) { pack(i, packed[i]); });
        for (size_t first = 0; first < blocks.size(); first += group) {
            const size_t count = packed.size();
            const size_t after = first + count;
            auto store_group = [&] {
                for (size_t i = 0; i < count; ++i) store(first + i, packed[i]);
            };
            learn(first, count);
            plan(after, after < blocks.size() ? group_size(after) : 0);
            next.clear();
            next.resize(after < blocks.size() ? group_size(after) : 0);
            coders.run_beside(next.size(), [&](size_t i) { pack(after + i, next[i]); }, store_group);
            std::swap(packed, next);
        }
    }
    if (!run.finish() && !error) error = errno ? errno : EIO;
    flush_failed.store(error != 0);
    if (error) {
        errno = error;
        return false;
    }
    return true;
}

bool storage_block_reader::write_back_if_crowded() {
    if (coders.threads() < 2 || max_blocks < 2 || has_write_error()) return true;
    {
        std::lock_guard<std::mutex> lock(context.dirty_mutex);
        if (context.dirty.size() < max_blocks / 4) return true;
    }
    return flush_cache();
}

void storage_block_reader::set_maintenance_mode(bool enabled) {
    tl_maintenance_mode = enabled;
}

double storage_block_reader::get_cache_hit_probability() const { return cache.get_hit_probability(); }

void storage_block_reader::enable_temporary_index() {
    // Lock-free on the hot read path: refcount is atomic and the map is only
    // touched (under temp_index_mutex) when refcount transitions to 0.
    context.temp_index_refcount.fetch_add(1, std::memory_order_acq_rel);
}

void storage_block_reader::disable_temporary_index() {
    // Decrement, flooring at 0 (matches the previous guarded behaviour).
    int cur = context.temp_index_refcount.load(std::memory_order_relaxed);
    while (cur > 0 && !context.temp_index_refcount.compare_exchange_weak(
                          cur, cur - 1, std::memory_order_acq_rel, std::memory_order_relaxed)) {
    }
    if (cur == 1) {
        // We performed the 1->0 transition; clear the map unless another thread
        // has re-enabled it in the meantime.
        std::lock_guard<std::mutex> lock(context.temp_index_mutex);
        if (context.temp_index_refcount.load(std::memory_order_acquire) == 0) {
            context.temporary_index.clear();
        }
    }
}

void storage_block_reader::invalidate_temporary_index() {
    std::lock_guard<std::mutex> lock(context.temp_index_mutex);
    context.temporary_index.clear();
}

void storage_block_reader::add_to_range(int64_t addition, const tree_key &key_min,
                                        const tree_key &key_max) {
    DEBUG_PRINT("[SBR][add_to_range]: adding %" PRId64 " to range [%" PRIu64 ", %" PRIu64 "]\n", addition, key_min.pos,
                key_max.pos);
    {
        std::lock_guard<std::mutex> lock(context.temp_index_mutex);
        // shift keys in temporary index
        auto it_start = context.temporary_index.lower_bound(key_min);
        auto it_end = context.temporary_index.upper_bound(key_max);
        std::vector<std::pair<tree_key, uint64_t>> items_to_update;
        for (auto it = it_start; it != it_end; ++it) {
            items_to_update.push_back(*it);
        }
        context.temporary_index.erase(it_start, it_end);
        for (const auto &[key, addr] : items_to_update) {
            assert(context.temporary_index.find(key + addition) == context.temporary_index.end());
            context.temporary_index[key + addition] = addr;
        }
    }

    cache.add_to_range(addition, key_min, key_max);
}

void storage_block_reader::rename_block(const tree_key &old_key, const tree_key &new_key, std::shared_ptr<block> b) {
    DEBUG_PRINT("[SBR][rename_block]: old_key.pos=%" PRIu64 ", new_key.pos=%" PRIu64 "\n", old_key.pos, new_key.pos);

    {
        std::lock_guard<std::mutex> lock(context.temp_index_mutex);
        if (context.temp_index_refcount > 0) {
            auto it = context.temporary_index.find(old_key);
            if (it != context.temporary_index.end()) {
                uint64_t addr = it->second;
                context.temporary_index.erase(it);
                context.temporary_index[new_key] = addr;
            }
        }
    }

    // The cache hands the block its final key as it lets go, so the new key
    // is set only after that.
    const bool cached = cache.exists(old_key);
    if (cached) cache.remove(old_key);
    b->set_key(new_key);
    if (cached) cache.put(new_key, b);
}

void storage_block_reader::remove_block(std::shared_ptr<block> b) {
    DEBUG_PRINT("[SBR]removing block with key.pos=%" PRIu64 "\n", b->key().pos);
    b->remove();
    const tree_key key = b->key();
    if (cache.exists(key)) {
        // A block the cache has already evicted is removed only from the index.
        cache.remove(key);
    }
    {
        std::lock_guard<std::mutex> lock(context.temp_index_mutex);
        if (context.temp_index_refcount > 0) {
            context.temporary_index.erase(key);
        }
    }
    context.index->remove(key);
    if (b->addr() != 0) {
        context.allocator->deallocate(b->addr(), b->c_size() + STORAGE_BLOCK_METASIZE);
    }
#ifdef COMPIO_BENCHMARK_BLOCKS_COUNTER
    --bm_n_blocks;
#endif
}

bool storage_block_reader::cache_contains(const tree_key &key) const { return cache.exists(key); }

} // namespace compio
