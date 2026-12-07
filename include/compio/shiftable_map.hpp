#ifndef _SHIFTABLE_MAP_HPP_INCLUDED_
#define _SHIFTABLE_MAP_HPP_INCLUDED_

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <random>
#include <type_traits>
#include <utility>

namespace cache {

// Ordered map whose keys in a range can be moved by one amount in O(log n).
// A treap: every node keeps an addition still owed to the keys below it, so a
// shift tags the root of the range instead of visiting its entries. A node's
// key already includes everything owed by the nodes above it except their
// pending additions, which key_of() adds up on the way to the root.
//
// An addition applies as key + addition. A shift must not move a key past one
// outside the range, as in a file, where a tail moves into free space. Keys
// without such an addition can be stored too, but not shifted.
template <typename key_t, typename value_t, typename comparator = std::less<key_t>>
class shiftable_map {
    struct node {
        key_t key;
        value_t value;
        uint32_t priority;
        int64_t pending = 0;
        node *left = nullptr;
        node *right = nullptr;
        node *parent = nullptr;
    };

    template <typename k, typename = void>
    struct addable : std::false_type {};
    template <typename k>
    struct addable<k, std::void_t<decltype(std::declval<const k &>() + int64_t{})>> : std::true_type {};

    static key_t shifted(const key_t &key, int64_t addition) {
        if constexpr (addable<key_t>::value) {
            return key + addition;
        } else {
            return key;
        }
    }

public:
    // Stays valid until its entry is erased.
    using handle = node *;

    shiftable_map() = default;
    shiftable_map(const shiftable_map &) = delete;
    shiftable_map &operator=(const shiftable_map &) = delete;
    ~shiftable_map() { clear(); }

    std::pair<handle, bool> insert(const key_t &key, value_t value) {
        const uint32_t priority = static_cast<uint32_t>(_rng());
        // Only the subtree below the new node's place is split: a split from
        // the root rewrites every node on the path. The path above it is
        // pushed on the way down, so its keys and that subtree owe nothing.
        node *parent = nullptr;
        node **link = &_root;
        while (*link && (*link)->priority > priority) {
            parent = *link;
            push(parent);
            if (_less(key, parent->key)) {
                link = &parent->left;
            } else if (_less(parent->key, key)) {
                link = &parent->right;
            } else {
                return {parent, false};
            }
        }
        if (handle existing = find_below(*link, key)) return {existing, false};
        node *n = new node{key, std::move(value), priority};
        auto [lower, upper] = split(*link, key, false);
        n->left = lower;
        n->right = upper;
        if (lower) lower->parent = n;
        if (upper) upper->parent = n;
        n->parent = parent;
        *link = n;
        ++_size;
        return {n, true};
    }

    handle find(const key_t &key) const { return find_below(_root, key); }

    void erase(handle h) {
        push(h);
        node *joined = merge(h->left, h->right);
        node *parent = h->parent;
        if (joined) joined->parent = parent;
        if (!parent) {
            _root = joined;
        } else if (parent->left == h) {
            parent->left = joined;
        } else {
            parent->right = joined;
        }
        delete h;
        --_size;
    }

    void add_to_range(int64_t addition, const key_t &key_min, const key_t &key_max) {
        static_assert(addable<key_t>::value, "keys of this type cannot be shifted");
        auto [lower, rest] = split(_root, key_min, false);
        auto [range, upper] = split(rest, key_max, true);
        if (range) {
            tag(range, addition);
            assert(!lower || _less(edge(lower, true), edge(range, false)));
            assert(!upper || _less(edge(range, true), edge(upper, false)));
        }
        set_root(merge(merge(lower, range), upper));
    }

    key_t key_of(handle h) const {
        if (_tagged == 0) return h->key;
        int64_t owed = 0;
        for (const node *p = h->parent; p; p = p->parent) owed += p->pending;
        return shifted(h->key, owed);
    }

