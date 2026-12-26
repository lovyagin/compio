#ifndef COMPIO_BLOCK_SHARING_HPP_
#define COMPIO_BLOCK_SHARING_HPP_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <unordered_map>

namespace compio {

/**
 * @brief Blocks that several index entries point at, and the contents a new block can share
 *
 * Both parts live in memory only. The reference counts are derived from the index when an archive
 * is opened; the contents are those of the blocks written since then.
 */
class block_sharing {
public:
    /** A stored block, as the index entry of a duplicate needs it */
    struct stored {
        uint64_t addr;
        uint64_t c_size; // of the packed data, without the block's metadata
        uint64_t size;
        uint32_t codec;
    };

    /** @brief Whether a block may have several owners, and so name another one than the reader expects */
    bool possible() const { return possible_.load(std::memory_order_acquire); }
    void set_possible() { possible_.store(true, std::memory_order_release); }

    /** @brief Count one more index entry that points at a block that already has one */
    void add_reference(uint64_t addr);

    /**
     * @brief An index entry stops pointing at a block
     * @return True if others still do, so that its space must stay allocated
     */
    bool drop_reference(uint64_t addr);

    /** @brief A block moved together with everything that points at it */
    void moved(uint64_t from, uint64_t to);

    /** @brief Offer a block that has just been written and indexed to later duplicates */
    void remember(uint64_t content, const stored &block);

    /** @brief Whether pin() is likely to find the content */
    bool known(uint64_t content) const;

    /**
     * @brief Find a block by the hash of its content and count a reference to it
     *
     * The reference keeps the block in place while the caller compares the data. A caller that
     * does not use the block gives the reference back through the allocator's deallocate().
     * @param suits whether a block with the given codec may be shared
     * @param except address that must not be returned: the block's own old copy
     */
    std::optional<stored> pin(uint64_t content, uint64_t size, const std::function<bool(uint32_t)> &suits,
                              uint64_t except);

private:
    // Enough for 16 GiB of default-sized blocks; blocks past that are stored without being offered.
    static constexpr size_t max_contents = 1 << 20;

    std::atomic<bool> possible_{false};
    std::atomic<bool> empty_{true}; // nothing below is filled: the common case costs no lock
    mutable std::mutex mutex_;
    std::unordered_map<uint64_t, uint32_t> extra_; // address -> references beyond the first
    std::unordered_map<uint64_t, stored> by_content_;
    std::unordered_map<uint64_t, uint64_t> content_at_; // address -> key in by_content_
};

/** @brief Hash of a block's content, to look duplicates up; equal hashes are confirmed by the data */
uint64_t content_hash(const uint8_t *data, uint64_t size);

/**
 * @brief Cuts appended data into blocks where its content says so
 *
 * A block ends where a rolling hash of the last 64 bytes has a certain pattern, so data that
 * repeats after an insertion or a removal is cut into the same blocks again. The hash depends on
 * nothing before those bytes, so a tail block tells by itself whether it is complete.
 */
class content_chunker {
public:
    /** @param target average size of a block; blocks have target / 4 to 4 * target bytes within the limits */
    content_chunker(uint64_t target, uint64_t minimum, uint64_t maximum);

    /**
     * @brief Bytes of the data that belong to a block that has size bytes so far
     * @return 0 if the block is complete
     */
    uint64_t extend(const uint8_t *block, uint64_t size, const uint8_t *data, uint64_t data_size) const;

    uint64_t max_size() const { return max_; }

private:
    bool ends_at(uint64_t hash, uint64_t size) const {
        return size >= max_ || (size >= min_ && (hash & (size < target_ ? strict_ : loose_)) == 0);
    }

    uint64_t target_;
    uint64_t min_;
    uint64_t max_;
    uint64_t strict_;
    uint64_t loose_;
};

} // namespace compio

#endif // COMPIO_BLOCK_SHARING_HPP_
