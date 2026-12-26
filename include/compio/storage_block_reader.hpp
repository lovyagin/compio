/**
 * @file storage_block_reader.hpp
 * @brief Storage block reading and caching
 */

#ifndef STORAGE_BLOCK_READER_HPP_
#define STORAGE_BLOCK_READER_HPP_

#include <map>
#include <memory>

#include "compio/allocator.hpp"
#include "compio/block_sharing.hpp"
#include "compio/btree.hpp"
#include "compio/codec_chooser.hpp"
#include "compio/compressor_set.hpp"
#include "compio/detail/work_pool.hpp"
#include "compio/tree_types.hpp"

#include "lru_2q_cache.hpp"
#include "sharded_lru_2q_cache.hpp"

#include <mutex>
#include <unordered_set>
#include <atomic>

namespace compio {

class block;

// The block cache is sharded by file identity (tree_key::hash) so concurrent
// reads of different files hit independent shards instead of serializing on
// one cache mutex. Position shifts keep the same hash, so entries never
// migrate shards.
struct shard_by_hash {
    size_t operator()(const tree_key &k) const { return static_cast<size_t>(k.hash); }
};
using block_cache = cache::sharded_lru_2q_cache<tree_key, std::shared_ptr<block>, tree_key_comparator, shard_by_hash>;

struct context_t {
    FILE *file;
    block_allocator *allocator;
    btree *index;
    compressor_set *compressors;
    std::mutex *io_mutex;
    compio_checksum_type checksum_type;
    // Null while every block uses the active compressor.
    std::unique_ptr<codec_chooser> chooser;
    bool deduplicate = false;
    // Cached blocks read their position from it: a shift moves the keys there
    // without visiting the blocks.
    const block_cache *cache = nullptr;
    // Range operations can hold addresses that become stale during cache eviction.
    // Successful write-back records replacements until the operation finishes.
    std::map<tree_key, uint64_t> temporary_index;
    std::atomic<int> temp_index_refcount = 0;
    std::mutex temp_index_mutex;
    // Blocks holding changes that are not written yet, so that a write-back
    // visits only those instead of the whole cache.
    std::mutex dirty_mutex;
    std::unordered_set<block *> dirty;

    void mark_dirty(block *b) {
        std::lock_guard<std::mutex> lock(dirty_mutex);
        dirty.insert(b);
    }
    void clear_dirty(block *b) {
        std::lock_guard<std::mutex> lock(dirty_mutex);
        dirty.erase(b);
    }

    context_t(const context_t&) = delete;
    context_t& operator=(const context_t&) = delete;

    context_t(FILE *file, block_allocator *allocator, btree *index,
              compressor_set *compressors, std::mutex *io_mutex,
              compio_checksum_type checksum_type)
        : file(file),
          allocator(allocator),
          index(index),
          compressors(compressors),
          io_mutex(io_mutex),
          checksum_type(checksum_type) {}
};

/**
 * @brief Storage block with automatic compression and file management
 *
 * Represents a single storage block that can be read from file, created in memory,
 * and automatically compressed when written back to storage. The block handles
 * compression/decompression transparently.
 * Modified blocks are written explicitly by the reader before eviction or checkpoint.
 *
 * Blocks are typically managed through storage_block_reader which provides
 * caching and handles the complex interaction between the block, file storage,
 * B-tree index, and memory allocator.
 */
class block {
    context_t &context;
    // While the block is cached its key lives in the cache node at _handle;
    // _key keeps the hash and receives the position when the block leaves.
    tree_key _key;
    block_cache::handle _handle = nullptr;
    uint64_t _addr;
    uint64_t _c_size;
    std::unique_ptr<uint8_t[]> _data;
    uint64_t _size;
    uint64_t _capacity = 0; // of _data, so that appends do not copy the block every time
    bool _is_modified;
    bool _is_removed;
    bool _is_valid;

    void set_modified() {
        _is_modified = true;
        context.mark_dirty(this);
    }
    uint32_t _codec = storage_block::codec_stored;

    void load(storage_block &stored);

public:
    /**
     * @brief Construct a block by reading from file
     *
     * Reads an existing block from the specified file address and decompresses
     * it if necessary. The block data is loaded into memory for manipulation.
     *
     * @param context Reference to the storage context containing file, allocator, index, and
     * compressor
     * @param key The tree key identifying this block
     * @param addr File address where the block is stored
     */
    block(context_t &context, const tree_key &key, uint64_t addr);
    block(context_t &context, const tree_key &key, uint64_t addr, storage_block &stored);