    value_t &value_of(handle h) { return h->value; }
    const value_t &value_of(handle h) const { return h->value; }

    size_t size() const { return _size; }

    // Owed additions are summed on the way down, so no entry walks up to the
    // root for its key.
    template <typename F>
    void for_each(F &&visit) {
        visit_subtree(_root, 0, visit);
    }

    void clear() {
        destroy(_root);
        _root = nullptr;
        _size = 0;
        _tagged = 0;
    }

private:
    // Searches a subtree that owes nothing from above.
    node *find_below(node *n, const key_t &key) const {
        if (_tagged == 0) {
            while (n) {
                if (_less(key, n->key)) {
                    n = n->left;
                } else if (_less(n->key, key)) {
                    n = n->right;
                } else {
                    return n;
                }
            }
            return nullptr;
        }
        int64_t owed = 0;
        while (n) {
            const key_t here = shifted(n->key, owed);
            if (_less(key, here)) {
                owed += n->pending;
                n = n->left;
            } else if (_less(here, key)) {
                owed += n->pending;
                n = n->right;
            } else {
                return n;
            }
        }
        return nullptr;
    }

    void tag(node *n, int64_t addition) {
        n->key = shifted(n->key, addition);
        const bool was_tagged = n->pending != 0;
        n->pending += addition;
        _tagged += static_cast<size_t>(n->pending != 0) - static_cast<size_t>(was_tagged);
    }

    void push(node *n) {
        if (n->pending == 0) return;
        if (n->left) tag(n->left, n->pending);
        if (n->right) tag(n->right, n->pending);
        n->pending = 0;
        --_tagged;
    }

    // Splits a subtree with nothing owed from above into keys before bound and
    // the rest; with inclusive, the bound itself goes to the first part.
    std::pair<node *, node *> split(node *t, const key_t &bound, bool inclusive) {
        if (!t) return {nullptr, nullptr};
        push(t);
        t->parent = nullptr;
        const bool first = inclusive ? !_less(bound, t->key) : _less(t->key, bound);
        if (first) {
            auto [lower, upper] = split(t->right, bound, inclusive);
            t->right = lower;
            if (lower) lower->parent = t;
            return {t, upper};
        }
        auto [lower, upper] = split(t->left, bound, inclusive);
        t->left = upper;
        if (upper) upper->parent = t;
        return {lower, t};
    }

    // Every key of a is below every key of b; both owe the same from above.
    node *merge(node *a, node *b) {
        if (!a) return b;
        if (!b) return a;
        if (a->priority > b->priority) {
            push(a);
            a->right = merge(a->right, b);
            a->right->parent = a;
            return a;
        }
        push(b);
        b->left = merge(a, b->left);
        b->left->parent = b;
        return b;
    }

    void set_root(node *n) {
        _root = n;
        if (n) n->parent = nullptr;
    }

#ifndef NDEBUG
    static key_t edge(const node *n, bool last) {
        int64_t owed = 0;
        for (const node *next = last ? n->right : n->left; next; next = last ? n->right : n->left) {
            owed += n->pending;
            n = next;
        }
        return shifted(n->key, owed);
    }
#endif

    template <typename F>
    static void visit_subtree(node *n, int64_t owed, F &visit) {
        while (n) {
            visit_subtree(n->left, owed + n->pending, visit);
            const key_t key = shifted(n->key, owed);
            visit(key, n->value);
            owed += n->pending;
            n = n->right;
        }
    }

    static void destroy(node *n) {
        while (n) {
            destroy(n->left);
            node *right = n->right;
            delete n;
            n = right;
        }
    }

    node *_root = nullptr;
    size_t _size = 0;
    // Nodes whose pending addition is not zero: with none, every stored key is
    // already final and key_of() need not walk up.
    size_t _tagged = 0;
    std::mt19937 _rng{0x2a};
    comparator _less;
};

} // namespace cache

#endif /* _SHIFTABLE_MAP_HPP_INCLUDED_ */
