#include "compio/codec_chooser.hpp"

#include <algorithm>
#include <cstring>
#include <memory>
#include <utility>

#include "compio/byte_shuffle.hpp"
#include "compio/file.hpp"

namespace compio {

namespace {

constexpr uint32_t first_interval = 4;
constexpr uint32_t last_interval = 64;
// While blocks are stored nothing else tells that they became compressible.
constexpr uint32_t last_interval_stored = 8;
// Files whose state is kept; past that all of them start over with a probe.
constexpr size_t max_tracked_files = 4096;

// Nanoseconds per KiB at a speed in MiB/s.
constexpr uint64_t ns_per_kib(uint64_t mib_per_second) { return 1000000000 / 1024 / mib_per_second; }

// To shuffle a block and back.
constexpr uint64_t shuffle_ns = ns_per_kib(3000) + ns_per_kib(3500);

} // namespace

// The speeds are orders of magnitude for one core on 16 KiB blocks, measured on text, binaries,
// numbers and noise: only their relation matters.
codec_chooser::codec_chooser(compio_compression_goal goal, bool byte_shuffle) {
    auto add = [this](auto build, int level, uint64_t pack_speed, uint64_t unpack_speed) {
        candidate c{};
        build(&c.compressor, level);
        c.work_ns = ns_per_kib(pack_speed) + ns_per_kib(unpack_speed);
        c.plain = static_cast<choice>(candidates_.size());
        candidates_.push_back(c);
    };
    if (goal != COMPIO_GOAL_FAST && goal != COMPIO_GOAL_BALANCED && goal != COMPIO_GOAL_SMALL) return;

    candidates_.push_back({}); // stored
    if (goal != COMPIO_GOAL_SMALL) add(compio_build_lz4_compressor_with_level, 1, 900, 3000);
    add(compio_build_zstd_compressor_with_level, 1, 350, 800);
    if (goal == COMPIO_GOAL_SMALL) {
        add(compio_build_zstd_compressor_with_level, 5, 90, 700);
        add(compio_build_zlib_compressor_with_level, 6, 45, 270);
    }
    for (size_t i = 1, plain = candidates_.size(); byte_shuffle && i < plain; ++i) {
        candidate c = candidates_[i];
        c.work_ns += shuffle_ns;
        candidates_.push_back(c);
    }
    // LZ4 for speed, a zstd level otherwise: what compressible data usually ends up with.
    first_guess_ = goal == COMPIO_GOAL_FAST ? 1 : 2;
    transfer_ns_ = ns_per_kib(goal == COMPIO_GOAL_FAST ? 200 : goal == COMPIO_GOAL_BALANCED ? 30 : 2);
}

codec_chooser::plan codec_chooser::next(uint64_t file_hash) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (files_.size() >= max_tracked_files && files_.find(file_hash) == files_.end()) files_.clear();
    file_state &file = files_.try_emplace(file_hash, file_state{first_guess_, first_interval}).first->second;
    if (file.until_probe == 0) {
        file.until_probe = file.interval;
        file.interval = std::min(file.interval * 2, file.current == stored ? last_interval_stored : last_interval);
        return {probe, 0};
    }
    --file.until_probe;
    return {file.current, shuffles(file.current) ? file.width : uint8_t{0}};
}

void codec_chooser::learn(uint64_t file_hash, plan p, const outcome &result) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto found = files_.find(file_hash);
    if (found == files_.end()) return;
    file_state &file = found->second;
    if (p.how != probe) {
        // A block that does not suit the current candidate: the data may have changed.
        if (p.how != result.with) file.until_probe = 0;
        return;
    }
    if (result.width != 0) file.width = result.width;
    const bool first = file.price[stored] == 0;
    for (size_t i = 0; i < candidates_.size(); ++i) {
        file.price[i] = first ? result.price[i] : (file.price[i] + result.price[i]) / 2;
    }
    const auto cheapest = std::min_element(file.price.begin(), file.price.begin() + candidates_.size());
    const auto best = static_cast<choice>(cheapest - file.price.begin());
    if (best == file.current) return;
    file.current = best;
    file.interval = first_interval;
    file.until_probe = std::min(file.until_probe, first_interval);
}

bool codec_chooser::produces(uint32_t codec) const {
    const uint32_t type = storage_block::compression_type(codec);
    const bool shuffled = storage_block::shuffle_width(codec) != 0;
    for (size_t i = 1; i < candidates_.size(); ++i) {
        if (static_cast<uint32_t>(candidates_[i].compressor.compression_type) == type &&
            shuffles(static_cast<choice>(i)) == shuffled) return true;
    }
    return false;
}

codec_chooser::outcome codec_chooser::pack(plan p, const uint8_t *data, uint64_t size, storage_block &b) const {
    outcome result;
    const bool probing = p.how == probe;
    if (!probing && shuffles(p.how) && !byte_shuffle::suits(data, size, p.width)) {
        // Shuffling data without such rows may spoil it.
        p = {candidates_[p.how].plain, 0};
    }
    if (probing && shuffles(static_cast<choice>(candidates_.size() - 1))) {
        result.width = static_cast<uint8_t>(byte_shuffle::detect(data, size));
        p.width = result.width;
    }
    std::unique_ptr<uint8_t[]> shuffled;
    if (p.width != 0) {
        shuffled.reset(new uint8_t[size]);
        byte_shuffle::apply(data, size, p.width, shuffled.get());
    }

    uint64_t best_price = size * transfer_ns_;
    result.price[stored] = static_cast<uint32_t>(transfer_ns_);
    std::unique_ptr<uint8_t[]> best_data;
    uint64_t best_size = size;
    const size_t from = probing ? 1 : p.how;
    const size_t to = probing ? candidates_.size() : static_cast<size_t>(p.how) + 1;
    for (size_t i = std::max<size_t>(from, 1); i < to; ++i) {
        const candidate &tried = candidates_[i];
        const bool shuffle = shuffles(static_cast<choice>(i));
        if (shuffle && p.width == 0) {
            // Not worth packing, so it only counts as slower than the same codec alone.
            result.price[i] = result.price[tried.plain] + static_cast<uint32_t>(shuffle_ns);
            continue;
        }
        const compio_compressor &c = tried.compressor;
        uint64_t packed = c.get_bufsize(&c, size);
        std::unique_ptr<uint8_t[]> out(new uint8_t[packed]);
        const uint8_t *source = shuffle ? shuffled.get() : data;
        const bool shrunk = c.compress(&c, out.get(), &packed, source, size) == 0 && packed < size;
        if (!shrunk) packed = size; // it would be stored
        const uint64_t price = size * tried.work_ns + packed * transfer_ns_;
        result.price[i] = static_cast<uint32_t>(price / size);
        // Outside a probe the codec is settled: only a block that does not shrink is stored.
        if (!shrunk || (probing && price >= best_price)) continue;
        result.with = static_cast<choice>(i);
        best_price = price;
        best_data = std::move(out);
        best_size = packed;
    }
    if (result.with == stored) {
        best_data.reset(new uint8_t[size]);
        std::memcpy(best_data.get(), data, size);
        b.codec = storage_block::codec_stored;
    } else {
        const auto type = static_cast<uint32_t>(candidates_[result.with].compressor.compression_type);
        b.codec = storage_block::make_codec(type, shuffles(result.with) ? p.width : 0);
    }
    b.data = std::move(best_data);
    b.size = best_size;
    return result;
}

} // namespace compio
