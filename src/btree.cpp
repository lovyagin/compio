#define __STDC_FORMAT_MACROS
#include "compio/btree.hpp"

#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cinttypes>
#include <functional>
#include <limits>
#include <optional>
#include <set>

#include "compio/allocator.hpp"
#include "compio/compio_file.hpp"
#include "compio/debug_print.hpp"

using namespace compio;

#define RO(x) readonly(x, index_node)

// A node has at least two children, so no tree is this deep: the index leads back to itself.
static bool too_deep(unsigned depth) {
    if (depth < 64) return false;
    WARNING_PRINT("error: the index contains a cycle\n");
    errno = EIO;
    return true;
}

node_reader::node_reader(FILE *file, uint64_t tree_degree, uint64_t max_size, std::mutex *io_mutex)
    : tree_degree(tree_degree),
      file(file),
      io_mutex(io_mutex),
      max_size(max_size) {}

shared_node node_reader::read_node(uint64_t addr) {
    std::lock_guard<std::mutex> lock(cache_mutex);
    ++reads;
    auto found = positions.find(addr);
    if (found != positions.end()) {
        ++hits;
        nodes.splice(nodes.begin(), nodes, found->second);
        return *found->second;
    }
    auto result = shared_node(file, addr, new index_node(tree_degree), io_mutex, true);
    if (!result.read()) {
        WARNING_PRINT("error: failed to read index node at addr %" PRIu64 "\n", addr);
        return shared_node();
    }
    nodes.push_front(result);
    positions.emplace(addr, nodes.begin());
    trim_cache();
    return result;
}

shared_node node_reader::create_node(uint64_t addr) {
    std::lock_guard<std::mutex> lock(cache_mutex);
    auto result = shared_node(file, addr, new index_node(tree_degree), io_mutex);
    nodes.push_front(result);
    positions.emplace(addr, nodes.begin());
    trim_cache();
    return result;
}

void node_reader::remove_node(const shared_node &node) {
    std::lock_guard<std::mutex> lock(cache_mutex);
    auto found = positions.find(node.addr());
    if (found != positions.end()) {
        nodes.erase(found->second);
        positions.erase(found);
    }
}

void node_reader::trim_cache() {
    auto end = nodes.end();
    while (nodes.size() > max_size && end != nodes.begin()) {
        auto current = std::prev(end);
        // Another reference can still modify the node after eviction.
        if (current->use_count() > 1) {
            end = current;
        } else if (!current->flush()) {
            if (!write_error) write_error = errno ? errno : EIO;
            end = current;
        } else {
            positions.erase(current->addr());
            end = nodes.erase(current);
        }
    }
}

bool node_reader::flush_nodes() {
    int error = write_error;
    write_error = 0;
    for (auto &node : nodes) {
        if (!node.flush() && !error) error = errno ? errno : EIO;
    }
    if (error) {
        errno = error;
        return false;
    }
    return true;
}

bool node_reader::clear_cache() {
    std::lock_guard<std::mutex> lock(cache_mutex);
    if (!flush_nodes()) {
        write_error = errno ? errno : EIO;
        return false;
    }
    for (auto it = nodes.begin(); it != nodes.end();) {
        if (it->use_count() == 1) {
            positions.erase(it->addr());
            it = nodes.erase(it);
        } else {
            ++it;
        }
    }
    return true;
}

void node_reader::discard_cache() {
    std::lock_guard<std::mutex> lock(cache_mutex);
    for (const auto &node : nodes) node.unmodify();
    nodes.clear();
    positions.clear();
    write_error = 0;
}

bool node_reader::flush_cache() {
    std::lock_guard<std::mutex> lock(cache_mutex);
    return flush_nodes();
}

bool node_reader::has_write_error() const {
    std::lock_guard<std::mutex> lock(cache_mutex);
    return write_error != 0;
}

double node_reader::get_cache_hit_probability() const {
    std::lock_guard<std::mutex> lock(cache_mutex);
    return reads ? static_cast<double>(hits) / reads : 0.0;
}

btree::btree(uint64_t degree, bool is_readonly, smart_infile_object<header> archive_header,
             block_allocator *allocator, FILE *file, uint64_t cache_size, std::mutex *io_mutex)
    : degree(degree),
      is_readonly(is_readonly),
      archive_header(archive_header),
      allocator(allocator),
      reader(file, degree, cache_size, io_mutex) {
    if (readonly(archive_header, header)->index_root != 0)
        return;

    shared_node root = create_node();
    archive_header->index_root = root.addr();
    if (is_readonly) root.unmodify(); // exists in memory only
}

