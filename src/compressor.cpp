#include <brotli/decode.h>
#include <brotli/encode.h>
#include <errno.h>
#include <limits.h>
#include <lz4.h>
#include <stdint.h>
#include <string.h>
#include <zlib.h>
#include <zstd.h>

#include <memory>

#include "compio.h"

namespace {

// A codec's state costs more to set up than a small block costs to code, so
// each thread keeps one for the codecs that would build it on every call.
struct deflate_stream {
    z_stream stream{};
    int level = 0;
    bool ready = false;
    ~deflate_stream() {
        if (ready) deflateEnd(&stream);
    }
    z_stream *at_level(int wanted) {
        if (ready && level != wanted) {
            deflateEnd(&stream);
            ready = false;
        }
        if (!ready) {
            stream = z_stream{};
            if (deflateInit(&stream, wanted) != Z_OK) return nullptr;
            ready = true;
            level = wanted;
        } else if (deflateReset(&stream) != Z_OK) {
            return nullptr;
        }
        return &stream;
    }
};

struct inflate_stream {
    z_stream stream{};
    bool ready = false;
    ~inflate_stream() {
        if (ready) inflateEnd(&stream);
    }
    z_stream *reset() {
        if (!ready) {
            stream = z_stream{};
            if (inflateInit(&stream) != Z_OK) return nullptr;
            ready = true;
        } else if (inflateReset(&stream) != Z_OK) {
            return nullptr;
        }
        return &stream;
    }
};

ZSTD_CCtx *zstd_cctx() {
    thread_local std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)> ctx(ZSTD_createCCtx(), ZSTD_freeCCtx);
    return ctx.get();
}

ZSTD_DCtx *zstd_dctx() {
    thread_local std::unique_ptr<ZSTD_DCtx, decltype(&ZSTD_freeDCtx)> ctx(ZSTD_createDCtx(), ZSTD_freeDCtx);
    return ctx.get();
}

}  // namespace

int dummy_compress(const struct compio_compressor*, void *dst, uint64_t *dst_size, const void *src, uint64_t src_size) {
    if (*dst_size < src_size) {
        errno = ENOBUFS;
        return -1;
    }
    memcpy(dst, src, src_size);
    *dst_size = src_size;
    return 0;
}

int dummy_decompress(const struct compio_compressor* comp, void *dst, uint64_t *dst_size, const void *src, uint64_t src_size) {
    return dummy_compress(comp, dst, dst_size, src, src_size);
}

uint64_t dummy_get_bufsize(const struct compio_compressor*, uint64_t src_size) { return src_size; }

void compio_build_dummy_compressor(compio_compressor *result) {
    result->compress = dummy_compress;
    result->decompress = dummy_decompress;
    result->get_bufsize = dummy_get_bufsize;
    result->compression_type = COMPIO_COMPRESS_DUMMY;
    result->level = 0;
}

int zlib_compress(const struct compio_compressor* comp, void *dst, uint64_t *dst_size, const void *src, uint64_t src_size) {
    if (src_size <= UINT_MAX && *dst_size <= UINT_MAX) {
        thread_local deflate_stream deflater;
        if (z_stream *s = deflater.at_level(comp->level)) {
            s->next_in = (Bytef *)src;
            s->avail_in = (uInt)src_size;
            s->next_out = (Bytef *)dst;
            s->avail_out = (uInt)*dst_size;
            const int ret = deflate(s, Z_FINISH);
            if (ret == Z_STREAM_END) {
                *dst_size = s->total_out;
                return 0;
            }
            errno = ret == Z_OK || ret == Z_BUF_ERROR ? ENOBUFS : EIO;
            return -1;
        }
    }

    uLongf compressed_size = (uLongf)*dst_size;

    int ret = compress2((Bytef *)dst, &compressed_size, (const Bytef *)src, (uLong)src_size,
                        comp->level);

    if (ret == Z_OK) {
        *dst_size = compressed_size;
        return 0;
    } else if (ret == Z_BUF_ERROR) {
        errno = ENOBUFS;
        return -1;
    } else {
        errno = EIO;
        return -1;
    }
}

int zlib_decompress(const struct compio_compressor*, void *dst, uint64_t *dst_size, const void *src, uint64_t src_size) {
    if (src_size <= UINT_MAX && *dst_size <= UINT_MAX) {
        thread_local inflate_stream inflater;
        if (z_stream *s = inflater.reset()) {
            s->next_in = (Bytef *)src;
            s->avail_in = (uInt)src_size;
            s->next_out = (Bytef *)dst;
            s->avail_out = (uInt)*dst_size;
            const int ret = inflate(s, Z_FINISH);
            if (ret == Z_STREAM_END) {
                *dst_size = s->total_out;
                return 0;
            }
            // As uncompress: no room left is ENOBUFS, input that ends early is corrupt.
            errno = (ret == Z_BUF_ERROR || ret == Z_OK) && s->avail_out == 0 ? ENOBUFS : EIO;
            return -1;
        }
    }

    uLongf decompressed_size = (uLongf)*dst_size;

    int ret = uncompress((Bytef *)dst, &decompressed_size, (const Bytef *)src, (uLong)src_size);

    if (ret == Z_OK) {
        *dst_size = decompressed_size;
        return 0;
    } else if (ret == Z_BUF_ERROR) {
        errno = ENOBUFS;
        return -1;
    } else {
        errno = EIO;
        return -1;
    }
}

