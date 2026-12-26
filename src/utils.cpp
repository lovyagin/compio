#include "compio/utils.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <system_error>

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
#include <sys/stat.h>
#include <intrin.h>
#else
#include <fcntl.h>
#include <sys/file.h>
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

#if (defined(__GNUC__) || defined(__clang__)) && defined(__x86_64__)
#include <immintrin.h>
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
#include <arm_acle.h>
#elif defined(__SSE4_2__)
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

#if (defined(__GNUC__) || defined(__clang__)) && defined(__x86_64__)
    #define COMPIO_HAVE_HW_CRC 1
    #define COMPIO_HAVE_VPCLMUL 1
    #define COMPIO_HW_CRC_TARGET __attribute__((target("sse4.2")))

    COMPIO_HW_CRC_TARGET static inline uint64_t crc32c_u64(uint64_t c, const uint8_t *p) {
        uint64_t v;
        std::memcpy(&v, p, sizeof(v));
        return _mm_crc32_u64(c, v);
    }
    COMPIO_HW_CRC_TARGET static inline uint64_t crc32c_u8(uint64_t c, uint8_t b) {
        return _mm_crc32_u8(static_cast<uint32_t>(c), b);
    }
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_AMD64))
    #define COMPIO_HAVE_HW_CRC 1
    #define COMPIO_HW_CRC_TARGET

    static inline uint64_t crc32c_u64(uint64_t c, const uint8_t *p) {
        unsigned __int64 v;
        std::memcpy(&v, p, sizeof(v));
        return _mm_crc32_u64(c, v);
    }
    static inline uint64_t crc32c_u8(uint64_t c, uint8_t b) {
        return _mm_crc32_u8(static_cast<unsigned int>(c), b);
    }
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__aarch64__) && defined(__ARM_FEATURE_CRC32)
    #define COMPIO_HAVE_HW_CRC 1
    #define COMPIO_HW_CRC_TARGET

    static inline uint64_t crc32c_u64(uint64_t c, const uint8_t *p) {
        uint64_t v;
        std::memcpy(&v, p, sizeof(v));
        return __crc32cd(static_cast<uint32_t>(c), v);
    }
    static inline uint64_t crc32c_u8(uint64_t c, uint8_t b) {
        return __crc32cb(static_cast<uint32_t>(c), b);
    }
#endif

#if defined(COMPIO_HAVE_HW_CRC)
// The crc32 instruction (crc32cx on arm64) has a latency of three cycles and a throughput of one,
// so three independent lanes run about three times faster than one chain; the
// lanes are joined by shifting a CRC over the zeros of the following lanes.
static constexpr size_t crc32c_long = 8192;
static constexpr size_t crc32c_short = 256;
static uint32_t crc32c_long_shift[4][256];
static uint32_t crc32c_short_shift[4][256];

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

// A guarded static costs one load per call where std::call_once calls pthread_once.
static void init_crc32c_shift() {
    static const bool ready = [] {
        crc32c_zeros(crc32c_long_shift, crc32c_long);
        crc32c_zeros(crc32c_short_shift, crc32c_short);
        return true;
    }();
    UNUSED(ready);
}

static inline uint64_t crc32c_shift(const uint32_t zeros[4][256], uint64_t crc) {
    return zeros[0][crc & 0xff] ^ zeros[1][(crc >> 8) & 0xff] ^ zeros[2][(crc >> 16) & 0xff] ^
           zeros[3][(crc >> 24) & 0xff];
}