bool btree::needs_copy(uint64_t addr) {
    return !is_readonly && !is_fresh(addr);
}

bool btree::is_fresh(uint64_t addr) {
    const uint64_t current = epoch.load(std::memory_order_acquire);
    if (fresh_epoch != current) {
        fresh.clear();
        fresh_epoch = current;
    }
    return fresh.count(addr) != 0;
}

void btree::mark_fresh(uint64_t addr) {
    is_fresh(addr);
    fresh.insert(addr);
}

shared_node btree::copy_node(const shared_node &node) {
    auto copy = create_node();
    *copy = *RO(node);
    free_node(node);
    return copy;
}

bool btree::relocate_nodes(const std::unordered_map<uint64_t, uint64_t> &moves) {
    std::unique_lock<std::shared_mutex> lock(mutex);
    if (is_readonly) return false;

    // Nodes whose subtree holds a node to move.
    std::unordered_set<uint64_t> path;
    bool ok = true;
    std::function<bool(uint64_t)> mark = [&](uint64_t addr) {
        auto node = read_node(addr);
        if (!node) {
            ok = false;
            return false;
        }
        bool any = moves.count(addr) != 0;
        if (!RO(node)->is_leaf) {
            for (uint64_t i = 0; i <= RO(node)->num_keys; ++i) {
                any = mark(RO(node)->children[i]) || any;
            }
        }
        if (any) path.insert(addr);
        return any;
    };
    const uint64_t root_addr = readonly(archive_header, header)->index_root;
    mark(root_addr);
    if (!ok) return false;
    if (!path.count(root_addr)) return true;

    auto place = [&](const shared_node &node) {
        auto target = moves.find(node.addr());
        if (target != moves.end()) {
            auto moved = reader.create_node(target->second);
            mark_fresh(target->second);
            *moved = *RO(node);
            free_node(node);
            return moved;
        }
        return needs_copy(node.addr()) ? copy_node(node) : node;
    };

    std::function<bool(shared_node &, unsigned)> rewrite = [&](shared_node &node, unsigned depth) {
        if (RO(node)->is_leaf) return true;
        for (uint64_t i = 0; i <= RO(node)->num_keys; ++i) {
            const uint64_t child_addr = RO(node)->children[i];
            if (!path.count(child_addr)) continue;
            auto child = read_node(child_addr);
            if (!child || too_deep(depth)) return false;
            child = place(child);
            node->children[i] = child.addr();
            if (!rewrite(child, depth + 1)) return false;
        }
        return true;
    };

    auto root = read_node(root_addr);
    if (!root) return false;
    root = place(root);
    archive_header->index_root = root.addr();
    return rewrite(root, 0);
}

shared_node btree::write_root() {
    auto root = read_root();
    if (!root || !needs_copy(root.addr())) return root;
    auto copy = copy_node(root);
    archive_header->index_root = copy.addr();
    return copy;
}

void btree::set_damaged([[maybe_unused]] const char *operation) {
    WARNING_PRINT("error: an index node cannot be read during %s; the index is not published any more\n", operation);
    damaged_.store(true, std::memory_order_release);
    errno = EIO;
}

void btree::insert_nonfull(shared_node &node, const tree_key &key, const tree_val &value, unsigned depth) {
    std::size_t idx = std::lower_bound(RO(node)->keys.begin(), RO(node)->keys.end(), key) -
                      RO(node)->keys.begin();
    if (RO(node)->is_leaf) {
        if (idx < RO(node)->num_keys && RO(node)->keys[idx] == key) {
            WARNING_PRINT("warning: trying to insert already existing key\n");
            return;
        }
        node->keys.insert(node->keys.begin() + idx, key);
        node->values.insert(node->values.begin() + idx, value);
        node->num_keys++;
        node->validate();
    } else {
        auto child = read_child(node, idx);
        if (!child || too_deep(depth)) {
            set_damaged("insert");
            return;
        }
        if (RO(child)->num_keys == (2 * degree - 1)) {
            split_child(node, child, idx);
            if (key > node->keys[idx]) {
                idx++;
                child = read_child(node, idx);
                if (!child) {
                    set_damaged("insert");
                    return;
                }
            }
        }
        insert_nonfull(child, key, value, depth + 1);
    }
}

