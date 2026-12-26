#ifndef COMPIO_STRESS_HPP_
#define COMPIO_STRESS_HPP_

#include <algorithm>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include "compio.h"
#include "faults.hpp"

namespace stress {

using bytes = std::vector<uint8_t>;
using generator = std::mt19937_64;

[[noreturn]] void fail(const char *format, ...);
#define REQUIRE(condition) \
    do { \
        if (!(condition)) ::stress::fail("%s:%d: %s", __FILE__, __LINE__, #condition); \
    } while (0)

// The same number on every platform, unlike std::uniform_int_distribution.
inline uint64_t below(generator &r, uint64_t limit) { return limit ? r() % limit : 0; }
inline bool one_in(generator &r, uint64_t n) { return r() % n == 0; }

bytes random_bytes(generator &r, size_t size);

// Settings of every kind, the optional features included; the codec is a built-in one.
compio_config random_config(generator &r);

// Edits of a model, as the library must make them.
void model_write(bytes &model, size_t at, const bytes &data);
void model_insert(bytes &model, size_t at, const bytes &data);
void model_erase(bytes &model, size_t at, size_t size);

void remove_archive(const std::string &path);
// Copies an open archive and its journal: what is left when the process is killed now.
void copy_archive(const std::string &from, const std::string &to);

bytes contents(compio_file *file);
bytes contents(compio_archive *archive, const std::string &name);

// Runs f with library_call around it.
template <typename F>
auto call(F &&f) {
    const faults::library_call inside;
    return f();
}

// One seed of every scenario; `path` is free for its files.
void operations(const std::string &path, uint64_t seed);
void threads(const std::string &path, uint64_t seed);
void damage(const std::string &path, uint64_t seed);
void failures(const std::string &path, uint64_t seed);
void failures_in_threads(const std::string &path, uint64_t seed);
// Past 4 GiB, with and without compression; takes minutes and 10 GiB of disk.
void large(const std::string &path, uint64_t seed);

} // namespace stress

#endif // COMPIO_STRESS_HPP_
