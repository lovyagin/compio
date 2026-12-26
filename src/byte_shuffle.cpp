#include "compio/byte_shuffle.hpp"

#include <algorithm>
#include <array>
#include <cstring>

namespace compio::byte_shuffle {

namespace {

// A part from the middle of the data tells its width as well as all of it.
constexpr size_t sample_size = 2048;
// One byte in eight repeats when a single column of a row of doubles hardly changes. Text and
// machine code stay below, so most of it is recognised without packing it.
constexpr size_t least_share = 8;

struct sample {
    const uint8_t *data;
    size_t count; // positions compared; each has max_width bytes before it
};

sample take_sample(const uint8_t *data, size_t size) {
    if (size < 4 * max_width) return {nullptr, 0};
    const size_t taken = std::min(size, sample_size);
    return {data + (size - taken) / 2 + max_width, taken - max_width};
}

size_t repeats(const sample &s, unsigned distance) {
    size_t total = 0;
    // Counting in bytes, which cannot overflow within 255 steps, lets the compiler use vectors.
    for (size_t from = 0; from < s.count; from += 255) {
        const size_t to = std::min(s.count, from + 255);
        uint8_t part = 0;
        for (size_t i = from; i < to; ++i) {
            part = static_cast<uint8_t>(part + (s.data[i] == s.data[static_cast<ptrdiff_t>(i) - static_cast<ptrdiff_t>(distance)]));
        }
        total += part;
    }
    return total;
}

// Words hold the first byte in their lowest bits on every machine.
uint64_t load(const uint8_t *p) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v |= static_cast<uint64_t>(p[i]) << (8 * i);
#else
    uint64_t v;
    std::memcpy(&v, p, sizeof(v));
#endif
    return v;
}

void store(uint8_t *p, uint64_t v) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    for (unsigned i = 0; i < 8; ++i) p[i] = static_cast<uint8_t>(v >> (8 * i));
#else
    std::memcpy(p, &v, sizeof(v));
#endif
}

// Swaps rows and columns of 8 x 8 bytes, one word per row.
void transpose(std::array<uint64_t, 8> &m) {
    auto swap_parts = [&m](unsigned distance, unsigned bits, uint64_t mask) {
        for (unsigned i = 0; i < 8; ++i) {
            if (i & distance) continue;
            const uint64_t t = ((m[i] >> bits) ^ m[i + distance]) & mask;
            m[i + distance] ^= t;
            m[i] ^= t << bits;
        }
    };
    swap_parts(4, 32, 0x00000000FFFFFFFFULL);
    swap_parts(2, 16, 0x0000FFFF0000FFFFULL);
    swap_parts(1, 8, 0x00FF00FF00FF00FFULL);
}

// Adds or subtracts eight bytes at once, without a carry between them.
constexpr uint64_t high_bits = 0x8080808080808080ULL;
uint64_t add_bytes(uint64_t a, uint64_t b) { return ((a & ~high_bits) + (b & ~high_bits)) ^ ((a ^ b) & high_bits); }
uint64_t sub_bytes(uint64_t a, uint64_t b) { return ((a | high_bits) - (b & ~high_bits)) ^ ((a ^ ~b) & high_bits); }

void apply_columns(const uint8_t *in, size_t first_row, size_t rows, unsigned width, unsigned column, uint8_t *out) {
    uint8_t *to = out + column * rows;
    uint8_t above = first_row ? in[(first_row - 1) * width + column] : 0;
    for (size_t row = first_row; row < rows; ++row) {
        const uint8_t value = in[row * width + column];
        to[row] = static_cast<uint8_t>(value - above);
        above = value;
    }
}

template <unsigned width>
void undo_narrow(const uint8_t *in, size_t rows, uint8_t *out) {
    std::array<uint8_t, width> above{};
    for (size_t row = 0; row < rows; ++row) {
        for (unsigned column = 0; column < width; ++column) {
            above[column] = static_cast<uint8_t>(above[column] + in[column * rows + row]);
            out[row * width + column] = above[column];
        }
    }
}

} // namespace

unsigned detect(const uint8_t *data, size_t size) {
    const sample s = take_sample(data, size);
    unsigned best = 0;
    size_t most = s.count / least_share;
    for (unsigned width = min_width; width <= max_width; ++width) {
        const size_t found = repeats(s, width);
        // Several rows together repeat as often as one, but give shorter runs.
        if (found > most + (best != 0 ? most / 32 : 0)) {
            most = found;
            best = width;
        }
    }
    return best;
}

bool suits(const uint8_t *data, size_t size, unsigned width) {
    const sample s = take_sample(data, size);
    return s.count != 0 && repeats(s, width) > s.count / least_share;
}

void apply(const uint8_t *in, size_t size, unsigned width, uint8_t *out) {
    const size_t rows = size / width;
    const size_t whole = width < 8 ? 0 : rows / 8 * 8;
    // Eight columns at a time. The last group may repeat columns of the one before it.
    for (unsigned group = 0; whole != 0 && group < width; group += 8) {
        const unsigned column = std::min(group, width - 8);
        uint64_t above = 0;
        for (size_t row = 0; row < whole; row += 8) {
            std::array<uint64_t, 8> m;
            for (unsigned i = 0; i < 8; ++i) {
                const uint64_t values = load(in + (row + i) * width + column);
                m[i] = sub_bytes(values, above);
                above = values;
            }
            transpose(m);
            for (unsigned i = 0; i < 8; ++i) store(out + (column + i) * rows + row, m[i]);
        }
    }
    for (unsigned column = 0; column < width; ++column) apply_columns(in, whole, rows, width, column, out);
    std::copy(in + rows * width, in + size, out + rows * width);
}

void undo(const uint8_t *in, size_t size, unsigned width, uint8_t *out) {
    const size_t rows = size / width;
    switch (width) {
    case 2: undo_narrow<2>(in, rows, out); break;
    case 3: undo_narrow<3>(in, rows, out); break;
    case 4: undo_narrow<4>(in, rows, out); break;
    case 5: undo_narrow<5>(in, rows, out); break;
    case 6: undo_narrow<6>(in, rows, out); break;
    case 7: undo_narrow<7>(in, rows, out); break;
    default: {
        const size_t whole = rows / 8 * 8;
        for (unsigned group = 0; group < width; group += 8) {
            const unsigned column = std::min(group, width - 8);
            uint64_t above = 0;
            for (size_t row = 0; row < whole; row += 8) {
                std::array<uint64_t, 8> m;
                for (unsigned i = 0; i < 8; ++i) m[i] = load(in + (column + i) * rows + row);
                transpose(m);
                for (unsigned i = 0; i < 8; ++i) {
                    above = add_bytes(above, m[i]);
                    store(out + (row + i) * width + column, above);
                }
            }
        }
        for (size_t row = whole; row < rows; ++row) {
            for (unsigned column = 0; column < width; ++column) {
                const uint8_t above = row ? out[(row - 1) * width + column] : 0;
                out[row * width + column] = static_cast<uint8_t>(above + in[column * rows + row]);
            }
        }
    }
    }
    std::copy(in + rows * width, in + size, out + rows * width);
}

} // namespace compio::byte_shuffle