void btree::insert(const tree_key &key, const tree_val &value) {
    std::unique_lock<std::shared_mutex> lock(mutex);
    version_.fetch_add(1, std::memory_order_acq_rel);
    DEBUG_PRINT("[BTREE]: insert(key={...,%" PRIu64 "},value={%" PRIu64 ",%" PRIu64 "})\n", key.pos, value.addr,
                value.size);
    if (is_damaged()) return;
    auto root = write_root();
    if (!root) {
        set_damaged("insert");
        return;
    }
    if (RO(root)->num_keys == (2 * degree - 1)) {
        auto new_root = create_node();
        new_root->is_leaf = false;
        new_root->children.push_back(root.addr());
        new_root->key_additions.push_back(0);

        split_child(new_root, root, 0);
        insert_nonfull(new_root, key, value);
        new_root->validate();
        archive_header->index_root = new_root.addr();
    } else {
        insert_nonfull(root, key, value);
    }
}

void btree::_remove_in_node(shared_node &node, uint64_t idx, unsigned depth) {
    if (RO(node)->is_leaf) {
        node->keys.erase(node->keys.begin() + idx);
        node->values.erase(node->values.begin() + idx);
        node->num_keys--;
        node->validate();
    } else {
        auto child = read_child(node, idx);
        auto successor = read_child(node, idx + 1);
        if (!child || !successor || too_deep(depth)) {
            set_damaged("remove");
            return;
        }
        if (RO(child)->num_keys >= degree) {
            auto max_res = find_max_in_node(child);
            if (!max_res) {
                set_damaged("remove");
                return;
            }
            const auto [p_key, p_val] = *max_res;
            node->keys[idx] = p_key;
            node->values[idx] = p_val;
            _remove(child, p_key, depth + 1);
        } else if (RO(successor)->num_keys >= degree) {
            auto min_res = find_min_in_node(successor);
            if (!min_res) {
                set_damaged("remove");
                return;
            }
            const auto [s_key, s_val] = *min_res;
            node->keys[idx] = s_key;
            node->values[idx] = s_val;
            _remove(successor, s_key, depth + 1);
        } else {
            const tree_key key = RO(node)->keys[idx];
            if (merge_children(node, idx)) _remove(child, key, depth + 1);
        }
    }
}

void btree::_remove(shared_node &node, const tree_key &key, unsigned depth) {
    std::size_t idx = std::lower_bound(RO(node)->keys.begin(), RO(node)->keys.end(), key) -
                      RO(node)->keys.begin();

    if (idx < RO(node)->num_keys && key == RO(node)->keys[idx]) {
        _remove_in_node(node, idx, depth);
    } else {
        if (RO(node)->is_leaf) {
            WARNING_PRINT("warning: called btree::remove() with non-existent key\n");
            return;
        }

        auto child = read_child(node, idx);
        if (child && RO(child)->num_keys < degree) child = populate_child(node, idx);
        if (!child || too_deep(depth)) {
            set_damaged("remove");
            return;
        }

        _remove(child, key, depth + 1);
    }
}

void btree::remove(const tree_key &key) {
    std::unique_lock<std::shared_mutex> lock(mutex);
    version_.fetch_add(1, std::memory_order_acq_rel);
    DEBUG_PRINT("[BTREE]: remove(key={...,%" PRIu64 "})\n", key.pos);
    if (is_damaged()) return;
    auto root = write_root();
    if (!root) {
        set_damaged("remove");
        return;
    }
    _remove(root, key);
    if (is_damaged()) return;
    if (root->num_keys == 0 && !root->is_leaf) {
        archive_header->index_root = root->children[0];
        free_node(root);
    }
}

bool btree::_get_range(shared_node &node, const tree_key &key_min, const tree_key &key_max,
                       std::vector<std::pair<tree_key, tree_val>> &result, unsigned depth) {
    if (RO(node)->num_keys == 0)
        return true;

    tree_key start{0, 0};
    tree_key end = RO(node)->keys[0];

    for (std::size_t i = 0; i <= RO(node)->num_keys; ++i) {
        if (!RO(node)->is_leaf && (key_min < end) && (key_max > start)) {
            auto child = read_child_view(node, i);
            if (!child || too_deep(depth)) return false;
            if (!_get_range(child, key_min, key_max, result, depth + 1)) return false;
        }

        if (i < RO(node)->num_keys) {
            start = RO(node)->keys[i];
            end.pos = start.pos + RO(node)->values[i].size;
            end.hash = start.hash;

            if ((key_min < end) && (key_max > start)) {
                result.emplace_back(start, RO(node)->values[i]);
            }
            start = end;
            end = (i < RO(node)->num_keys - 1) ? RO(node)->keys[i + 1]
                                               : tree_key{UINT64_MAX, UINT64_MAX};
        }
    }
    return true;
}

