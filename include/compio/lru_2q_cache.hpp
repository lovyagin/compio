#ifndef _LRU_2Q_CACHE_HPP_INCLUDED_
#define _LRU_2Q_CACHE_HPP_INCLUDED_

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <functional>
#include <list>
#include <iterator>
#include <utility>
#include <stdexcept>
#include <map>
#include <mutex>
#include <optional>
#include <vector>

#include "shiftable_map.hpp"

namespace cache {

// 2Q replacement (Johnson and Shasha, VLDB 1994), full version.
//
// A new entry enters a FIFO queue (A1in). An entry that leaves that queue is
// dropped, but its key is remembered in a ghost queue (A1out). Only an entry
// that comes back while its key is still remembered goes to the main LRU queue
// (Am): it has been referenced again after a pause, which is what tells a
// reused entry from one that is touched a few times in a row and never again.
// Hits inside A1in therefore do not promote.
//
// A1in is meant to take a quarter of the cache and the ghost queue remembers
// half as many keys as there are entries. Nothing is evicted while there is
// room, so a cache that is not full keeps everything.
template <typename key_t, typename value_t, typename comparator = std::less<key_t>>
class lru_2q_cache {
    struct item_info;
    using items_t = shiftable_map<key_t, item_info, comparator>;

public:
    using handle = typename items_t::handle;
    using eviction_guard = std::function<bool(const value_t &)>;
    // Runs under the cache lock with the entry's node when an entry comes in,
    // and with nullptr and its final key when it leaves (removal, eviction,
    // replacement, clear), so that the value can follow its key.
    using placement_hook = std::function<void(const key_t &, value_t &, handle)>;

    lru_2q_cache(size_t max_size, eviction_guard before_evict = {}, placement_hook on_place = {})
        : _max_size(max_size), _hit_count(0), _total_count(0),
          _before_evict(std::move(before_evict)), _on_place(std::move(on_place)) {}

    ~lru_2q_cache() { clear(); }

    void put(const key_t &key, const value_t &value) {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        // The value goes in only after the lookup: a hit would copy it twice.
        auto [h, inserted] = _items.insert(key, item_info{{}, false, {}});
        item_info &info = _items.value_of(h);
        if (!inserted) {
            placed(key, info.value, nullptr);
            info.value = value;
            placed(key, info.value, h);
            if (info.in_main_queue) {
                _main_queue.splice(_main_queue.begin(), _main_queue, info.queue_iter);
            }
            // An entry seen once keeps its place: the queue is FIFO.
            return;
        }
        admit(key, h, value);
    }

    // Leaves an entry that is already there as it is.
    bool put_new(const key_t &key, const value_t &value) {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        auto [h, inserted] = _items.insert(key, item_info{{}, false, {}});
        if (inserted) admit(key, h, value);
        return inserted;
    }

private:
    void admit(const key_t &key, handle h, const value_t &value) {
        item_info &info = _items.value_of(h);
        info.value = value;
        auto ghost = _ghost_map.find(key);
        const bool returning = ghost != _ghost_map.end();
        info.in_main_queue = returning;
        if (returning) {
            _ghost_queue.erase(ghost->second);
            _ghost_map.erase(ghost);
            _main_queue.push_front(h);
            info.queue_iter = _main_queue.begin();
        } else {
            _in_queue.push_back(h);
            info.queue_iter = std::prev(_in_queue.end());
        }
        placed(key, info.value, h);

        while (_items.size() > _max_size) {
            if (!evict_one_locked()) break;
        }
        _approx_size.store(_items.size(), std::memory_order_relaxed);
    }

public:

    // The guard runs under the cache lock before removal. A rejected entry
    // stays resident; the budget becomes soft when every candidate is rejected.
    bool evict_one() {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        const bool evicted = evict_one_locked();
        _approx_size.store(_items.size(), std::memory_order_relaxed);
        return evicted;
    }

    // Size as of the last change, readable without taking the cache lock.
    size_t approx_size() const { return _approx_size.load(std::memory_order_relaxed); }

    std::optional<value_t> get(const key_t &key) {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        ++_total_count;
        handle h = _items.find(key);
        if (!h) {
            return std::nullopt;
        }

        ++_hit_count;
        item_info &info = _items.value_of(h);
        if (info.in_main_queue) {
            _main_queue.splice(_main_queue.begin(), _main_queue, info.queue_iter);
        }
        return info.value;
    }

    bool exists(const key_t &key) const {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        return _items.find(key) != nullptr;
    }

    void remove(const key_t &key) {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        handle h = _items.find(key);
        if (!h) {
            throw std::range_error("There is no such key in cache");
        }
        drop(h);
        _approx_size.store(_items.size(), std::memory_order_relaxed);
    }

    void clear() {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        clear_locked();
    }

    // Values in the order extract_all() returns them; the cache keeps them.
    std::vector<value_t> values() const {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        return values_locked();
    }

    std::vector<value_t> extract_all() {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        std::vector<value_t> result = values_locked();
        clear_locked();
        return result;
    }

    size_t size() const {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        return _items.size();
    }

