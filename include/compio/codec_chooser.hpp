#ifndef COMPIO_CODEC_CHOOSER_HPP_
#define COMPIO_CODEC_CHOOSER_HPP_

#include <array>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "compio.h"

namespace compio {

struct storage_block;

/**
 * @brief Picks the built-in codec of each new block for a compression goal
 *
 * Every file has a current codec. Now and then a block is a probe: it is packed with every
 * candidate, and the one that was cheapest over the last few probes packs the blocks that follow.
 * The price of a candidate is the time it takes to pack and unpack a block, a constant per codec,
 * plus the time to move the packed bytes at a speed given by the goal. No clock is read, so the
 * same writes give the same archive.
 */
class codec_chooser {
public:
    /** A candidate, or probe */
    using choice = uint8_t;
    static constexpr choice probe = 0xff;
    /** The candidate that stores the data as is */
    static constexpr choice stored = 0;

    static constexpr size_t max_candidates = 7;

    /** What next() decided for one block */
    struct plan {
        choice how = stored;
        uint8_t width = 0; // of a row, for a candidate that shuffles
    };

    /** What pack() found out about one block */
    struct outcome {
        choice with = stored;                         // the candidate that packed the block
        uint8_t width = 0;                            // of a row, 0 when the data has none; only of a probe
        std::array<uint32_t, max_candidates> price{}; // of every candidate, per KiB; only of a probe
    };

    /** @param byte_shuffle Also try every codec on data rearranged by byte_shuffle */
    explicit codec_chooser(compio_compression_goal goal, bool byte_shuffle = false);

    bool enabled() const { return !candidates_.empty(); }

    /** @brief Decide how to pack the next block of a file */
    plan next(uint64_t file_hash);

    /**
     * @brief Pack the data into b, setting its codec, size and data
     *
     * Touches no shared state, so blocks may be packed on several threads.
     */
    outcome pack(plan p, const uint8_t *data, uint64_t size, storage_block &b) const;

    /** @brief Whether pack() may give a block this codec, other than leaving it stored */
    bool produces(uint32_t codec) const;

    /** @brief Take the result of pack() into account for the blocks that follow */
    void learn(uint64_t file_hash, plan p, const outcome &result);

private:
    struct candidate {
        compio_compressor compressor;
        uint64_t work_ns; // to pack and unpack 1 KiB
        choice plain;     // the candidate with the same codec that does not shuffle; itself if this one does not
    };
    struct file_state {
        choice current;
        uint32_t interval;        // blocks between the next two probes
        uint32_t until_probe = 0; // the first block of a file is a probe
        uint8_t width = 0; // of a row at the last probe that found one
        std::array<uint32_t, max_candidates> price{}; // average that halves the weight of older probes
    };

    bool shuffles(choice c) const { return candidates_[c].plain != c; }

    std::vector<candidate> candidates_;
    choice first_guess_ = stored; // for blocks planned before the first probe has a result
    uint64_t transfer_ns_ = 0; // to move 1 KiB of packed data
    std::mutex mutex_;
    std::unordered_map<uint64_t, file_state> files_;
};

} // namespace compio

#endif // COMPIO_CODEC_CHOOSER_HPP_