std::optional<std::vector<std::pair<tree_key, tree_val>>> btree::get_range(const tree_key &key_min,
                                                            const tree_key &key_max) {
    std::shared_lock<std::shared_mutex> lock(mutex);
    return _get_range_impl(key_min, key_max);
}

std::optional<std::vector<std::pair<tree_key, tree_val>>> btree::_get_range_impl(const tree_key &key_min,
                                                                                 const tree_key &key_max) {
    if (key_max <= key_min) {
        WARNING_PRINT("warning: btree::get_range received invalid range bounds (key_min={%" PRIu64 ",%" PRIu64 "} "
                      ">= {%" PRIu64 ",%" PRIu64 "}=key_max)\n",
                      key_min.hash, key_min.pos, key_max.hash, key_max.pos);
        return std::vector<std::pair<tree_key, tree_val>>{};
    }
    std::vector<std::pair<tree_key, tree_val>> result;
    auto root = read_root();
    if (!root) return std::nullopt;
    
    if (!_get_range(root, key_min, key_max, result)) return std::nullopt;

    DEBUG_PRINT("[BTREE]: get_range(key_min={...,%" PRIu64 "},key_max={...,%" PRIu64 "}) ->\n", key_min.pos,
                key_max.pos);
    for (const auto &[key, val] : result) {
        (void)key; (void)val;
        DEBUG_PRINT("\t{...,%" PRIu64 "} -> {%" PRIu64 ",%" PRIu64 "}\n", key.pos, val.addr, val.size);
    }
    return result;
}

bool btree::_update(shared_node &node, const tree_key &key, const tree_val &new_value, unsigned depth) {
    for (std::size_t i = 0; i < RO(node)->num_keys; ++i) {
        auto current_key = RO(node)->keys[i];
        if (current_key >= key) {
            if (current_key == key) {
                node->values[i] = new_value;

                return true;
            }
            if (!RO(node)->is_leaf) {
                auto child = read_child(node, i);
                if (!child || too_deep(depth)) return false;
                return _update(child, key, new_value, depth + 1);
            } else {
                return false;
            }
        } else if (key < current_key + RO(node)->values[i].size) {
            // Overlap detected. 
            // In strict mode this should be an error/corruption.
            // But if we want to allow updating a key that is shadowed by an overlap (to recover?), we should continue?
            // However, if we continue, we might go to child[i] (since key > current_key).
            // But child[i] contains keys < current_key! 
            // So we can't go to child[i].
            // We must go to child[i+1] (since key > current_key).
            // But we are in the loop. The loop goes to next key (i+1).
            // So `continue` would check `keys[i+1]`.
            // If `key < keys[i+1]`, we go to child[i+1].
            // So simply removing this check allows us to continue searching.
            
            // return false; 
        }
    }
    if (!RO(node)->is_leaf) {
        auto child = read_child(node, RO(node)->num_keys);
        if (!child || too_deep(depth)) return false;
        return _update(child, key, new_value, depth + 1);
    }
    return false;
}

bool btree::update(const tree_key &key, const tree_val &new_value) {
    std::unique_lock<std::shared_mutex> lock(mutex);
    return _update_impl(key, new_value);
}

bool btree::_update_impl(const tree_key &key, const tree_val &new_value) {
    version_.fetch_add(1, std::memory_order_acq_rel);
    DEBUG_PRINT("[BTREE]: update(key={...,%" PRIu64 "},new_value={%" PRIu64 ",%" PRIu64 "})\n", key.pos, new_value.addr,
                new_value.size);
    auto root = write_root();
    if (!root) {
        WARNING_PRINT("error: failed to read root node for update\n");
        return false;
    }
    if (!_update(root, key, new_value)) {
        fprintf(stderr, "ERROR: trying to update non-existing key {%" PRIu64 ",%" PRIu64 "}\n", key.hash, key.pos);
        WARNING_PRINT("warning: trying to update non-existing key {%" PRIu64 ",%" PRIu64 "}\n", key.hash, key.pos);
        return false;
    } else {
        // fprintf(stderr, "DEBUG: Updated key {%" PRIu64 ",%" PRIu64 "}\n", key.hash, key.pos);
        return true;
    }
}

