#include "compio/utils.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <mutex>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <winioctl.h>
#include <io.h>
#include <intrin.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#ifdef __linux__
#include <linux/falloc.h>
#endif

#ifdef __APPLE__
#include <sys/mount.h>
#include <sys/param.h>
#endif

#if defined(__SSE4_2__)
#include <nmmintrin.h>
#endif

#include "compio/allocator.hpp"
#include "compio/debug_print.hpp"

namespace compio {

uint8_t parse_mode(const char *mode) {
    if (!mode || mode[0] == '\0') return 0;
    
    uint8_t mode_b = 0;
    switch (mode[0]) {
    case 'r': mode_b |= mode_bit::r; break;
    case 'w': mode_b |= mode_bit::w; break;
    case 'a': mode_b |= mode_bit::a; break;
    default: return 0;
    }

    // Handle remaining chars
    for (int i = 1; mode[i] != '\0'; ++i) {
        if (mode[i] == '+') {
            mode_b |= mode_bit::plus;
        } else if (mode[i] == 'b') {
            // ignore binary flag
        } else {
            return 0; // Invalid character
        }
    }
    return mode_b;
}

uint64_t fnv1a(const char *s) {
    uint64_t hash = 0xcbf29ce484222325;
    while (*s)
        hash = (hash ^ *s++) * 0x100000001b3;
    return hash;
}

uint64_t fnv1a(const uint8_t *data, size_t size) {
    uint64_t hash = 0xcbf29ce484222325;
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ data[i]) * 0x100000001b3;
    }
    return hash;
}

uint32_t fnv1a_32(const uint8_t *data, size_t size) {
    uint32_t hash = 0x811c9dc5;
    for (size_t i = 0; i < size; ++i) {
        hash = (hash ^ data[i]) * 0x01000193;
    }
    return hash;
}

uint32_t fnv1a_32_continue(uint32_t hash, const uint8_t *data, size_t size) {
    uint32_t h = hash;
    for (size_t i = 0; i < size; ++i) {
        h = (h ^ data[i]) * 0x01000193;
    }
    return h;
}

static uint32_t crc32c_table[256];
static std::once_flag crc32c_flag;

static void init_crc32c_table() {
    uint32_t poly = 0x82F63B78;
    for (int i = 0; i < 256; i++) {
        uint32_t crc = i;
        for (int j = 0; j < 8; j++) {
            if (crc & 1)
                crc = (crc >> 1) ^ poly;
            else
                crc >>= 1;
        }
        crc32c_table[i] = crc;
    }
}

static uint32_t crc32c_sw(uint32_t crc, const uint8_t *data, size_t size) {
    std::call_once(crc32c_flag, init_crc32c_table);
    
    uint32_t c = ~crc;
    for (size_t i = 0; i < size; i++) {
        c = (c >> 8) ^ crc32c_table[(c ^ data[i]) & 0xFF];
    }
    return ~c;
}

#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
    #pragma GCC push_options
    #pragma GCC target("sse4.2")
    #include <nmmintrin.h>
    #pragma GCC pop_options

    #define COMPIO_HAVE_SSE42 1
    #define COMPIO_SSE42_TARGET __attribute__((target("sse4.2")))

    COMPIO_SSE42_TARGET static inline uint64_t crc32c_u64(uint64_t c, const uint8_t *p) {
        uint64_t v;
        std::memcpy(&v, p, sizeof(v));
        return _mm_crc32_u64(c, v);
    }
    COMPIO_SSE42_TARGET static inline uint64_t crc32c_u8(uint64_t c, uint8_t b) {
        return _mm_crc32_u8(static_cast<uint32_t>(c), b);
    }
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_AMD64))
    #define COMPIO_HAVE_SSE42 1
    #define COMPIO_SSE42_TARGET

    static inline uint64_t crc32c_u64(uint64_t c, const uint8_t *p) {
        unsigned __int64 v;
        std::memcpy(&v, p, sizeof(v));
        return _mm_crc32_u64(c, v);
    }
    static inline uint64_t crc32c_u8(uint64_t c, uint8_t b) {
        return _mm_crc32_u8(static_cast<unsigned int>(c), b);
    }
#endif

#if defined(COMPIO_HAVE_SSE42)
// The crc32 instruction has a latency of three cycles and a throughput of one,
// so three independent lanes run about three times faster than one chain; the
// lanes are joined by shifting a CRC over the zeros of the following lanes.
static constexpr size_t crc32c_long = 8192;
static constexpr size_t crc32c_short = 256;
static uint32_t crc32c_long_shift[4][256];
static uint32_t crc32c_short_shift[4][256];
static std::once_flag crc32c_shift_flag;