uint64_t zlib_get_bufsize(const struct compio_compressor*, uint64_t src_size) {
    /*
    source:
    https://refspecs.linuxbase.org/LSB_3.0.0/LSB-Core-generic/LSB-Core-generic/zlib-compress2-1.html#:~:text=(sourceLen%20%EF%BF%BD%201.001)%20%2B%2012
    */
    return src_size + src_size / 1000 + 12;
}

void compio_build_zlib_compressor_with_level(compio_compressor *result, int level) {
    result->compress = zlib_compress;
    result->decompress = zlib_decompress;
    result->get_bufsize = zlib_get_bufsize;
    result->compression_type = COMPIO_COMPRESS_ZLIB;
    result->level = level;
}

void compio_build_zlib_compressor(compio_compressor *result) {
    compio_build_zlib_compressor_with_level(result, Z_DEFAULT_COMPRESSION);
} 

/**
 * @brief Compress data using LZ4 algorithm
 *
 * @param dst Destination buffer for compressed data
 * @param dst_size Pointer to destination buffer size (input/output)
 * @param src Source data buffer
 * @param src_size Source data size in bytes
 * @return 0 on success, -1 on error (sets errno to ENOBUFS if buffer too small, EINVAL if size too
 * large)
 */
int lz4_compress(const struct compio_compressor* comp, void *dst, uint64_t *dst_size, const void *src, uint64_t src_size) {
    if (src_size > INT_MAX || *dst_size > INT_MAX) {
        errno = EINVAL;
        return -1;
    }

    int compressed_size = 
        LZ4_compress_fast((const char *)src, (char *)dst, (int)src_size, (int)*dst_size, comp->level);

    if (compressed_size <= 0) {
        errno = ENOBUFS;
        return -1;
    }

    *dst_size = compressed_size;
    return 0;
}

/**
 * @brief Decompress LZ4 compressed data
 *
 * @param dst Destination buffer for decompressed data
 * @param dst_size Pointer to destination buffer size (input/output)
 * @param src Compressed source data buffer
 * @param src_size Compressed data size in bytes
 * @return 0 on success, -1 on error (sets errno to EIO on decompression failure, EINVAL if size too
 * large)
 */
int lz4_decompress(const struct compio_compressor*, void *dst, uint64_t *dst_size, const void *src, uint64_t src_size) {
    if (src_size > INT_MAX || *dst_size > INT_MAX) {
        errno = EINVAL;
        return -1;
    }

    int decompressed_size =
        LZ4_decompress_safe((const char *)src, (char *)dst, (int)src_size, (int)*dst_size);

    if (decompressed_size < 0) {
        errno = EIO;
        return -1;
    }

    *dst_size = decompressed_size;
    return 0;
}

/**
 * @brief Get maximum buffer size needed for LZ4 compression
 *
 * @param src_size Size of data to be compressed
 * @return Maximum possible size of compressed data, or 0 if size too large
 */
uint64_t lz4_get_bufsize(const struct compio_compressor*, uint64_t src_size) {
    if (src_size > INT_MAX) {
        return 0;
    }
    return LZ4_compressBound((int)src_size);
}

void compio_build_lz4_compressor_with_level(compio_compressor *result, int level) {
    result->compress = lz4_compress;
    result->decompress = lz4_decompress;
    result->get_bufsize = lz4_get_bufsize;
    result->compression_type = COMPIO_COMPRESS_LZ4;
    result->level = level;
}

void compio_build_lz4_compressor(compio_compressor *result) {
    compio_build_lz4_compressor_with_level(result, 1);
}

/**
 * @brief Compress data using Zstandard algorithm
 *
 * @param dst Destination buffer for compressed data
 * @param dst_size Pointer to destination buffer size (input/output)
 * @param src Source data buffer
 * @param src_size Source data size in bytes
 * @return 0 on success, -1 on error (sets errno to ENOBUFS if buffer too small)
 */
int zstd_compress(const struct compio_compressor* comp, void *dst, uint64_t *dst_size, const void *src, uint64_t src_size) {
    ZSTD_CCtx *ctx = zstd_cctx();
    size_t compressed_size = ctx ? ZSTD_compressCCtx(ctx, dst, *dst_size, src, src_size, comp->level)
                                 : ZSTD_compress(dst, *dst_size, src, src_size, comp->level);

    if (ZSTD_isError(compressed_size)) {
        errno = ENOBUFS;
        return -1;
    }

    *dst_size = compressed_size;
    return 0;
}

/**
 * @brief Decompress Zstandard compressed data
 *
 * @param dst Destination buffer for decompressed data
 * @param dst_size Pointer to destination buffer size (input/output)
 * @param src Compressed source data buffer
 * @param src_size Compressed data size in bytes
 * @return 0 on success, -1 on error (sets errno to EIO on decompression failure)
 */