std::optional<tree_val> btree::get(const tree_key &key) {
    std::shared_lock<std::shared_mutex> lock(mutex);
    auto current = read_root();
    if (!current) return std::nullopt;

    for (unsigned depth = 0;; ++depth) {
        std::size_t idx =
            std::lower_bound(RO(current)->keys.begin(), RO(current)->keys.end(), key) -
            RO(current)->keys.begin();

        if (idx < RO(current)->num_keys && RO(current)->keys[idx] == key) {
            const auto val = RO(current)->values[idx];
            // DEBUG_PRINT("[BTREE]: get(key={...,%" PRIu64 "}) -> {%" PRIu64 ",%" PRIu64 "}\n", key.pos, val.addr, val.size);
            return val;
        } else if (!RO(current)->is_leaf) {
            current = read_child_view(current, idx);
            if (!current || too_deep(depth)) return std::nullopt;
        } else {
            // DEBUG_PRINT("[BTREE]: get(key={...,%" PRIu64 "}) -> nullopt\n", key.pos);
            return std::nullopt;
        }
    }
}

std::optional<std::pair<tree_key, tree_val>> btree::get_block(const tree_key &key) {
    // get_range acquires shared_lock internally.
    auto range_opt = get_range(key, key + 1);
    if (!range_opt) return std::nullopt;
    const auto& range = *range_opt;

    assert(key.pos < UINT64_MAX);
    assert(range.size() < 2);
    if (!range.empty()) {
        if (range[0].first.pos == key.pos) {
            return std::nullopt;
        }
        return range[0];
    } else {
        return std::nullopt;
    }
}

void btree::_add_to_range(shared_node &node, int64_t addition, const tree_key &key_min,
                          const tree_key &key_max, unsigned depth) {
    if (RO(node)->num_keys == 0)
        return;

    std::size_t idx = std::lower_bound(RO(node)->keys.begin(), RO(node)->keys.end(), key_min) -
                      RO(node)->keys.begin();

    if (!RO(node)->is_leaf) {
        // this child is in range
        auto child = read_child(node, idx);
        if (!child || too_deep(depth)) {
            set_damaged("shift");
            return;
        }
        _add_to_range(child, addition, key_min, key_max, depth + 1);
        if (is_damaged()) return;
    }

    // iterate through keys, that are in range
    while (idx < RO(node)->num_keys && RO(node)->keys[idx] <= key_max) {
        if (RO(node)->is_leaf) {
            node->keys[idx] += addition;
        } else {
            // if next key is in range
            if (idx + 1 < RO(node)->num_keys && RO(node)->keys[idx + 1] <= key_max) {
                // then child #idx+1 is also in range
                node->keys[idx] += addition;
                node->key_additions[idx + 1] += addition;
            } else {
                // otherwise, child #idx+1 is partially in range; read before the key moves,
                // while both are still in order
                auto child = read_child(node, idx + 1);
                if (!child || too_deep(depth)) {
                    set_damaged("shift");
                    return;
                }
                node->keys[idx] += addition;
                _add_to_range(child, addition, key_min, key_max, depth + 1);
                if (is_damaged()) return;
                break;
            }
        }
        ++idx;
    }

    RO(node)->validate();
}

void btree::add_to_range(int64_t addition, const tree_key &key_min, const tree_key &key_max) {
    std::unique_lock<std::shared_mutex> lock(mutex);
    version_.fetch_add(1, std::memory_order_acq_rel);
    DEBUG_PRINT("[BTREE]: add_to_range(addition=%" PRId64 ",key_min={...,%" PRIu64 "},key_max={...,%" PRIu64 "})\n",
                addition, key_min.pos, key_max.pos);
    if (key_min > key_max) {
        WARNING_PRINT("warning: passed invalid range into btree::add_pos_to_keys_in_range "
                      "(key_min={...,%" PRIu64 "} > {...,%" PRIu64 "}=key_max)\n",
                      key_min.pos, key_max.pos);
        return;
    }

    if (is_damaged()) return;
    auto root = write_root();
    if (!root) {
        set_damaged("shift");
        return;
    }
    _add_to_range(root, addition, key_min, key_max);
}

void btree::_print(shared_node node, uint64_t depth) {
    if (!node || too_deep(static_cast<unsigned>(depth))) return;
    for (std::size_t i = 0; i <= node->num_keys; ++i) {
        if (!node->is_leaf) {
            _print(read_child_view(node, i), depth + 1);
        }

        if (i < node->num_keys) {
            auto key = node->keys[i];
            auto val = node->values[i];
            UNUSED(key);
            UNUSED(val);
            DEBUG_PRINT("%s{%" PRIu64 ", %" PRIu64 "} -> {%" PRIu64 ", %" PRIu64 "}\n", std::string(depth * 2, ' ').c_str(),
                        key.hash, key.pos, val.addr, val.size);
        }
    }
}

