#pragma once

#include <cstddef>
#include <cstdint>

#if defined(__x86_64__) || defined(__i386__)
#include <immintrin.h>
#endif

namespace baseband_quantize {

// Input: 8-bit offset-binary Q,I pairs from the FPGA (0x80 is zero).
// Output: signed two's-complement I,Q for one polarization, packed in place.
// XOR 0x80 converts the encoding once, before retaining the upper 8/4/2 bits.
// For 4/2 bits, only the first bytes/2 or bytes/4 bytes remain valid.
inline void quantize8_scalar(uint8_t *buf, size_t bytes)
{
    size_t i = 0;
    for (; i + 1 < bytes; i += 2)
    {
        const uint8_t q = buf[i];
        const uint8_t in_phase = buf[i + 1];
        buf[i] = in_phase ^ 0x80;
        buf[i + 1] = q ^ 0x80;
    }
    if (i < bytes)
        buf[i] ^= 0x80;
}

inline void pack4_scalar(uint8_t *dst, const uint8_t *buf, size_t bytes)
{
    size_t in = 0;
    size_t out = 0;
    while (in + 1 < bytes)
    {
        // FPGA input is Q,I. VDIF stores I in the low nibble and Q in the
        // high nibble. Flip the offset-binary sign bits at the same time.
        dst[out++] = static_cast<uint8_t>(
            ((buf[in + 1] ^ 0x80) >> 4) |
            ((buf[in] ^ 0x80) & 0xf0));
        in += 2;
    }
}

inline void pack2_scalar(uint8_t *dst, const uint8_t *buf, size_t bytes)
{
    size_t in = 0;
    size_t out = 0;
    while (in + 3 < bytes)
    {
        // FPGA input is Q0,I0,Q1,I1. VDIF packs I0,Q0,I1,Q1 from the
        // least-significant to the most-significant two-bit field.
        const uint8_t q0 = (buf[in] ^ 0x80) >> 6;
        const uint8_t i0 = (buf[in + 1] ^ 0x80) >> 6;
        const uint8_t q1 = (buf[in + 2] ^ 0x80) >> 6;
        const uint8_t i1 = (buf[in + 3] ^ 0x80) >> 6;
        dst[out++] = static_cast<uint8_t>(
            i0 | (q0 << 2) | (i1 << 4) | (q1 << 6));
        in += 4;
    }
}

inline void quantize4_scalar(uint8_t *buf, size_t bytes)
{
    pack4_scalar(buf, buf, bytes);
}

inline void quantize2_scalar(uint8_t *buf, size_t bytes)
{
    pack2_scalar(buf, buf, bytes);
}

#if (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__x86_64__) || defined(__i386__))
__attribute__((target("avx512f,avx512bw")))
inline void quantize8_avx512(uint8_t *buf, size_t bytes)
{
    size_t i = 0;
    const __m512i sign_bits = _mm512_set1_epi8(static_cast<char>(0x80));
    while (i + 64 <= bytes)
    {
        const __m512i samples =
            _mm512_loadu_si512(reinterpret_cast<const void *>(buf + i));
        const __m512i iq = _mm512_or_si512(
            _mm512_slli_epi16(samples, 8),
            _mm512_srli_epi16(samples, 8));
        _mm512_storeu_si512(
            reinterpret_cast<void *>(buf + i),
            _mm512_xor_si512(iq, sign_bits));
        i += 64;
    }
    quantize8_scalar(buf + i, bytes - i);
}

// Each little-endian word holds Q,I. Keep Q's high nibble in place,
// move I's high nibble to bits 0..3 and flip both packed sign bits.
__attribute__((target("avx512f,avx512bw")))
inline void quantize4_avx512(uint8_t *buf, size_t bytes)
{
    size_t i = 0;
    for (; i + 64 <= bytes; i += 64)
    {
        const __m512i x = _mm512_loadu_si512(buf + i);
        const __m512i iq = _mm512_or_si512(
            _mm512_and_si512(x, _mm512_set1_epi16(0xf0)),
            _mm512_srli_epi16(x, 12));
        _mm512_mask_cvtepi16_storeu_epi8(buf + i / 2, 0xffffffffu,
            _mm512_xor_si512(iq, _mm512_set1_epi16(0x88)));
    }
    pack4_scalar(buf + i / 2, buf + i, bytes - i);
}

__attribute__((target("avx2")))
inline void quantize4_avx2(uint8_t *buf, size_t bytes)
{
    size_t i = 0;
    for (; i + 32 <= bytes; i += 32)
    {
        const __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(buf + i));
        const __m256i iq = _mm256_or_si256(
            _mm256_and_si256(x, _mm256_set1_epi16(0xf0)),
            _mm256_srli_epi16(x, 12));
        const __m256i words = _mm256_xor_si256(iq, _mm256_set1_epi16(0x88));
        const __m128i packed = _mm_packus_epi16(
            _mm256_castsi256_si128(words), _mm256_extracti128_si256(words, 1));
        _mm_storeu_si128(reinterpret_cast<__m128i *>(buf + i / 2), packed);
    }
    pack4_scalar(buf + i / 2, buf + i, bytes - i);
}