    double get_hit_probability() const {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        if (_total_count == 0) return 0.0;
        return static_cast<double>(_hit_count) / _total_count;
    }

    // Raw counters (used to aggregate hit-rate across sharded caches).
    size_t hit_count() const {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        return _hit_count;
    }
    size_t access_count() const {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        return _total_count;
    }

    // Moves the keys in [key_min, key_max] without visiting the entries. The
    // range must not pass a key outside it.
    void add_to_range(int64_t addition, const key_t &key_min, const key_t &key_max) {
        std::lock_guard<std::recursive_mutex> lock(_mutex);

        // The keys in the range are about to mean something else, so what is
        // remembered about them no longer applies.
        for (auto ghost = _ghost_map.lower_bound(key_min); ghost != _ghost_map.end() && !_ghost_map.key_comp()(key_max, ghost->first);) {
            _ghost_queue.erase(ghost->second);
            ghost = _ghost_map.erase(ghost);
        }
        _items.add_to_range(addition, key_min, key_max);
    }

    // The key of the entry at h, or fallback when h is nullptr. Both are read
    // under the cache lock, which is where the placement hook changes them.
    key_t live_key(const handle &h, const key_t &fallback) const {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        return h ? _items.key_of(h) : fallback;
    }

#ifndef NDEBUG
    /// Debug helper: return a copy of all keys currently in the cache (for debug printing).
    std::vector<key_t> debug_keys() const {
        std::lock_guard<std::recursive_mutex> lock(_mutex);
        std::vector<key_t> keys;
        keys.reserve(_items.size());
        for (handle h : _in_queue) {
            keys.push_back(_items.key_of(h));
        }
        for (handle h : _main_queue) {
            keys.push_back(_items.key_of(h));
        }
        return keys;
    }
#endif

private:
    struct item_info {
        value_t value;
        bool in_main_queue;
        typename std::list<handle>::iterator queue_iter;
    };

    void placed(const key_t &key, value_t &value, handle h) {
        if (_on_place) _on_place(key, value, h);
    }

    // The final key is read before the node goes: after that nothing holds
    // the additions still owed to it.
    key_t drop(handle h) {
        item_info &info = _items.value_of(h);
        const key_t key = _items.key_of(h);
        placed(key, info.value, nullptr);
        (info.in_main_queue ? _main_queue : _in_queue).erase(info.queue_iter);
        _items.erase(h);
        return key;
    }

    void clear_locked() {
        if (_on_place) {
            _items.for_each([this](const key_t &key, item_info &info) { _on_place(key, info.value, nullptr); });
        }
        _items.clear();
        _in_queue.clear();
        _main_queue.clear();
        _ghost_map.clear();
        _ghost_queue.clear();
        _approx_size.store(0, std::memory_order_relaxed);
    }

    // First the entries seen once (oldest first), then the main queue (most
    // recently used first).
    std::vector<value_t> values_locked() const {
        std::vector<value_t> result;
        result.reserve(_items.size());
        for (handle h : _in_queue) {
            result.push_back(_items.value_of(h).value);
        }
        for (handle h : _main_queue) {
            result.push_back(_items.value_of(h).value);
        }
        return result;
    }

    // The cache may be one shard of a shared budget, so its own share is not
    // known in advance: the quarter is taken of what it holds at the moment.
    bool evict_one_locked() {
        const bool from_in_queue = _main_queue.empty() || _in_queue.size() * 4 > _items.size();
        auto evict_in = [&]() {
            for (handle h : _in_queue) {
                if (_before_evict && !_before_evict(_items.value_of(h).value)) continue;
                remember(drop(h));
                return true;
            }
            return false;
        };
        auto evict_main = [&]() {
            for (auto it = _main_queue.rbegin(); it != _main_queue.rend(); ++it) {
                if (_before_evict && !_before_evict(_items.value_of(*it).value)) continue;
                drop(*it);
                return true;
            }
            return false;
        };
        return from_in_queue ? (evict_in() || evict_main()) : (evict_main() || evict_in());
    }

    void remember(const key_t &key) {
        const size_t limit = std::min(_max_size / 2, std::max<size_t>(_items.size() / 2, kMinGhostKeys));
        if (limit == 0) {
            return;
        }
        _ghost_queue.push_back(key);
        _ghost_map[key] = --_ghost_queue.end();
        while (_ghost_queue.size() > limit) {
            _ghost_map.erase(_ghost_queue.front());
            _ghost_queue.pop_front();
        }
    }

    static constexpr size_t kMinGhostKeys = 16;

    items_t _items;
    std::list<handle> _in_queue;    // A1in: FIFO, values held
    std::list<handle> _main_queue;  // Am: LRU, values held
    std::list<key_t> _ghost_queue;  // A1out: FIFO, keys only
    std::map<key_t, typename std::list<key_t>::iterator, comparator> _ghost_map;

    size_t _max_size;
    size_t _hit_count;
    size_t _total_count;
    std::atomic<size_t> _approx_size{0};
    eviction_guard _before_evict;
    placement_hook _on_place;
    mutable std::recursive_mutex _mutex;
};

} // namespace cache

#endif /* _LRU_2Q_CACHE_HPP_INCLUDED_ */