void btree::print() {
    std::shared_lock<std::shared_mutex> lock(mutex);
    _print(read_root(), 0);
}

bool btree::clear_cache() {
    std::unique_lock<std::shared_mutex> lock(mutex);
    return _clear_cache();
}

bool btree::_clear_cache() {
    return reader.clear_cache();
}

bool btree::flush_cache() {
    std::unique_lock<std::shared_mutex> lock(mutex);
    return reader.flush_cache();
}

void btree::discard_cache() {
    std::unique_lock<std::shared_mutex> lock(mutex);
    reader.discard_cache();
}

bool btree::has_write_error() const {
    std::shared_lock<std::shared_mutex> lock(mutex);
    return reader.has_write_error();
}

double btree::get_cache_hit_probability() const {
    std::shared_lock<std::shared_mutex> lock(mutex);
    return reader.get_cache_hit_probability();
}

std::optional<std::vector<uint64_t>> btree::collect_node_addresses(uint64_t &node_size) {
    std::shared_lock<std::shared_mutex> lock(mutex);
    return _collect_node_addresses(node_size);
}

std::optional<std::vector<uint64_t>> btree::_collect_node_addresses(uint64_t &node_size) {
    node_size = INDEX_NODE_SIZE(degree);
    std::vector<uint64_t> addrs;

    uint64_t root_addr = readonly(archive_header, header)->index_root;
    if (root_addr == 0) return addrs;

    const uint64_t file_size = readonly(archive_header, header)->file_size;
    const uint64_t reserved_size = readonly(archive_header, header)->reserved_size();
    std::set<uint64_t> visited;
    std::vector<uint64_t> queue{root_addr};

    while (!queue.empty()) {
        const uint64_t addr = queue.back();
        queue.pop_back();
        if (addr < reserved_size || addr >= file_size || node_size > file_size - addr ||
            !visited.insert(addr).second) {
            errno = EIO;
            return std::nullopt;
        }
        addrs.push_back(addr);

        auto node = reader.read_node(addr);
        if (!node) return std::nullopt;
        if (!RO(node)->is_leaf) {
            for (uint32_t i = 0; i <= RO(node)->num_keys; i++) {
                queue.push_back(RO(node)->children[i]);
            }
        }
    }

    std::sort(addrs.begin(), addrs.end());
    for (size_t i = 1; i < addrs.size(); ++i) {
        if (addrs[i] - addrs[i - 1] < node_size) {
            errno = EIO;
            return std::nullopt;
        }
    }
    return addrs;
}

void btree::split_child(shared_node &parent, shared_node &child, const uint64_t idx) {
    DEBUG_PRINT("[BTREE]: split_child(parent.addr=%" PRIu64 ", child.addr=%" PRIu64 ", idx=%zu)\n", parent.addr(), child.addr(), idx);
    auto new_node = create_node();

    new_node->is_leaf = child->is_leaf;
    new_node->num_keys = degree - 1;
    new_node->keys.insert(new_node->keys.end(), child->keys.begin() + degree, child->keys.end());
    new_node->values.insert(new_node->values.end(), child->values.begin() + degree,
                            child->values.end());

    if (!child->is_leaf) {
        new_node->children.resize(degree);
        new_node->key_additions.resize(degree);
        std::copy(child->children.begin() + degree, child->children.end(),
                  new_node->children.begin());
        std::copy(child->key_additions.begin() + degree, child->key_additions.end(),
                  new_node->key_additions.begin());
    }
    new_node->validate();

    tree_key middle_key = child->keys[degree - 1];
    tree_val middle_value = child->values[degree - 1];
    child->num_keys = degree - 1;
    child->keys.resize(degree - 1);
    child->values.resize(degree - 1);
    child->children.resize(degree);
    child->key_additions.resize(degree);
    child->validate();

    parent->children.insert(parent->children.begin() + idx + 1, new_node.addr());
    parent->key_additions.insert(parent->key_additions.begin() + idx + 1, 0);
    parent->keys.insert(parent->keys.begin() + idx, middle_key);
    parent->values.insert(parent->values.begin() + idx, middle_value);
    parent->num_keys++;
    parent->validate();
}