static uint32_t gf2_matrix_times(const uint32_t *mat, uint32_t vec) {
    uint32_t sum = 0;
    for (; vec; vec >>= 1, ++mat) {
        if (vec & 1) sum ^= *mat;
    }
    return sum;
}

static void gf2_matrix_square(uint32_t *square, const uint32_t *mat) {
    for (int n = 0; n < 32; ++n) square[n] = gf2_matrix_times(mat, mat[n]);
}

// Operator that feeds len zero bytes, len a power of two.
static void crc32c_zeros_op(uint32_t *even, size_t len) {
    uint32_t odd[32];
    odd[0] = 0x82F63B78;
    uint32_t row = 1;
    for (int n = 1; n < 32; ++n) {
        odd[n] = row;
        row <<= 1;
    }
    gf2_matrix_square(even, odd);
    gf2_matrix_square(odd, even);
    do {
        gf2_matrix_square(even, odd);
        len >>= 1;
        if (len == 0) return;
        gf2_matrix_square(odd, even);
        len >>= 1;
    } while (len);
    std::memcpy(even, odd, sizeof(odd));
}

static void crc32c_zeros(uint32_t zeros[4][256], size_t len) {
    uint32_t op[32];
    crc32c_zeros_op(op, len);
    for (uint32_t n = 0; n < 256; ++n) {
        zeros[0][n] = gf2_matrix_times(op, n);
        zeros[1][n] = gf2_matrix_times(op, n << 8);
        zeros[2][n] = gf2_matrix_times(op, n << 16);
        zeros[3][n] = gf2_matrix_times(op, n << 24);
    }
}

static void init_crc32c_shift() {
    crc32c_zeros(crc32c_long_shift, crc32c_long);
    crc32c_zeros(crc32c_short_shift, crc32c_short);
}

static inline uint64_t crc32c_shift(const uint32_t zeros[4][256], uint64_t crc) {
    return zeros[0][crc & 0xff] ^ zeros[1][(crc >> 8) & 0xff] ^ zeros[2][(crc >> 16) & 0xff] ^
           zeros[3][(crc >> 24) & 0xff];
}

template <size_t lane>
COMPIO_SSE42_TARGET static inline uint64_t crc32c_lanes(uint64_t crc0, const uint8_t *&p, size_t &size,
                                                        const uint32_t zeros[4][256]) {
    while (size >= lane * 3) {
        uint64_t crc1 = 0;
        uint64_t crc2 = 0;
        const uint8_t *const end = p + lane;
        do {
            crc0 = crc32c_u64(crc0, p);
            crc1 = crc32c_u64(crc1, p + lane);
            crc2 = crc32c_u64(crc2, p + lane * 2);
            p += sizeof(uint64_t);
        } while (p < end);
        crc0 = crc32c_shift(zeros, crc0) ^ crc1;
        crc0 = crc32c_shift(zeros, crc0) ^ crc2;
        p += lane * 2;
        size -= lane * 3;
    }
    return crc0;
}

COMPIO_SSE42_TARGET static uint32_t crc32c_hw(uint32_t crc, const uint8_t *data, size_t size) {
    std::call_once(crc32c_shift_flag, init_crc32c_shift);
    uint64_t c = ~crc;
    const uint8_t *p = data;
    while (size > 0 && (reinterpret_cast<uintptr_t>(p) & 7) != 0) {
        c = crc32c_u8(c, *p++);
        --size;
    }
    c = crc32c_lanes<crc32c_long>(c, p, size, crc32c_long_shift);
    c = crc32c_lanes<crc32c_short>(c, p, size, crc32c_short_shift);
    for (; size >= sizeof(uint64_t); size -= sizeof(uint64_t), p += sizeof(uint64_t)) c = crc32c_u64(c, p);
    for (; size > 0; --size) c = crc32c_u8(c, *p++);
    return ~static_cast<uint32_t>(c);
}
#endif

