#include <gtest/gtest.h>
#include <algorithm>
#include <cerrno>
#include <thread>
#include <tuple>
#include <vector>

#include "compio.h"

#include "sample_data.hpp"

class CompressorTest
    : public ::testing::TestWithParam<std::tuple<compio_compression_type, uint64_t, uint64_t>> {};

TEST_P(CompressorTest, RoundTripTest) {
    auto [compression_type, src_size, zeroes_percentage] = GetParam();
    compio_compressor compressor;
    compio_build_compressor_by_type(&compressor, compression_type);

    std::vector<char> dec_data(src_size, 0);
    std::copy_n(std::begin(html_data), src_size / zeroes_percentage, dec_data.begin());

    uint64_t buffer_size = compressor.get_bufsize(&compressor, src_size);
    std::vector<char> c_buffer(buffer_size);

    int ret = compressor.compress(&compressor, c_buffer.data(), &buffer_size, dec_data.data(), src_size);
    ASSERT_EQ(ret, 0);

    std::vector<char> dec_buffer(src_size);
    ret = compressor.decompress(&compressor, dec_buffer.data(), &src_size, c_buffer.data(), buffer_size);
    ASSERT_EQ(ret, 0);

    for (std::size_t i = 0; i < src_size; ++i) {
        ASSERT_EQ(dec_data[i], dec_buffer[i]);
    }
}

INSTANTIATE_TEST_CASE_P(
    CompressorTests, CompressorTest,
    ::testing::Combine(::testing::Values(compio_compression_type::COMPIO_COMPRESS_ZLIB,
                                         compio_compression_type::COMPIO_COMPRESS_LZ4,
                                         compio_compression_type::COMPIO_COMPRESS_ZSTD,
                                         compio_compression_type::COMPIO_COMPRESS_BROTLI),
                       ::testing::Values(128, 4096, sizeof(html_data)),
                       ::testing::Values(1, 2, 100, 10000000)));

namespace {

std::vector<char> compress_with(compio_compression_type type, int level, const std::vector<char> &src) {
    compio_compressor c;
    compio_build_compressor_by_type(&c, type);
    c.level = level;
    uint64_t size = c.get_bufsize(&c, src.size());
    std::vector<char> out(size);
    EXPECT_EQ(c.compress(&c, out.data(), &size, src.data(), src.size()), 0);
    out.resize(size);
    return out;
}

std::vector<char> compress_in_new_thread(compio_compression_type type, int level, const std::vector<char> &src) {
    std::vector<char> out;
    std::thread([&] { out = compress_with(type, level, src); }).join();
    return out;
}

}  // namespace

class ReusedCodecStateTest : public ::testing::TestWithParam<compio_compression_type> {
protected:
    std::vector<char> src = std::vector<char>(std::begin(html_data), std::begin(html_data) + 4096);
};

// A thread keeps the codec's state between calls; what it writes must not depend on what it coded before.
TEST_P(ReusedCodecStateTest, OutputMatchesAFreshThreadAcrossLevels) {
    const compio_compression_type type = GetParam();
    const std::vector<char> fresh = compress_in_new_thread(type, 1, src);
    compress_with(type, 9, src);
    EXPECT_EQ(compress_with(type, 1, src), fresh);
    EXPECT_EQ(compress_with(type, 1, src), fresh);
}

TEST_P(ReusedCodecStateTest, ErrorsLeaveTheStateUsable) {
    const compio_compression_type type = GetParam();
    compio_compressor c;
    compio_build_compressor_by_type(&c, type);
    const std::vector<char> packed = compress_with(type, c.level, src);
    std::vector<char> out(src.size());

    uint64_t small = 16;
    errno = 0;
    EXPECT_EQ(c.compress(&c, out.data(), &small, src.data(), src.size()), -1);
    EXPECT_EQ(errno, ENOBUFS);

    uint64_t short_out = src.size() / 2;
    EXPECT_EQ(c.decompress(&c, out.data(), &short_out, packed.data(), packed.size()), -1);

    uint64_t full = out.size();
    errno = 0;
    EXPECT_EQ(c.decompress(&c, out.data(), &full, packed.data(), packed.size() / 2), -1);
    EXPECT_NE(errno, 0);

    EXPECT_EQ(compress_with(type, c.level, src), packed);
    full = out.size();
    ASSERT_EQ(c.decompress(&c, out.data(), &full, packed.data(), packed.size()), 0);
    EXPECT_EQ(full, src.size());
    EXPECT_EQ(out, src);
}

INSTANTIATE_TEST_CASE_P(Codecs, ReusedCodecStateTest,
                        ::testing::Values(compio_compression_type::COMPIO_COMPRESS_ZLIB,
                                          compio_compression_type::COMPIO_COMPRESS_ZSTD));
