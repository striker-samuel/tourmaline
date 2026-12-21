// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "kernels.h"

#include <limits>
#include <stdexcept>
#if defined(TOUR_SIMD_X64) && defined(_MSC_VER)
#include <intrin.h>
#endif

namespace tour::simd {
namespace detail {
namespace {

struct Scalar {
    static constexpr unsigned Width = 1;
    static uint32_t Broadcast(uint32_t value) { return value; }
    static unsigned Contains(const uint32_t* p, uint32_t bits) { return (*p & bits) == bits; }
    static unsigned Write(uint32_t* dst, uint32_t i, unsigned) {
        *dst = i;
        return 1;
    }
    static float Load(const float* p) { return *p; }
    static float Add(float a, float b) { return a + b; }
    static float Mul(float a, float b) { return a * b; }
    static void Store(float* p, float v) { *p = v; }
};

constexpr Kernels scalar = MakeKernels<Scalar>();

#ifdef TOUR_SIMD_X64
unsigned DetectWidth() noexcept {
#if defined(_MSC_VER)
    int regs[4]{};
    __cpuid(regs, 0);
    if (regs[0] < 7)
        return 4;
    __cpuidex(regs, 1, 0);
    // FMA, POPCNT, OSXSAVE, AVX, then OS support for XMM and YMM state.
    constexpr unsigned base = (1u << 12) | (1u << 23) | (1u << 27) | (1u << 28);
    if ((regs[2] & base) != base)
        return 4;
    const auto state = _xgetbv(0);
    if ((state & 0x6) != 0x6)
        return 4;
    __cpuidex(regs, 7, 0);
    // /arch:AVX2 also allows the compiler to use BMI1 and BMI2.
    constexpr unsigned avx2 = (1u << 3) | (1u << 5) | (1u << 8);
    if ((regs[1] & avx2) != avx2)
        return 4;
    // /arch:AVX512 enables F, DQ, CD, BW and VL. Require opmask and ZMM state.
    constexpr unsigned avx512 = (1u << 16) | (1u << 17) | (1u << 28) | (1u << 30) | (1u << 31);
    return (state & 0xe6) == 0xe6 && (regs[1] & avx512) == avx512 ? 16 : 8;
#else
    // GCC and Clang include the OS extended-state check.
    if (!__builtin_cpu_supports("avx2") || !__builtin_cpu_supports("popcnt"))
        return 4;
    return __builtin_cpu_supports("avx512f") ? 16 : 8;
#endif
}
#endif

} // namespace

#ifdef TOUR_SIMD_X64
extern const Kernels sse2, avx2, avx512;
#endif

const Kernels& Choose(unsigned maxWidth) noexcept {
#ifdef TOUR_SIMD_X64
    static const unsigned width = DetectWidth();
    if (width >= 16 && maxWidth >= 16)
        return avx512;
    if (width >= 8 && maxWidth >= 8)
        return avx2;
    if (maxWidth >= 4)
        return sse2;
#else
    (void)maxWidth;
#endif
    return scalar;
}

static const Kernels& Native() noexcept {
    static const auto& kernels = Choose(16);
    return kernels;
}
} // namespace detail

unsigned NativeWidth() noexcept {
    return detail::Native().width;
}

void SelectIndices(std::span<const uint32_t> flags, uint32_t required, std::vector<uint32_t>& out) {
    if (flags.size() > std::numeric_limits<uint32_t>::max())
        throw std::length_error("SIMD indices exceed uint32_t");
    out.resize(flags.size());
    out.resize(detail::Native().select(flags, required, out.data()));
}

bool Dot3(Columns3 a, Columns3 b, std::span<float> out) noexcept {
    const size_t n = out.size();
    if (a.x.size() != n || a.y.size() != n || a.z.size() != n ||
        b.x.size() != n || b.y.size() != n || b.z.size() != n)
        return false;
    detail::Native().dot(a, b, out.data());
    return true;
}
} // namespace tour::simd
