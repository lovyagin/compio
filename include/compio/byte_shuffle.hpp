#ifndef COMPIO_BYTE_SHUFFLE_HPP_
#define COMPIO_BYTE_SHUFFLE_HPP_

#include <cstddef>
#include <cstdint>

/**
 * @brief Reversible rearrangement that helps codecs with arrays of numbers and records
 *
 * The data is seen as rows of `width` bytes. Every byte is replaced by its difference to the byte
 * one row above, and the bytes of each column are stored together. The slowly changing bytes of
 * neighbouring numbers, such as a sign and an exponent, become runs that a codec can shorten,
 * instead of being separated by bytes that look random. Bytes past the last whole row are kept.
 */
namespace compio::byte_shuffle {

constexpr unsigned min_width = 2;
constexpr unsigned max_width = 64;

/**
 * @brief Find the row width of the data
 *
 * @return The distance at which bytes repeat most often, 0 when they hardly ever do
 */
unsigned detect(const uint8_t *data, size_t size);

/** @brief Whether bytes repeat at this distance often enough for the width to be worth trying */
bool suits(const uint8_t *data, size_t size, unsigned width);

/** @brief Rearrange size bytes; in and out must not overlap */
void apply(const uint8_t *in, size_t size, unsigned width, uint8_t *out);

/** @brief Undo apply(); in and out must not overlap */
void undo(const uint8_t *in, size_t size, unsigned width, uint8_t *out);

} // namespace compio::byte_shuffle

#endif // COMPIO_BYTE_SHUFFLE_HPP_
