#include "baseband_quantize.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <random>

using Quantizer = void (*)(uint8_t *, size_t);

static bool check_packing(const char *name, Quantizer reference, Quantizer candidate)
{
    constexpr size_t frame = 8192;
    alignas(64) std::array<uint8_t, frame + 128> input{};
    std::mt19937 random(42);
    for (auto &value : input)
        value = static_cast<uint8_t>(random());

    auto check = [&](size_t offset, size_t bytes) {
        alignas(64) auto expected = input;
        alignas(64) auto actual = input;
        reference(expected.data() + offset, bytes);
        candidate(actual.data() + offset, bytes);
        // Include the unused suffix and guard bytes to catch wide stores.
        if (actual == expected)
            return true;
        std::fprintf(stderr, "%s failed at offset %zu, length %zu\n", name, offset, bytes);
        return false;
    };
    for (size_t offset = 0; offset < 64; ++offset)
    {
        for (size_t bytes = 0; bytes <= 132; ++bytes)
            if (!check(offset, bytes))
                return false;
        if (!check(offset, frame))
            return false;
    }
    // Exercise every Q,I byte combination in complete FPGA frames.
    for (size_t base = 0; base < 65536; base += frame / 2)
    {
        for (size_t i = 0; i < frame / 2; ++i)
        {
            input[2 * i] = static_cast<uint8_t>((base + i) >> 8);
            input[2 * i + 1] = static_cast<uint8_t>(base + i);
        }
        if (!check(0, frame))
            return false;
    }
    input.fill(0x80);
    return check(0, frame);
}

int main()
{
    std::array<uint8_t, 4> eight_bit{{0x00, 0x7f, 0x80, 0xff}};
    baseband_quantize::quantize8(eight_bit.data(), eight_bit.size());
    if (eight_bit != std::array<uint8_t, 4>{{0xff, 0x80, 0x7f, 0x00}})
        return 1;

    std::array<uint8_t, 4> four_bit{{0x00, 0x10, 0xa0, 0xf0}};
    baseband_quantize::quantize4(four_bit.data(), four_bit.size());
    if (four_bit[0] != 0x89 || four_bit[1] != 0x27)
        return 2;

    std::array<uint8_t, 4> two_bit{{0x00, 0x40, 0x80, 0xc0}};
    baseband_quantize::quantize2(two_bit.data(), two_bit.size());
    if (two_bit[0] != 0x1b)
        return 3;

    std::array<uint8_t, 128> scalar_eight{};
    std::array<uint8_t, 128> dispatched_eight{};
    for (std::size_t i = 0; i < scalar_eight.size(); ++i)
    {
        scalar_eight[i] = static_cast<uint8_t>(i * 29U);
        dispatched_eight[i] = scalar_eight[i];
    }
    baseband_quantize::quantize8_scalar(
        scalar_eight.data(), scalar_eight.size());
    baseband_quantize::quantize8(
        dispatched_eight.data(), dispatched_eight.size());
    if (scalar_eight != dispatched_eight)
        return 4;

    using namespace baseband_quantize;
    if (!check_packing("4-bit dispatch", quantize4_scalar, quantize4) ||
        !check_packing("2-bit dispatch", quantize2_scalar, quantize2))
        return 5;
#if (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__x86_64__) || defined(__i386__))
    if (__builtin_cpu_supports("avx2") &&
        (!check_packing("4-bit AVX2", quantize4_scalar, quantize4_avx2) ||
         !check_packing("2-bit AVX2", quantize2_scalar, quantize2_avx2)))
        return 6;
    if (__builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
        (!check_packing("4-bit AVX512", quantize4_scalar, quantize4_avx512) ||
         !check_packing("2-bit AVX512", quantize2_scalar, quantize2_avx512)))
        return 7;
#endif

    return 0;
}