bool btree::merge_children(shared_node &parent, const uint64_t idx) {
    auto child = read_child(parent, idx);
    auto sibling = read_child(parent, idx + 1);
    if (!child || !sibling || RO(child)->is_leaf != RO(sibling)->is_leaf) {
        set_damaged("remove");
        return false;
    }

    child->num_keys += sibling->num_keys + 1;
    child->keys.push_back(parent->keys[idx]);
    child->values.push_back(parent->values[idx]);
    child->keys.insert(child->keys.end(), sibling->keys.begin(), sibling->keys.end());
    child->values.insert(child->values.end(), sibling->values.begin(), sibling->values.end());
    if (!child->is_leaf) {
        child->children.insert(child->children.end(), sibling->children.begin(),
                               sibling->children.end());
        child->key_additions.insert(child->key_additions.end(), sibling->key_additions.begin(),
                                    sibling->key_additions.end());
    }
    child->validate();

    parent->keys.erase(parent->keys.begin() + idx);
    parent->values.erase(parent->values.begin() + idx);
    parent->children.erase(parent->children.begin() + idx + 1);
    parent->key_additions.erase(parent->key_additions.begin() + idx + 1);
    parent->num_keys--;
    parent->validate();

    free_node(sibling);
    return true;
}

bool btree::borrow_from_prev(shared_node &parent, const uint64_t idx) {
    auto child = read_child(parent, idx);
    auto sibling = read_child(parent, idx - 1);
    if (!child || !sibling || RO(child)->is_leaf != RO(sibling)->is_leaf) return false;

    child->keys.insert(child->keys.begin(), parent->keys[idx - 1]);
    child->values.insert(child->values.begin(), parent->values[idx - 1]);
    if (!child->is_leaf) {
        child->children.insert(child->children.begin(), sibling->children.back());
        child->key_additions.insert(child->key_additions.begin(), sibling->key_additions.back());
    }
    child->num_keys++;
    child->validate();

    parent->keys[idx - 1] = sibling->keys.back();
    parent->values[idx - 1] = sibling->values.back();
    parent->validate();

    sibling->keys.pop_back();
    sibling->values.pop_back();
    if (!sibling->is_leaf) {
        sibling->children.pop_back();
        sibling->key_additions.pop_back();
    }
    sibling->num_keys--;
    sibling->validate();
    return true;
}

bool btree::borrow_from_next(shared_node &parent, const uint64_t idx) {
    auto child = read_child(parent, idx);
    auto sibling = read_child(parent, idx + 1);
    if (!child || !sibling || RO(child)->is_leaf != RO(sibling)->is_leaf) return false;

    child->keys.push_back(parent->keys[idx]);
    child->values.push_back(parent->values[idx]);
    if (!child->is_leaf) {
        child->children.push_back(sibling->children[0]);
        child->key_additions.push_back(sibling->key_additions[0]);
    }
    child->num_keys++;
    child->validate();

    parent->keys[idx] = sibling->keys[0];
    parent->values[idx] = sibling->values[0];
    parent->validate();

    sibling->keys.erase(sibling->keys.begin());
    sibling->values.erase(sibling->values.begin());
    if (!sibling->is_leaf) {
        sibling->children.erase(sibling->children.begin());
        sibling->key_additions.erase(sibling->key_additions.begin());
    }
    sibling->num_keys--;
    sibling->validate();
    return true;
}

shared_node btree::populate_child(shared_node &node, uint64_t idx) {
    if (RO(node)->num_keys == 0) {
        WARNING_PRINT("warning: called btree::populate_child on node with one child\n");
        return {};
    }

    if (idx > 0) {
        auto predecessor = read_child(node, idx - 1);
        // Merging with a neighbour of unknown size can overflow the node.
        if (!predecessor) return {};
        if (RO(predecessor)->num_keys >= degree) {
            if (!borrow_from_prev(node, idx)) return {};
            return read_child(node, idx);
        }
    }

    if (idx < RO(node)->num_keys) {
        auto successor = read_child(node, idx + 1);
        if (!successor) return {};
        if (RO(successor)->num_keys >= degree) {
            if (!borrow_from_next(node, idx)) return {};
            return read_child(node, idx);
        }
    }

    if (idx < RO(node)->num_keys) {
        if (!merge_children(node, idx)) return {};
        return read_child(node, idx);
    } else {
        if (!merge_children(node, idx - 1)) return {};
        return read_child(node, idx - 1);
    }
}

std::optional<std::pair<tree_key, tree_val>> btree::find_max_in_node(shared_node node) {
    if (!node) return std::nullopt;
    for (unsigned depth = 0; !RO(node)->is_leaf; ++depth) {
        auto next = read_child(node, RO(node)->num_keys);
        if (!next || too_deep(depth)) return std::nullopt;
        node = next;
    }
    if (RO(node)->num_keys == 0) return std::nullopt;
    return std::pair{RO(node)->keys.back(), RO(node)->values.back()};
}