    /**
     * @brief Construct a new empty block in memory
     *
     * Creates a new block with the specified size, initially filled with uninitialized
     * data. The block is marked as modified and will be compressed and written to
     * file by the reader.
     *
     * @param context Reference to the storage context containing file, allocator, index, and
     * compressor
     * @param key The tree key identifying this block
     * @param size Size of the block in bytes (uncompressed)
     * @param unused Unused parameter to distinguish from other constructor
     */
    block(context_t &context, const tree_key &key, uint64_t size, bool unused);

    /** @brief Codec the block was last read or written with */
    uint32_t codec() const { return _codec; }

    /** @brief Mark the block for writing back, so that it is packed again */
    void rewrite() { set_modified(); }

    // Write-back must be checked by the reader before destruction.
    ~block() { context.clear_dirty(this); }

    block(const block &) = delete;
    block &operator=(const block &) = delete;

    /**
     * @brief Write the block to the archive if it has unsaved modifications
     *
     * Compresses the data, places it at a newly allocated address (the old
     * place is released) and records that address in the index. The block
     * stays usable and becomes unmodified only on success.
     */
    bool write_back();

    /** @brief Whether write_back() has anything to write */
    bool needs_write_back() const { return _is_valid && _is_modified && !_is_removed; }

    /**
     * @brief The compression half of write_back(): no shared state is touched,
     * so blocks may be packed on several threads at once
     *
     * @param key The block's key, taken by the caller before packing
     * @param how The codec chooser's decision; ignored without a chooser
     * @return What the chooser has to learn from the block
     */
    codec_chooser::outcome pack(storage_block &packed, const tree_key &key, codec_chooser::plan how) const;

    /** @brief Pack this block alone: ask the codec chooser, if any, and let it learn from the result */
    void pack_as_planned(storage_block &packed) const;

    /**
     * @brief The rest of write_back(): place a block made by pack() and index it
     */
    bool store(storage_block &packed);

    /** @brief Hash of the data to look a duplicate up by */
    uint64_t content() const { return content_hash(_data.get(), _size); }

    /**
     * @brief Instead of storing the block, index a stored block with the same data
     *
     * The data is compared, so equal hashes of different blocks do no harm.
     * @return False if there is none; the block still has to be stored
     */
    bool share_duplicate(uint64_t content);

    /** @brief Offer the block, just stored, to later duplicates */
    void offer(uint64_t content) const;

    /** @brief Allocate file space for a block made by pack(); UINT64_MAX on failure */
    uint64_t place(const storage_block &packed);

    /**
     * @brief Index the block at an address from place() once its bytes are written;
     * on failure the address is released
     */
    bool index_at(uint64_t addr, uint64_t c_size, uint32_t codec);

    /**
     * @brief Get read-only access to block data
     *
     * @return Const pointer to the uncompressed block data
     */
    const uint8_t *data() const;

    /**
     * @brief Get read-write access to block data
     *
     * Returns a non-const pointer to the block data, automatically marking
     * the block as modified. Any changes to the data will trigger compression
     * and file writing during eviction or flush.
     *
     * @return Pointer to the uncompressed block data that can be modified
     */
    uint8_t *data();

    /**
     * @brief Check if the block is valid
     *
     * A block becomes invalid if decompression fails during construction. Invalid blocks should not
     * be used (this is handled by storage_block_reader).
     *
     * @return true if the block is valid and can be used, false otherwise
     */
    bool is_valid() const;

    /**
     * @brief Reduce the size of the block
     *
     * Shrinks the block to the specified new size. The block is marked as
     * modified and the B-tree index is updated with the new size.
     *
     * @param new_size The new size for the block (must be less than current size)
     */
    void shrink(uint64_t new_size);

    /**
     * @brief Increase the size of the block
     *
     * Increases the block to the specified new size by allocating 
     * new buffer of the desired size and copying data into it. 
     * The block is marked as modified and the B-tree index is updated with the new size.
     *
     * @param new_size The new size for the block (must be bigger than current size)
     */
    void grow(uint64_t new_size);

    /**
     * @brief Mark the block for removal
     *
     * Prevents further write-back. The caller removes the index entry
     * and deallocates the file space.
     */
    void remove();

    /**
     * @brief Set a new key for the block
     *
     * Changes the block's key to the specified value. If the new key is different
     * from the current key, the block is marked as modified. A cached block is
     * renamed through storage_block_reader::rename_block instead.
     *
     * @param new_key The new key to assign to this block
     */
    void set_key(const tree_key &new_key);

    /**
     * @brief Get the block's key
     *
     * @return The tree key identifying this block, with every shift applied
     */
    tree_key key() const;

    /**
     * @brief Called by the cache under its lock: h is the block's node when it
     * enters the cache, nullptr when it leaves with key as its final key
     */
    void placed(const tree_key &key, block_cache::handle h);

    /**
     * @brief Get the uncompressed size of the block
     *
     * @return Size of the block in bytes when uncompressed
     */
    uint64_t size() const;