int zstd_decompress(const struct compio_compressor*, void *dst, uint64_t *dst_size, const void *src, uint64_t src_size) {
    ZSTD_DCtx *ctx = zstd_dctx();
    size_t decompressed_size = ctx ? ZSTD_decompressDCtx(ctx, dst, *dst_size, src, src_size)
                                   : ZSTD_decompress(dst, *dst_size, src, src_size);

    if (ZSTD_isError(decompressed_size)) {
        errno = EIO;
        return -1;
    }

    *dst_size = decompressed_size;
    return 0;
}

/**
 * @brief Get maximum buffer size needed for Zstandard compression
 *
 * @param src_size Size of data to be compressed
 * @return Maximum possible size of compressed data
 */
uint64_t zstd_get_bufsize(const struct compio_compressor*, uint64_t src_size) { return ZSTD_compressBound(src_size); }

void compio_build_zstd_compressor_with_level(compio_compressor *result, int level) {
    result->compress = zstd_compress;
    result->decompress = zstd_decompress;
    result->get_bufsize = zstd_get_bufsize;
    result->compression_type = COMPIO_COMPRESS_ZSTD;
    result->level = level;
}

void compio_build_zstd_compressor(compio_compressor *result) {
    compio_build_zstd_compressor_with_level(result, 5);
}

/**
 * @brief Compress data using Brotli algorithm
 *
 * @param dst Destination buffer for compressed data
 * @param dst_size Pointer to destination buffer size (input/output)
 * @param src Source data buffer
 * @param src_size Source data size in bytes
 * @return 0 on success, -1 on error (sets errno to ENOBUFS if buffer too small)
 */
int brotli_compress(const struct compio_compressor* comp, void *dst, uint64_t *dst_size, const void *src, uint64_t src_size) {
    size_t encoded_size = *dst_size;

    int result =
        BrotliEncoderCompress(comp->level, BROTLI_DEFAULT_WINDOW, BROTLI_DEFAULT_MODE,
                              src_size, (const uint8_t *)src, &encoded_size, (uint8_t *)dst);

    if (!result) {
        errno = ENOBUFS;
        return -1;
    }

    *dst_size = encoded_size;
    return 0;
}

/**
 * @brief Decompress Brotli compressed data
 *
 * @param dst Destination buffer for decompressed data
 * @param dst_size Pointer to destination buffer size (input/output)
 * @param src Compressed source data buffer
 * @param src_size Compressed data size in bytes
 * @return 0 on success, -1 on error (sets errno to EIO on decompression failure)
 */
int brotli_decompress(const struct compio_compressor*, void *dst, uint64_t *dst_size, const void *src, uint64_t src_size) {
    size_t decoded_size = *dst_size;

    BrotliDecoderResult result =
        BrotliDecoderDecompress(src_size, (const uint8_t *)src, &decoded_size, (uint8_t *)dst);

    if (result != BROTLI_DECODER_RESULT_SUCCESS) {
        errno = EIO;
        return -1;
    }

    *dst_size = decoded_size;
    return 0;
}

/**
 * @brief Get maximum buffer size needed for Brotli compression
 *
 * @param src_size Size of data to be compressed
 * @return Maximum possible size of compressed data
 */
uint64_t brotli_get_bufsize(const struct compio_compressor*, uint64_t src_size) { return BrotliEncoderMaxCompressedSize(src_size); }

void compio_build_brotli_compressor_with_level(compio_compressor *result, int level) {
    result->compress = brotli_compress;
    result->decompress = brotli_decompress;
    result->get_bufsize = brotli_get_bufsize;
    result->compression_type = COMPIO_COMPRESS_BROTLI;
    result->level = level;
}

void compio_build_brotli_compressor(compio_compressor *result) {
    compio_build_brotli_compressor_with_level(result, 5);
}

/**
 * @brief Build compressor based on compression type
 *
 * @param result Pointer to compressor structure to initialize
 * @param type Compression type to use
 */
int compio_build_compressor_by_type(compio_compressor *result, compio_compression_type type) {
    switch (type) {
    case COMPIO_COMPRESS_DUMMY:
        compio_build_dummy_compressor(result);
        return COMPIO_SUCCESS;
    case COMPIO_COMPRESS_ZLIB:
        compio_build_zlib_compressor(result);
        return COMPIO_SUCCESS;
    case COMPIO_COMPRESS_LZ4:
        compio_build_lz4_compressor(result);
        return COMPIO_SUCCESS;
    case COMPIO_COMPRESS_ZSTD:
        compio_build_zstd_compressor(result);
        return COMPIO_SUCCESS;
    case COMPIO_COMPRESS_BROTLI:
        compio_build_brotli_compressor(result);
        return COMPIO_SUCCESS;
    default:
        // a substitute codec would decode blocks into garbage without any error
        errno = ENOTSUP;
        return COMPIO_ERROR;
    }
}