uint32_t crc32c_continue(uint32_t crc, const uint8_t *data, size_t size) {
#if defined(COMPIO_HAVE_SSE42)
    #if defined(__GNUC__) || defined(__clang__)
    // Runtime check for SSE4.2 support
    if (__builtin_cpu_supports("sse4.2")) {
        return crc32c_hw(crc, data, size);
    }
    #elif defined(_MSC_VER)
    // Runtime check for SSE4.2 support on MSVC
    int cpuInfo[4];
    __cpuid(cpuInfo, 1);
    if (cpuInfo[2] & (1 << 20)) { // SSE4.2 bit is 20 in ECX
        return crc32c_hw(crc, data, size);
    }
    #endif
#endif
    return crc32c_sw(crc, data, size);
}

uint32_t crc32c(const uint8_t *data, size_t size) {
    return crc32c_continue(0, data, size);
}

bool is_file_empty(FILE *file) {
    fseek64(file, 0, SEEK_END);
    int64_t fsize = ftell64(file);
    return fsize == 0;
}

uint64_t hole_granularity(FILE *file) {
#if defined(__linux__)
    struct stat st;
    return (fstat(fileno(file), &st) == 0 && st.st_blksize > 0) ? static_cast<uint64_t>(st.st_blksize) : 4096;
#elif defined(__APPLE__) && defined(F_PUNCHHOLE)
    struct statfs fs;
    return (fstatfs(fileno(file), &fs) == 0 && fs.f_bsize > 0) ? static_cast<uint64_t>(fs.f_bsize) : 4096;
#elif defined(_WIN32)
    // NTFS releases the storage of a sparse file in units of 64 KiB.
    UNUSED(file);
    return 65536;
#else
    UNUSED(file);
    return 0;
#endif
}

bool punch_file_hole(FILE *file, uint64_t offset, uint64_t size) {
    if (size == 0) return true;
#if defined(__linux__)
    return fallocate(fileno(file), FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(offset),
                     static_cast<off_t>(size)) == 0;
#elif defined(__APPLE__) && defined(F_PUNCHHOLE)
    // The request must cover whole filesystem blocks, so the range is shrunk to
    // the blocks that lie inside it.
    const uint64_t unit = hole_granularity(file);
    const uint64_t start = (offset + unit - 1) / unit * unit;
    const uint64_t end = (offset + size) / unit * unit;
    if (start >= end) return true;
    fpunchhole_t request{};
    request.fp_offset = static_cast<off_t>(start);
    request.fp_length = static_cast<off_t>(end - start);
    return fcntl(fileno(file), F_PUNCHHOLE, &request) == 0;
#elif defined(_WIN32)
    const HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file)));
    if (handle == INVALID_HANDLE_VALUE) return false;
    // Zeroing a range releases its storage only in a file marked as sparse.
    DWORD returned = 0;
    if (!DeviceIoControl(handle, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr)) return false;
    FILE_ZERO_DATA_INFORMATION range;
    range.FileOffset.QuadPart = static_cast<LONGLONG>(offset);
    range.BeyondFinalZero.QuadPart = static_cast<LONGLONG>(offset + size);
    return DeviceIoControl(handle, FSCTL_SET_ZERO_DATA, &range, sizeof(range), nullptr, 0, &returned, nullptr) != 0;
#else
    UNUSED(file);
    UNUSED(offset);
    return false;
#endif
}

int fseek64(FILE *file, int64_t offset, int whence) {
#ifdef _WIN32
    return _fseeki64(file, offset, whence);
#else
    return fseeko(file, static_cast<off_t>(offset), whence);
#endif
}

int64_t ftell64(FILE *file) {
#ifdef _WIN32
    return _ftelli64(file);
#else
    return static_cast<int64_t>(ftello(file));
#endif
}

} // namespace compio
namespace compio {

bool sync_file(FILE *file) {
    if (fflush(file) != 0) return false;
#ifdef _WIN32
    return _commit(_fileno(file)) == 0;
#else
    const int fd = fileno(file);
#ifdef __APPLE__
    if (fcntl(fd, F_FULLFSYNC) == 0) return true;
    if (errno != ENOTSUP && errno != EINVAL && errno != ENOTTY) return false;
#endif
    return fsync(fd) == 0;
#endif
}

bool sync_parent_directory(const std::string &path) {
#ifdef _WIN32
    (void)path;
    return true;
#else
    const size_t slash = path.find_last_of('/');
    std::string dir = slash == std::string::npos ? "." : path.substr(0, slash);
    if (dir.empty()) dir = "/";
    const int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY);
    if (fd < 0) return false;
    const bool ok = fsync(fd) == 0;
    close(fd);
    return ok;
#endif
}

} // namespace compio