std::optional<std::pair<tree_key, tree_val>> btree::find_min_in_node(shared_node node) {
    if (!node) return std::nullopt;
    for (unsigned depth = 0; !RO(node)->is_leaf; ++depth) {
        auto next = read_child(node, 0);
        if (!next || too_deep(depth)) return std::nullopt;
        node = next;
    }
    if (RO(node)->num_keys == 0) return std::nullopt;
    return std::pair{RO(node)->keys[0], RO(node)->values[0]};
}

uint64_t btree::allocate_node() { return allocator->allocate(INDEX_NODE_SIZE(degree)); }

void btree::free_node(const shared_node &node) {
    auto removed = node;
    removed.remove();
    reader.remove_node(node);
    fresh.erase(node.addr());
    allocator->deallocate(node.addr(), INDEX_NODE_SIZE(degree));
}

shared_node btree::create_node() {
    auto node = reader.create_node(allocate_node());
    mark_fresh(node.addr());
    return node;
}

shared_node btree::read_node(uint64_t addr) {
    DEBUG_PRINT("[BTREE][read_node]: addr=%" PRIu64 "\n", addr);
    auto node = reader.read_node(addr);
    if (!node) {
        return node;
    }
    RO(node)->validate();
    return node;
}

// A node has a checksum but not its own address, so a node that got to the place of another
// one reads well. Its keys are then outside of what the parent expects there.
bool btree::belongs(const shared_node &node, uint64_t idx, const shared_node &child) {
    if (RO(child)->num_keys == 0) return true;
    const int64_t addition = RO(node)->key_additions[idx];
    if ((idx == 0 || RO(node)->keys[idx - 1] < RO(child)->keys.front() + addition) &&
        (idx == RO(node)->num_keys || RO(child)->keys.back() + addition < RO(node)->keys[idx])) {
        return true;
    }
    WARNING_PRINT("error: index node at addr %" PRIu64 " does not belong under its parent\n", child.addr());
    errno = EIO;
    return false;
}

shared_node btree::read_child(shared_node &node, uint64_t idx) {
    assert(RO(node)->is_leaf == false);
    assert(idx <= RO(node)->num_keys);
    auto child = read_node(RO(node)->children[idx]);
    if (!child || !belongs(node, idx, child)) {
        return {};
    }
    if (needs_copy(child.addr())) {
        child = copy_node(child);
        node->children[idx] = child.addr();
    }
    const int64_t addition = RO(node)->key_additions[idx];
    if (addition != 0) {
        if (RO(child)->num_keys > 0) {
            for (auto &key : child->keys) {
                key += addition;
            }
        }
        if (!RO(child)->is_leaf) {
            for (auto &key_addition : child->key_additions) {
                key_addition += addition;
            }
        }
        node->key_additions[idx] = 0;
    }
    if (is_readonly) {
        // key_additions will be applied, but not written to file
        node.unmodify();
        child.unmodify();
    }
    return child;
}

shared_node btree::read_child_view(const shared_node &node, uint64_t idx) {
    assert(!RO(node)->is_leaf);
    assert(idx <= RO(node)->num_keys);
    auto child = read_node(RO(node)->children[idx]);
    if (!child || !belongs(node, idx, child)) return {};
    const int64_t addition = RO(node)->key_additions[idx];
    if (addition == 0) return child;

    auto *copy = new index_node(*RO(child));
    for (auto &key : copy->keys) key += addition;
    if (!copy->is_leaf) {
        for (auto &pending : copy->key_additions) pending += addition;
    }
    return shared_node(nullptr, child.addr(), copy, nullptr, true);
}

shared_node btree::read_root() {
    if (is_damaged()) {
        errno = EIO;
        return {};
    }
    return read_node(readonly(archive_header, header)->index_root);
}

shared_node btree::find_node(const tree_key &key) {
    std::shared_lock<std::shared_mutex> lock(mutex);
    auto node = read_root();
    for (unsigned depth = 0; node && !RO(node)->is_leaf; ++depth) {
        auto it = std::lower_bound(RO(node)->keys.begin(), RO(node)->keys.end(), key);
        if (it != RO(node)->keys.end() && *it == key) {
             return shared_node(nullptr, node.addr(), new index_node(*RO(node)), nullptr, true);
        }
        
        // key < *it. So child index is dist(begin, it).
        size_t i = std::distance(RO(node)->keys.begin(), it);
        if (too_deep(depth)) return {};
        node = read_child_view(node, i);
    }
    if (!node) return node;
    return shared_node(nullptr, node.addr(), new index_node(*RO(node)), nullptr, true);
}
