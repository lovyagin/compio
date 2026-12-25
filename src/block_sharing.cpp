#include "compio/block_sharing.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace compio {

void block_sharing::add_reference(uint64_t addr) {
    std::lock_guard<std::mutex> lock(mutex_);
    ++extra_[addr];
    empty_.store(false, std::memory_order_release);
}

bool block_sharing::drop_reference(uint64_t addr) {
    if (empty_.load(std::memory_order_acquire)) return false;
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto shared = extra_.find(addr); shared != extra_.end()) {
        if (--shared->second == 0) extra_.erase(shared);
        return true;
    }
    if (const auto content = content_at_.find(addr); content != content_at_.end()) {
        by_content_.erase(content->second);
        content_at_.erase(content);
    }
    return false;
}

void block_sharing::moved(uint64_t from, uint64_t to) {
    if (empty_.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto shared = extra_.find(from); shared != extra_.end()) {
        const uint32_t count = shared->second;
        extra_.erase(shared);
        extra_[to] = count;
    }
    if (const auto content = content_at_.find(from); content != content_at_.end()) {
        const uint64_t key = content->second;
        content_at_.erase(content);
        content_at_[to] = key;
        by_content_.at(key).addr = to;
    }
}

void block_sharing::remember(uint64_t content, const stored &block) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = by_content_.find(content);
    if (found != by_content_.end()) {
        // The newer copy replaces the older one, which may be about to be rewritten.
        content_at_.erase(found->second.addr);
        found->second = block;
    } else {
        if (by_content_.size() >= max_contents) return;
        by_content_.emplace(content, block);
    }
    content_at_[block.addr] = content;
    empty_.store(false, std::memory_order_release);
}

bool block_sharing::known(uint64_t content) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return by_content_.count(content) != 0;
}

std::optional<block_sharing::stored> block_sharing::pin(uint64_t content, uint64_t size,
                                                        const std::function<bool(uint32_t)> &suits,
                                                        uint64_t except) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = by_content_.find(content);
    if (found == by_content_.end()) return std::nullopt;
    const stored &block = found->second;
    if (block.size != size || !suits(block.codec) || block.addr == except) return std::nullopt;
    ++extra_[block.addr];
    return block;
}

uint64_t content_hash(const uint8_t *data, uint64_t size) {
    uint64_t h = 0x9E3779B97F4A7C15ULL ^ size;
    auto mix = [&h](uint64_t word) {
        h = (h ^ word) * 0xFF51AFD7ED558CCDULL;
        h ^= h >> 32;
    };
    for (; size >= sizeof(uint64_t); data += sizeof(uint64_t), size -= sizeof(uint64_t)) {
        uint64_t word;
        std::memcpy(&word, data, sizeof(word));
        mix(word);
    }
    uint64_t rest = 0;
    std::memcpy(&rest, data, size);
    mix(rest);
    return h;
}

namespace {

constexpr uint64_t window = 64; // bytes until a shift by one per byte has pushed a byte out

// One random word per byte value (splitmix64). Part of no format: another table would only cut
// new data elsewhere.
constexpr std::array<uint64_t, 256> make_gear() {
    std::array<uint64_t, 256> table{};
    uint64_t state = 0;
    for (auto &word : table) {
        state += 0x9E3779B97F4A7C15ULL;
        uint64_t z = state;
        z = (z ^ (z >> 30)) * 0xBF58476D1CE4E5B9ULL;
        z = (z ^ (z >> 27)) * 0x94D049BB133111EBULL;
        word = z ^ (z >> 31);
    }
    return table;
}
constexpr std::array<uint64_t, 256> gear = make_gear();

// The highest bits depend on the whole window.
constexpr uint64_t high_bits(unsigned count) { return ~uint64_t{0} << (64 - count); }

} // namespace

content_chunker::content_chunker(uint64_t target, uint64_t minimum, uint64_t maximum)
    : target_(target),
      min_(std::max<uint64_t>({target / 4, minimum, 1})),
      max_(std::max(std::min(4 * target, maximum), min_)) {
    unsigned bits = 0;
    while (bits < 40 && (uint64_t{2} << bits) <= target) ++bits;
    // Harder to end below the target and easier above it: sizes gather around the target.
    strict_ = high_bits(bits + 2);
    loose_ = high_bits(bits > 3 ? bits - 2 : 1);
}

uint64_t content_chunker::extend(const uint8_t *block, uint64_t size, const uint8_t *data,
                                 uint64_t data_size) const {
    uint64_t hash = 0;
    if (size != 0) {
        for (uint64_t i = size > window ? size - window : 0; i < size; ++i) hash = (hash << 1) + gear[block[i]];
        if (ends_at(hash, size)) return 0;
    }
    uint64_t i = 0;
    // No block ends below the minimum, and bytes further back than the window leave no trace.
    if (size + window < min_) i = std::min(min_ - window - size, data_size);
    for (; i < data_size; ++i) {
        hash = (hash << 1) + gear[data[i]];
        if (ends_at(hash, size + i + 1)) return i + 1;
    }
    return data_size;
}

} // namespace compio