    /**
     * @brief Get the file address of the block
     *
     * @return File address where this block is stored (0 if not yet written)
     */
    uint64_t addr() const;

    /**
     * @brief Get the compressed size of the block
     *
     * @return Size of the block in bytes when compressed (0 if not yet compressed)
     */
    uint64_t c_size() const;
};

/**
 * @brief Storage block reader with LRU caching and temporary indexing
 *
 * Provides high-level management of storage blocks with automatic caching,
 * compression handling, and temporary indexing for performance optimization.
 * This class serves as the main interface for reading, creating, and managing
 * storage blocks in the compressed file system.
 *
 * The reader maintains an LRU cache of blocks to avoid repeated file I/O and
 * compression operations.
 *
 * When temporary index is enabled, caller is allowed to pass expired addresses to read_block if and
 * only if this address became expired after enabling of temporary index (which means, that block
 * write-back saved the replacement address in the temporary index). This is used for optimized
 * processing of range of blocks (obtained from btree::get_range), without pulling their
 * actual addresses from btree before processing every single block.
 *
 * Key features:
 * - LRU caching of blocks with configurable size
 * - Automatic compression/decompression through the block class
 * - Temporary indexing to allow optimized processing of block range
 * - Range operations for key shifting
 */
class storage_block_reader {
    // Declared before the cache: blocks unregister from it when destroyed.
    context_t context;
    block_cache cache;
    std::atomic<int> write_error{0};
    std::atomic<bool> flush_failed{false};
    // Compresses the blocks of one write-back, and decompresses the blocks of one
    // read-ahead window, on several threads.
    detail::work_pool coders;
    const size_t max_blocks;

    bool prepare_eviction(const std::shared_ptr<block> &b);

public:
    /**
     * @brief Construct a storage block reader
     *
     * Initializes the block reader with the necessary components for file
     * operations, memory management, indexing, and compression. Sets up the
     * LRU cache with the specified maximum size.
     *
     * @param file File handle for reading/writing storage blocks
     * @param allocator Memory allocator for managing file space
     * @param index B-tree index for block lookup and management
     * @param compressors Compressors for block compression/decompression
     * @param max_size Maximum number of blocks to keep in the LRU cache
     * @param goal What the codecs of new blocks are chosen for
     * @param byte_shuffle Whether the choice includes codecs after byte_shuffle
     */
    storage_block_reader(FILE *file, block_allocator *allocator, btree *index,
                         compressor_set *compressors, int max_size, std::mutex *io_mutex,
                         compio_checksum_type checksum_type,
                         compio_compression_goal goal = COMPIO_GOAL_NONE, unsigned compression_threads = 1,
                         bool byte_shuffle = false);

    /** @brief Change what the codecs of new blocks are chosen for; the caller holds the archive exclusively */
    void set_goal(compio_compression_goal goal, bool byte_shuffle = false);

    storage_block_reader(const storage_block_reader &) = delete;
    storage_block_reader &operator=(const storage_block_reader &) = delete;
    storage_block_reader(storage_block_reader &&) = delete;
    storage_block_reader &operator=(storage_block_reader &&) = delete;

    /**
     * @brief Read a block from file or cache
     *
     * Attempts to retrieve a block from the LRU cache first. If not found,
     * reads the block from the specified file address. If temporary indexing
     * is enabled, checks the temporary index for updated addresses before
     * reading from file.
     *
     * @param addr File address where the block is stored (may be 0 if temporary index is used)
     * @param key Tree key identifying the block
     * @return Shared pointer to the block, or nullptr if the block is invalid
     */
    std::shared_ptr<block> read_block(uint64_t addr, tree_key key);

    /** @brief Store blocks with equal data once; the caller holds the archive exclusively */
    void set_deduplicate(bool enabled) { context.deduplicate = enabled; }

    /** @brief Whether a read-ahead window is decompressed on several threads */
    bool decodes_in_parallel() const;

    /**
     * @brief Whether a block stored at next_addr can follow, in one read, the block at
     * prev_addr whose original size is prev_size: the stored size is bounded by it
     */
    static bool stored_next_to(uint64_t prev_addr, uint64_t prev_size, uint64_t next_addr) {
        return next_addr > prev_addr && next_addr - prev_addr <= STORAGE_BLOCK_METASIZE + prev_size;
    }

    /**
     * @brief Read a block together with the blocks stored right after it, in one read
     *
     * The blocks read along that are not cached yet go into the cache, while the index
     * stays at the version the entries were taken from.
     * @param next_keys keys of the blocks that follow, in index order
     * @param next_vals their index entries
     * @param count number of following blocks
     * @param until_pos position in the file the blocks read along start before
     * @param max_window most bytes to read
     * @param index_version version of the index the entries were taken from
     */
    std::shared_ptr<block> read_block_ahead(tree_key key, tree_val val, const tree_key *next_keys,
                                            const tree_val *next_vals, size_t count, uint64_t until_pos,
                                            size_t max_window, uint64_t index_version);

