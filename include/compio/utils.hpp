/**
 * @file utils.hpp
 * @brief Utility functions
 */

#ifndef UTILS_HEADER_
#define UTILS_HEADER_

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

namespace compio {

/**
 * @brief File mode bits for parsing fopen-style mode strings
 */
enum mode_bit { r = 0b0001, w = 0b0010, a = 0b0100, plus = 0b1000 };

/**
 * @brief Parse fopen-style mode string into bit flags
 * @param mode Mode string (e.g., "r", "w+", "a")
 * @return Parsed mode as bit flags
 */
uint8_t parse_mode(const char *mode);

/**
 * @brief Hashes binary data via 32-bit fnv1a algorithm (more space-efficient)
 * @param data Pointer to binary data
 * @param size Size of data in bytes
 * @return resulting hash
 */
uint32_t fnv1a_32(const uint8_t *data, size_t size);

/**
 * @brief Continues calculating 32-bit fnv1a hash
 * @param hash Initial hash value
 * @param data Pointer to binary data
 * @param size Size of data in bytes
 * @return resulting hash
 */
uint32_t fnv1a_32_continue(uint32_t hash, const uint8_t *data, size_t size);

/**
 * @brief Calculates CRC32C checksum (Castagnoli)
 * @param data Pointer to data
 * @param size Size of data
 * @return 32-bit CRC32C checksum
 */
uint32_t crc32c(const uint8_t *data, size_t size);

/**
 * @brief Continues calculating CRC32C checksum
 * @param crc Initial CRC value
 * @param data Pointer to data
 * @param size Size of data
 * @return Updated CRC32C checksum
 */
uint32_t crc32c_continue(uint32_t crc, const uint8_t *data, size_t size);

/**
 * @brief One way to compute CRC32C; which one crc32c() takes depends on the CPU
 */
struct crc32c_variant {
    const char *name;
    uint32_t (*compute)(uint32_t crc, const uint8_t *data, size_t size);
};

/**
 * @brief Every variant this CPU can run, so that tests can compare them
 */
std::vector<crc32c_variant> crc32c_variants();

/**
 * @brief Portable 64-bit file seek
 *
 * Uses _fseeki64 on Windows (where long is 32-bit) and fseeko on POSIX
 * to correctly handle file offsets beyond 2GB.
 *
 * @param file File pointer
 * @param offset 64-bit offset
 * @param whence Seek origin (SEEK_SET, SEEK_CUR, SEEK_END)
 * @return 0 on success, non-zero on error
 */
int fseek64(FILE *file, int64_t offset, int whence);

/**
 * @brief Portable 64-bit file tell
 * @param file File pointer
 * @return Current file position or -1 on error
 */
int64_t ftell64(FILE *file);

/**
 * @brief Checks if file is empty
 * @param file Opened file
 * @return true if file is empty, false otherwise
 */
bool is_file_empty(FILE *file);

/**
 * @brief Unit in which the filesystem takes storage back from the middle of a file
 * @param file File the question is about
 * @return Size of that unit in bytes, 0 if the platform has no way to punch holes
 */
uint64_t hole_granularity(FILE *file);

/**
 * @brief Give the storage under a byte range back to the filesystem, keeping the file size
 *
 * The range reads as zeros afterwards wherever storage was released. Only whole
 * units of hole_granularity() are released; what happens to the partial units
 * at the edges depends on the platform (zeroed or left as they are).
 *
 * @param file File opened for writing; its buffered data must be flushed by the caller
 * @param offset Start of the range
 * @param size Length of the range
 * @return False if hole punching is unavailable here or the request failed
 */
bool punch_file_hole(FILE *file, uint64_t offset, uint64_t size);

/**
 * @brief Check if system is Big Endian
 * @return true if Big Endian, false if Little Endian
 */
inline bool is_big_endian() {
    uint32_t num = 1;
    return *(reinterpret_cast<unsigned char *>(&num)) == 0;
}

/**
 * @brief Swap 64-bit integer endianness
 * @param val Pointer to value to swap
 */
inline void swap_uint64(uint64_t* val) {
    uint8_t* p = (uint8_t*)val;
    uint8_t temp;
    for(int i=0; i<4; ++i) {
        temp = p[i];
        p[i] = p[7-i];
        p[7-i] = temp;
    }
}

/**
 * @brief Swap 32-bit integer endianness
 * @param val Pointer to value to swap
 */
inline void swap_uint32(uint32_t* val) {
    uint8_t* p = (uint8_t*)val;
    uint8_t temp;
    for(int i=0; i<2; ++i) {
        temp = p[i];
        p[i] = p[3-i];
        p[3-i] = temp;
    }
}

/**
 * @brief Calculate checksum of data
 * @param data Pointer to the data
 * @param size Size of the data
 * @return Checksum as a string
 */
std::string calculate_checksum(const uint8_t *data, size_t size);

/**
 * @brief Flushes stdio buffers and forces the file's data onto stable storage
 * @param file Open file
 * @return true on success; false if the flush or the sync failed
 *
 * The one place that decides how to reach the physical medium: F_FULLFSYNC on
 * macOS (plain fsync does not flush the drive cache there), _commit on Windows,
 * fsync elsewhere.
 */
bool sync_file(FILE *file);

/**
 * @brief Makes the directory entry of a just-created file durable
 * @param path Path of the file
 * @return true on success; always true on Windows (NTFS journals the entry)
 */
bool sync_parent_directory(const std::string &path);

/**
 * @brief Lock an open file against other opens, also from other processes, until it is closed
 *
 * The lock only stops those who ask for it, so the file can still be copied. It dies with the process.
 *
 * @param exclusive true to be the only one, false to share the file with others that share it
 * @return false with errno EBUSY if somebody holds a lock that excludes this one; true also where
 *         the filesystem does not support locks
 */
bool lock_file(FILE *file, bool exclusive);

/**
 * @brief Release the lock although a child process still holds a copy of the descriptor
 * @param file File locked with lock_file(), with nothing left to write
 */
void unlock_file(FILE *file);

/**
 * @brief Keep an open file from the programs this process starts
 *
 * They would hold its lock for as long as they run.
 * @param file Open file
 */
void close_on_exec(FILE *file);

/**
 * @brief Whether an open file can hold an archive, unlike a directory or a device
 * @param file Open file
 * @return false with errno EISDIR or EINVAL
 */
bool is_regular_file(FILE *file);

/**
 * @brief The path of an existing file without symbolic links, independent of the working directory
 * @param path Path of the file
 * @return path itself if it cannot be resolved
 */
std::string resolved_path(const std::string &path);

/**
 * @brief Cut or extend an open file
 */
bool resize_file(FILE *file, uint64_t size);

} // namespace compio

#endif // UTILS_HEADER_