template <size_t lane>
COMPIO_HW_CRC_TARGET static inline uint64_t crc32c_lanes(uint64_t crc0, const uint8_t *&p, size_t &size,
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

#if defined(COMPIO_HAVE_VPCLMUL)
static constexpr size_t crc32c_fold_min = 256;

// x^n mod P, bit-reflected like the CRC itself.
static constexpr uint32_t crc32c_xn(unsigned n) {
    uint64_t r = 1;
    for (unsigned i = 0; i < n; ++i) {
        r <<= 1;
        if (r >> 32) r ^= 0x11EDC6F41ull;
    }
    uint32_t reflected = 0;
    for (int i = 0; i < 32; ++i) reflected |= static_cast<uint32_t>((r >> i) & 1) << (31 - i);
    return reflected;
}

template <unsigned n>
static constexpr uint32_t crc32c_xn_v = crc32c_xn(n);

// Multiplier pair that carries a 128-bit lane forward over distance bytes.
#define COMPIO_CRC32C_FOLD(distance) crc32c_xn_v<8 * (distance) + 31>, 0, crc32c_xn_v<8 * (distance) - 33>, 0

alignas(16) static constexpr uint32_t crc32c_k256[4] = {COMPIO_CRC32C_FOLD(256)};
alignas(16) static constexpr uint32_t crc32c_k64[4] = {COMPIO_CRC32C_FOLD(64)};
// Carries the first three lanes of a 512-bit register onto the last one.
alignas(64) static constexpr uint32_t crc32c_ktail[16] = {COMPIO_CRC32C_FOLD(48), COMPIO_CRC32C_FOLD(32),
                                                          COMPIO_CRC32C_FOLD(16), 0, 0, 0, 0};

#define COMPIO_VPCLMUL_TARGET __attribute__((target("avx512f,vpclmulqdq,pclmul,sse4.2")))

COMPIO_VPCLMUL_TARGET static inline __m512i crc32c_fold512(__m512i x, __m512i k, __m512i next) {
    return _mm512_ternarylogic_epi64(_mm512_clmulepi64_epi128(x, k, 0x00), _mm512_clmulepi64_epi128(x, k, 0x11), next,
                                     0x96);
}

// Folds the data as sixteen 128-bit lanes with carry-less multiplication, which
// moves 256 bytes per step where the crc32 lanes move 24, and hands the crc32
// instruction the last 16 bytes of state.
COMPIO_VPCLMUL_TARGET static uint64_t crc32c_vpclmul512(uint64_t c, const uint8_t *&p, size_t &size) {
    __m512i x0 = _mm512_xor_si512(_mm512_loadu_si512(p), _mm512_zextsi128_si512(_mm_cvtsi32_si128(static_cast<int>(c))));
    __m512i x1 = _mm512_loadu_si512(p + 64);
    __m512i x2 = _mm512_loadu_si512(p + 128);
    __m512i x3 = _mm512_loadu_si512(p + 192);
    p += 256;
    size -= 256;
    const __m512i k256 = _mm512_broadcast_i32x4(_mm_load_si128(reinterpret_cast<const __m128i *>(crc32c_k256)));
    for (; size >= 256; p += 256, size -= 256) {
        x0 = crc32c_fold512(x0, k256, _mm512_loadu_si512(p));
        x1 = crc32c_fold512(x1, k256, _mm512_loadu_si512(p + 64));
        x2 = crc32c_fold512(x2, k256, _mm512_loadu_si512(p + 128));
        x3 = crc32c_fold512(x3, k256, _mm512_loadu_si512(p + 192));
    }
    const __m512i k64 = _mm512_broadcast_i32x4(_mm_load_si128(reinterpret_cast<const __m128i *>(crc32c_k64)));
    x0 = crc32c_fold512(x0, k64, x1);
    x0 = crc32c_fold512(x0, k64, x2);
    x0 = crc32c_fold512(x0, k64, x3);
    for (; size >= 64; p += 64, size -= 64) x0 = crc32c_fold512(x0, k64, _mm512_loadu_si512(p));
    const __m512i tail = _mm512_load_si512(crc32c_ktail);
    const __m512i y = _mm512_ternarylogic_epi64(_mm512_clmulepi64_epi128(x0, tail, 0x00),
                                                _mm512_clmulepi64_epi128(x0, tail, 0x11),
                                                _mm512_maskz_mov_epi64(0xc0, x0), 0x96);
    const __m128i x = _mm_xor_si128(
        _mm_xor_si128(_mm512_castsi512_si128(y), _mm512_extracti32x4_epi32(y, 1)),
        _mm_xor_si128(_mm512_extracti32x4_epi32(y, 2), _mm512_extracti32x4_epi32(y, 3)));
    c = _mm_crc32_u64(0, static_cast<uint64_t>(_mm_cvtsi128_si64(x)));
    return _mm_crc32_u64(c, static_cast<uint64_t>(_mm_extract_epi64(x, 1)));
}

#define COMPIO_VPCLMUL256_TARGET __attribute__((target("avx2,vpclmulqdq,pclmul,sse4.2")))

alignas(16) static constexpr uint32_t crc32c_k128[4] = {COMPIO_CRC32C_FOLD(128)};
alignas(16) static constexpr uint32_t crc32c_k32[4] = {COMPIO_CRC32C_FOLD(32)};
alignas(16) static constexpr uint32_t crc32c_k16[4] = {COMPIO_CRC32C_FOLD(16)};

COMPIO_VPCLMUL256_TARGET static inline __m256i crc32c_fold256(__m256i x, __m256i k, __m256i next) {
    return _mm256_xor_si256(
        _mm256_xor_si256(_mm256_clmulepi64_epi128(x, k, 0x00), _mm256_clmulepi64_epi128(x, k, 0x11)), next);
}

COMPIO_VPCLMUL256_TARGET static inline __m256i crc32c_load256(const uint8_t *at) {
    return _mm256_loadu_si256(reinterpret_cast<const __m256i *>(at));
}

// The same folding on 256-bit registers, for CPUs with VPCLMULQDQ but without
// AVX-512: eight lanes, 128 bytes per step.
COMPIO_VPCLMUL256_TARGET static uint64_t crc32c_vpclmul256(uint64_t c, const uint8_t *&p, size_t &size) {
    __m256i x0 = _mm256_xor_si256(crc32c_load256(p), _mm256_zextsi128_si256(_mm_cvtsi32_si128(static_cast<int>(c))));
    __m256i x1 = crc32c_load256(p + 32);
    __m256i x2 = crc32c_load256(p + 64);
    __m256i x3 = crc32c_load256(p + 96);
    p += 128;
    size -= 128;
    const __m256i k128 = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i *>(crc32c_k128)));
    for (; size >= 128; p += 128, size -= 128) {
        x0 = crc32c_fold256(x0, k128, crc32c_load256(p));
        x1 = crc32c_fold256(x1, k128, crc32c_load256(p + 32));
        x2 = crc32c_fold256(x2, k128, crc32c_load256(p + 64));
        x3 = crc32c_fold256(x3, k128, crc32c_load256(p + 96));
    }
    const __m256i k32 = _mm256_broadcastsi128_si256(_mm_load_si128(reinterpret_cast<const __m128i *>(crc32c_k32)));
    x0 = crc32c_fold256(x0, k32, x1);
    x0 = crc32c_fold256(x0, k32, x2);
    x0 = crc32c_fold256(x0, k32, x3);
    for (; size >= 32; p += 32, size -= 32) x0 = crc32c_fold256(x0, k32, crc32c_load256(p));
    const __m128i k16 = _mm_load_si128(reinterpret_cast<const __m128i *>(crc32c_k16));
    const __m128i lo = _mm256_castsi256_si128(x0);
    const __m128i x = _mm_xor_si128(_mm_xor_si128(_mm_clmulepi64_si128(lo, k16, 0x00), _mm_clmulepi64_si128(lo, k16, 0x11)),
                                    _mm256_extracti128_si256(x0, 1));
    c = _mm_crc32_u64(0, static_cast<uint64_t>(_mm_cvtsi128_si64(x)));
    return _mm_crc32_u64(c, static_cast<uint64_t>(_mm_extract_epi64(x, 1)));
}

