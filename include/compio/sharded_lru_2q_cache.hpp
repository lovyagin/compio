#ifndef _SHARDED_LRU_2Q_CACHE_HPP_INCLUDED_
#define _SHARDED_LRU_2Q_CACHE_HPP_INCLUDED_

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "lru_2q_cache.hpp"

namespace cache {

// Concurrency-friendly wrapper over lru_2q_cache: keys are partitioned across
// several independent shards, each with its own mutex. Point operations
// (get/put/exists/remove) touch only one shard, so reads of different keys
// proceed in parallel instead of serializing on a single cache lock. Whole-cache
// operations fan out across all shards (they are off the hot path); a range
// lies in one file, and so in one shard.
//
// shard_selector maps a key to a size_t; the shard is selector(key) % nshards.
// Choose a selector that spreads the workload (e.g. file identity) so that
// independent streams land on distinct shards.
//
// max_size is one budget shared by all shards: a workload that lands in a single
// shard can use the whole cache. When the budget is exceeded, an entry is taken
// from the least recently used shard.
template <typename key_t, typename value_t, typename comparator = std::less<key_t>,
          typename shard_selector = std::hash<key_t>>
class sharded_lru_2q_cache {
    using shard_t = lru_2q_cache<key_t, value_t, comparator>;

    static constexpr size_t kMaxShards = 64;

    static size_t pick_shards(size_t max_size) {
        if (max_size == 0) return 1; // single no-retention shard
        return std::min<size_t>(kMaxShards, max_size);
    }

public:
    using handle = typename shard_t::handle;

    explicit sharded_lru_2q_cache(size_t max_size, shard_selector selector = shard_selector(),
                                  typename shard_t::eviction_guard before_evict = {},
                                  typename shard_t::placement_hook on_place = {})
        : _nshards(pick_shards(max_size)),
          _max_size(max_size),
          _selector(selector),
          _last_use(std::make_unique<std::atomic<uint64_t>[]>(_nshards)) {
        _shards.reserve(_nshards);
        for (size_t i = 0; i < _nshards; ++i) {
            _shards.push_back(std::make_unique<shard_t>(max_size, before_evict, on_place));
            _last_use[i].store(0, std::memory_order_relaxed);
        }
    }

    void put(const key_t &key, const value_t &value) {
        const size_t index = shard_index(key);
        touch(index);
        _shards[index]->put(key, value);
        enforce_budget();
    }

    bool put_new(const key_t &key, const value_t &value) {
        const size_t index = shard_index(key);
        touch(index);
        const bool inserted = _shards[index]->put_new(key, value);
        if (inserted) enforce_budget();
        return inserted;
    }

    std::optional<value_t> get(const key_t &key) {
        const size_t index = shard_index(key);
        touch(index);
        return _shards[index]->get(key);
    }

    bool exists(const key_t &key) const { return shard(key).exists(key); }
    void remove(const key_t &key) { shard(key).remove(key); }

    void clear() {
        for (auto &s : _shards) s->clear();
    }

    // Values of all shards; the cache keeps them.
    std::vector<value_t> values() const {
        std::vector<value_t> result;
        for (auto &s : _shards) {
            auto part = s->values();
            result.insert(result.end(), std::make_move_iterator(part.begin()),
                          std::make_move_iterator(part.end()));
        }
        return result;
    }

    std::vector<value_t> extract_all() {
        std::vector<value_t> result;
        for (auto &s : _shards) {
            auto part = s->extract_all();
            result.insert(result.end(), std::make_move_iterator(part.begin()),
                          std::make_move_iterator(part.end()));
        }
        return result;
    }

    size_t size() const {
        size_t n = 0;
        for (auto &s : _shards) n += s->size();
        return n;
    }

    double get_hit_probability() const {
        size_t hits = 0, accesses = 0;
        for (auto &s : _shards) {
            hits += s->hit_count();
            accesses += s->access_count();
        }
        if (accesses == 0) return 0.0;
        return static_cast<double>(hits) / accesses;
    }

    // A shift moves positions within one file, and the file picks the shard:
    // visiting every shard would cost a lock and a tree walk each on every
    // insert and erase. A range across files still reaches every shard.
    void add_to_range(int64_t addition, const key_t &key_min, const key_t &key_max) {
        if (shard_index(key_min) == shard_index(key_max)) {
            shard(key_min).add_to_range(addition, key_min, key_max);
            return;
        }
        for (auto &s : _shards) s->add_to_range(addition, key_min, key_max);
    }

    // See lru_2q_cache::live_key; the shard is chosen by fallback.
    key_t live_key(const handle &h, const key_t &fallback) const {
        return shard(fallback).live_key(h, fallback);
    }

#ifndef NDEBUG
    std::vector<key_t> debug_keys() const {
        std::vector<key_t> keys;
        for (auto &s : _shards) {
            auto part = s->debug_keys();
            keys.insert(keys.end(), part.begin(), part.end());
        }
        return keys;
    }
#endif

private:
    size_t shard_index(const key_t &key) const { return _selector(key) % _nshards; }
    shard_t &shard(const key_t &key) { return *_shards[shard_index(key)]; }
    const shard_t &shard(const key_t &key) const { return *_shards[shard_index(key)]; }

    void touch(size_t index) {
        _last_use[index].store(_clock.fetch_add(1, std::memory_order_relaxed) + 1,
                               std::memory_order_relaxed);
    }

    void enforce_budget() {
        std::array<bool, kMaxShards> blocked{};
        while (true) {
            size_t total = 0;
            size_t victim = _nshards;
            uint64_t oldest_use = UINT64_MAX;
            for (size_t i = 0; i < _nshards; ++i) {
                const size_t n = _shards[i]->approx_size();
                total += n;
                const uint64_t used = _last_use[i].load(std::memory_order_relaxed);
                if (n != 0 && !blocked[i] && used < oldest_use) {
                    oldest_use = used;
                    victim = i;
                }
            }
            if (total <= _max_size || victim == _nshards) {
                return;
            }
            if (!_shards[victim]->evict_one()) blocked[victim] = true;
        }
    }

    size_t _nshards;
    size_t _max_size;
    shard_selector _selector;
    std::vector<std::unique_ptr<shard_t>> _shards;
    std::unique_ptr<std::atomic<uint64_t>[]> _last_use;
    std::atomic<uint64_t> _clock{0};
};

} // namespace cache

#endif /* _SHARDED_LRU_2Q_CACHE_HPP_INCLUDED_ */