    /**
     * @brief Create a new block in memory
     *
     * Creates a new empty block with the specified size and key. The block
     * is added to the cache and an entry is inserted into the B-tree index
     * with address 0 (to be updated when the block is written to file).
     *
     * @param size Size of the new block in bytes (uncompressed)
     * @param key Tree key to identify the new block
     * @return Shared pointer to the newly created block
     */
    std::shared_ptr<block> create_block(uint64_t size, tree_key key);

    /**
     * @brief Clear all blocks from the LRU cache
     *
     * Writes modified blocks and removes unpinned entries on success.
     * Failed writes stay cached for retry.
     */
    bool clear_cache();

    /**
     * @brief Write all modified blocks to the archive, keeping them cached
     */
    bool flush_cache();

    bool has_write_error() const { return write_error.load() != 0 || flush_failed.load(); }
    bool has_dirty_blocks() {
        std::lock_guard<std::mutex> lock(context.dirty_mutex);
        return !context.dirty.empty();
    }

    /**
     * @brief With several compression threads, write the dirty blocks out as a
     *        group once they fill a quarter of the cache. An eviction writes one
     *        block, and takes the oldest quarter of the cache first
     */
    bool write_back_if_crowded();
    bool cache_empty() const { return cache.size() == 0; }

    /**
     * @brief Set maintenance mode (unlocked updates)
     * 
     * @param enabled True to enable maintenance mode, false to disable
     */
    void set_maintenance_mode(bool enabled);

    /**
     * @brief Get cache hit probability
     * 
     * @return double Cache hit probability
     */
    double get_cache_hit_probability() const;

    /**
     * @brief Enable temporary indexing
     *
     * Activates the temporary index mechanism which stores updated file
     * addresses for blocks, that were expired during temporary index lifetime.
     */
    void enable_temporary_index();

    /**
     * @brief Disable temporary indexing and clear it
     *
     * Deactivates the temporary index mechanism and clears all stored
     * entries. This should be called after bulk operations are complete
     * to free the temporary memory.
     */
    void disable_temporary_index();

    /**
     * @brief Clear the temporary index without disabling it
     *
     * Removes all cached address entries from the temporary index while
     * keeping the mechanism active. Must be called after bulk address
     * changes (e.g. defragmentation) so subsequent reads use the
     * authoritative B-tree addresses instead of stale cached ones.
     */
    void invalidate_temporary_index();

    /**
     * @brief Shift keys in a specified range by an offset
     *
     * Updates all block keys within the specified range by adding the
     * specified offset. This operation affects:
     * - Temporary index entries
     * - Cached blocks, whose keys the cache moves in O(log n)
     *
     * This is typically used when inserting or deleting data that affects
     * the position of subsequent blocks.
     *
     * @param addition The amount to add to each key in the range
     * @param key_min Minimum key (inclusive) for the range
     * @param key_max Maximum key (inclusive) for the range
     */
    void add_to_range(int64_t addition, const tree_key &key_min, const tree_key &key_max);

    /**
     * @brief Rename a block in the cache and temporary index
     *
     * Updates the key of a block in the cache and temporary index.
     * This is used when a single block's key changes due to partial erasure.
     *
     * @param old_key The current key of the block
     * @param new_key The new key for the block
     * @param b The block itself (must be valid)
     */
    void rename_block(const tree_key &old_key, const tree_key &new_key, std::shared_ptr<block> b);

    /**
     * @brief Remove a block from the system
     *
     * Marks the specified block for removal, removes it from cache,
     * temporary index (if enabled), B-tree index, and deallocates its
     * file space. This is the proper way to permanently remove a block.
     *
     * @param block Shared pointer to the block to remove
     */
    void remove_block(std::shared_ptr<block> block);

    /**
     * @brief Check if a block is in the cache
     *
     * @param key Tree key of the block to check
     * @return true if the block is currently cached, false otherwise
     */
    bool cache_contains(const tree_key &key) const;
};

#ifdef COMPIO_BENCHMARK_BLOCKS_COUNTER
/** Number of blocks in current archive (used in benchmarking) */
extern long long bm_n_blocks;
#endif

#ifdef COMPIO_BENCHMARK_COMPRESSION_BYTES
/** Number of compressed bytes (used in benchmarking) */
extern std::atomic<long long> bm_n_compressed_bytes;
/** Number of decompressed bytes (used in benchmarking) */
extern std::atomic<long long> bm_n_decompressed_bytes;
#endif

} // namespace compio

#endif // STORAGE_BLOCK_READER_HPP_