enum class crc32c_fold_width { none, ymm, zmm };

static crc32c_fold_width crc32c_fold_support() {
    static const crc32c_fold_width width = !__builtin_cpu_supports("vpclmulqdq") ? crc32c_fold_width::none
                                           : __builtin_cpu_supports("avx512f")   ? crc32c_fold_width::zmm
                                           : __builtin_cpu_supports("avx2")      ? crc32c_fold_width::ymm
                                                                                 : crc32c_fold_width::none;
    return width;
}
#endif

#if defined(COMPIO_HAVE_VPCLMUL)
template <uint64_t (*fold)(uint64_t, const uint8_t *&, size_t &)>
COMPIO_HW_CRC_TARGET static uint32_t crc32c_folded(uint32_t crc, const uint8_t *data, size_t size) {
    uint64_t c = ~crc;
    const uint8_t *p = data;
    if (size >= crc32c_fold_min) c = fold(c, p, size);
    for (; size >= sizeof(uint64_t); size -= sizeof(uint64_t), p += sizeof(uint64_t)) c = crc32c_u64(c, p);
    for (; size > 0; --size) c = crc32c_u8(c, *p++);
    return ~static_cast<uint32_t>(c);
}
#endif

COMPIO_HW_CRC_TARGET static uint32_t crc32c_laned(uint32_t crc, const uint8_t *data, size_t size) {
    uint64_t c = ~crc;
    const uint8_t *p = data;
    init_crc32c_shift();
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

static uint32_t crc32c_hw(uint32_t crc, const uint8_t *data, size_t size) {
#if defined(COMPIO_HAVE_VPCLMUL)
    const crc32c_fold_width width = size >= crc32c_fold_min ? crc32c_fold_support() : crc32c_fold_width::none;
    if (width == crc32c_fold_width::zmm) return crc32c_folded<crc32c_vpclmul512>(crc, data, size);
    if (width == crc32c_fold_width::ymm) return crc32c_folded<crc32c_vpclmul256>(crc, data, size);
#endif
    return crc32c_laned(crc, data, size);
}

static bool has_hw_crc() {
#if defined(__aarch64__)
    return true; // built for a target that has the crc32 instructions (__ARM_FEATURE_CRC32)
#elif defined(_MSC_VER) && !defined(__clang__)
    int info[4];
    __cpuid(info, 1);
    return (info[2] & (1 << 20)) != 0; // SSE4.2 is bit 20 of ECX
#else
    return __builtin_cpu_supports("sse4.2");
#endif
}
#endif

uint32_t crc32c_continue(uint32_t crc, const uint8_t *data, size_t size) {
#if defined(COMPIO_HAVE_HW_CRC)
    if (has_hw_crc()) return crc32c_hw(crc, data, size);
#endif
    return crc32c_sw(crc, data, size);
}

std::vector<crc32c_variant> crc32c_variants() {
    std::vector<crc32c_variant> found{{"table", crc32c_sw}};
#if defined(COMPIO_HAVE_HW_CRC)
    if (has_hw_crc()) found.push_back({"instruction", crc32c_laned});
#endif
#if defined(COMPIO_HAVE_VPCLMUL)
    if (__builtin_cpu_supports("vpclmulqdq") && __builtin_cpu_supports("avx2")) {
        found.push_back({"avx2", crc32c_folded<crc32c_vpclmul256>});
    }
    if (__builtin_cpu_supports("vpclmulqdq") && __builtin_cpu_supports("avx512f")) {
        found.push_back({"avx512", crc32c_folded<crc32c_vpclmul512>});
    }
#endif
    return found;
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
    static_assert(sizeof(off_t) == sizeof(int64_t), "files past 2 GiB need _FILE_OFFSET_BITS=64");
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

bool lock_file(FILE *file, bool exclusive) {
#ifdef _WIN32
    const HANDLE handle = reinterpret_cast<HANDLE>(_get_osfhandle(_fileno(file)));
    // Locked bytes cannot be read through other handles, so the byte is one no archive reaches.
    OVERLAPPED where{};
    where.OffsetHigh = 0x7FFFFFFF;
    const DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
    if (LockFileEx(handle, flags, 0, 1, 0, &where)) return true;
    const DWORD error = GetLastError();
    if (error != ERROR_LOCK_VIOLATION && error != ERROR_IO_PENDING) return true;
#else
    int result = 0;
    do {
        result = flock(fileno(file), (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB);
    } while (result != 0 && errno == EINTR);
    if (result == 0 || errno != EWOULDBLOCK) return true;
#endif
    errno = EBUSY;
    return false;
}

void unlock_file(FILE *file) {
#ifdef _WIN32
    (void)file; // a child process does not inherit the lock
#else
    flock(fileno(file), LOCK_UN);
#endif
}

void close_on_exec(FILE *file) {
#ifdef _WIN32
    (void)file;
#else
    fcntl(fileno(file), F_SETFD, FD_CLOEXEC);
#endif
}

bool is_regular_file(FILE *file) {
#ifdef _WIN32
    struct _stat64 st;
    const bool known = _fstat64(_fileno(file), &st) == 0;
    const bool directory = known && (st.st_mode & _S_IFMT) == _S_IFDIR;
    const bool regular = known && (st.st_mode & _S_IFMT) == _S_IFREG;
#else
    struct stat st;
    const bool known = fstat(fileno(file), &st) == 0;
    const bool directory = known && S_ISDIR(st.st_mode);
    const bool regular = known && S_ISREG(st.st_mode);
#endif
    if (!regular) errno = directory ? EISDIR : EINVAL;
    return regular;
}

std::string resolved_path(const std::string &path) {
    try {
        return std::filesystem::canonical(path).string();
    } catch (const std::system_error &) {
        return path;
    }
}

bool resize_file(FILE *file, uint64_t size) {
#ifdef _WIN32
    return _chsize_s(_fileno(file), static_cast<int64_t>(size)) == 0;
#else
    return ftruncate(fileno(file), static_cast<off_t>(size)) == 0;
#endif
}

} // namespace compio
