#include <gtest/gtest.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <random>
#include <utility>
#include <vector>

#include "compio/shiftable_map.hpp"

namespace {

using int_map = cache::shiftable_map<int64_t, int>;

std::vector<std::pair<int64_t, int>> contents(int_map &m) {
    std::vector<std::pair<int64_t, int>> out;
    m.for_each([&](const int64_t &key, int &value) { out.emplace_back(key, value); });
    return out;
}

std::vector<std::pair<int64_t, int>> contents(const std::map<int64_t, int> &m) {
    return {m.begin(), m.end()};
}

// A shift of a range never makes it overlap its neighbours, as in an archive:
// the range moves at most into the free space next to it.
void shift_model(std::map<int64_t, int> &model, int64_t addition, int64_t min, int64_t max) {
    std::vector<std::pair<int64_t, int>> moved(model.lower_bound(min), model.upper_bound(max));
    model.erase(model.lower_bound(min), model.upper_bound(max));
    for (auto &[key, value] : moved) model[key + addition] = value;
}

TEST(ShiftableMapTest, MatchesStdMapUnderRandomOps) {
    std::mt19937 rng(7);
    int_map m;
    std::map<int64_t, int> model;
    // Values are unique, so a handle kept across shifts can be checked: its
    // key must still map to its value in the model.
    std::vector<int_map::handle> handles;
    for (int op = 0; op < 20000; ++op) {
        const int kind = static_cast<int>(rng() % 4);
        const int64_t key = static_cast<int64_t>(rng() % 2000) * 4;
        if (kind == 0) {
            auto [h, inserted] = m.insert(key, op);
            const bool fresh = model.emplace(key, op).second;
            ASSERT_EQ(inserted, fresh);
            ASSERT_EQ(m.key_of(h), key);
            ASSERT_EQ(m.value_of(h), model[key]);
            if (inserted) handles.push_back(h);
        } else if (kind == 1) {
            auto h = m.find(key);
            ASSERT_EQ(h != nullptr, model.count(key) == 1);
            if (h) {
                handles.erase(std::find(handles.begin(), handles.end(), h));
                m.erase(h);
                model.erase(key);
            }
        } else if (kind == 2) {
            auto h = m.find(key);
            ASSERT_EQ(h != nullptr, model.count(key) == 1);
            if (h) {
                ASSERT_EQ(m.key_of(h), key);
                ASSERT_EQ(m.value_of(h), model[key]);
            }
        } else {
            // Shift [min, max] into the gap below or above it, with keys left
            // on both sides.
            auto first = model.lower_bound(key);
            if (first == model.end()) continue;
            auto last = std::next(first, static_cast<std::ptrdiff_t>(rng() % std::distance(first, model.end())));
            const int64_t min = first->first;
            const int64_t max = last->first;
            int64_t addition = static_cast<int64_t>(rng() % 9) - 4;
            if (first != model.begin()) addition = std::max(addition, std::prev(first)->first + 1 - min);
            if (std::next(last) != model.end()) addition = std::min(addition, std::next(last)->first - 1 - max);
            if (addition == 0) continue;
            m.add_to_range(addition, min, max);
            shift_model(model, addition, min, max);
        }
        ASSERT_EQ(m.size(), model.size());
        if (op % 97 == 0) {
            ASSERT_EQ(contents(m), contents(model)) << "op " << op;
            for (auto h : handles) ASSERT_EQ(model.at(m.key_of(h)), m.value_of(h)) << "op " << op;
        }
    }
    ASSERT_EQ(contents(m), contents(model));
    m.clear();
    EXPECT_EQ(m.size(), 0u);
    EXPECT_TRUE(contents(m).empty());
}

TEST(ShiftableMapTest, HandleFollowsShifts) {
    int_map m;
    for (int i = 0; i < 100; ++i) m.insert(i, i);
    auto h = m.find(50);
    ASSERT_NE(h, nullptr);
    m.add_to_range(1000, 40, 99);
    EXPECT_EQ(m.key_of(h), 1050);
    EXPECT_EQ(m.find(1050), h);
    EXPECT_EQ(m.find(50), nullptr);
    EXPECT_EQ(m.value_of(h), 50);
}

TEST(ShiftableMapTest, NegativeShiftIntoGap) {
    int_map m;
    for (int64_t key : {0, 10, 20, 30}) m.insert(key, static_cast<int>(key));
    m.erase(m.find(10));
    m.erase(m.find(20));
    m.add_to_range(-15, 30, 30);
    std::vector<std::pair<int64_t, int>> expected{{0, 0}, {15, 30}};
    EXPECT_EQ(contents(m), expected);
    EXPECT_NE(m.find(15), nullptr);
    EXPECT_EQ(m.find(30), nullptr);
}

} // namespace