// Each masked component is 64 times its unsigned two-bit code.
// Pair weights [4,1] form 4*Q+I (max 960 before shifting, no saturation).
// Weights [1,16] combine two pairs in time order. Shift only once at the end.
__attribute__((target("avx512f,avx512bw")))
inline void quantize2_avx512(uint8_t *buf, size_t bytes)
{
    size_t i = 0;
    for (; i + 64 <= bytes; i += 64)
    {
        const __m512i x = _mm512_loadu_si512(buf + i);
        const __m512i codes = _mm512_and_si512(
            _mm512_xor_si512(x, _mm512_set1_epi8(-128)), _mm512_set1_epi8(-64));
        const __m512i pairs = _mm512_maddubs_epi16(codes, _mm512_set1_epi16(0x0104));
        const __m512i groups = _mm512_madd_epi16(pairs, _mm512_set1_epi32(0x00100001));
        _mm512_mask_cvtepi32_storeu_epi8(buf + i / 4, 0xffffu,
            _mm512_maskz_srli_epi32(0xffffu, groups, 6));
    }
    pack2_scalar(buf + i / 4, buf + i, bytes - i);
}

__attribute__((target("avx2")))
inline void quantize2_avx2(uint8_t *buf, size_t bytes)
{
    size_t i = 0;
    for (; i + 32 <= bytes; i += 32)
    {
        const __m256i x = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(buf + i));
        const __m256i codes = _mm256_and_si256(
            _mm256_xor_si256(x, _mm256_set1_epi8(-128)), _mm256_set1_epi8(-64));
        const __m256i pairs = _mm256_maddubs_epi16(codes, _mm256_set1_epi16(0x0104));
        const __m256i groups = _mm256_madd_epi16(pairs, _mm256_set1_epi32(0x00100001));
        const __m256i values = _mm256_srli_epi32(groups, 6);
        const __m128i words = _mm_packus_epi32(
            _mm256_castsi256_si128(values), _mm256_extracti128_si256(values, 1));
        _mm_storel_epi64(reinterpret_cast<__m128i *>(buf + i / 4),
                         _mm_packus_epi16(words, words));
    }
    pack2_scalar(buf + i / 4, buf + i, bytes - i);
}
#endif

inline void quantize8(uint8_t *buf, size_t bytes)
{
#if (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__x86_64__) || defined(__i386__))
    if (__builtin_cpu_supports("avx512f") &&
        __builtin_cpu_supports("avx512bw"))
    {
        quantize8_avx512(buf, bytes);
        return;
    }
#endif
    quantize8_scalar(buf, bytes);
}

inline void quantize4(uint8_t *buf, size_t bytes)
{
#if (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__x86_64__) || defined(__i386__))
    if (__builtin_cpu_supports("avx512f") &&
        __builtin_cpu_supports("avx512bw"))
    {
        quantize4_avx512(buf, bytes);
        return;
    }
    if (__builtin_cpu_supports("avx2"))
    {
        quantize4_avx2(buf, bytes);
        return;
    }
#endif
    quantize4_scalar(buf, bytes);
}

inline void quantize2(uint8_t *buf, size_t bytes)
{
#if (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__x86_64__) || defined(__i386__))
    if (__builtin_cpu_supports("avx512f") &&
        __builtin_cpu_supports("avx512bw"))
    {
        quantize2_avx512(buf, bytes);
        return;
    }
    if (__builtin_cpu_supports("avx2"))
    {
        quantize2_avx2(buf, bytes);
        return;
    }
#endif
    quantize2_scalar(buf, bytes);
}

} // namespace baseband_quantize
