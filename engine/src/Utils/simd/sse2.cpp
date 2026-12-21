// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "kernels.h"

#ifdef TOUR_SIMD_X64
#include <immintrin.h>

namespace tour::simd::detail {
namespace {
struct Sse2 {
    static constexpr unsigned Width = 4;
    static __m128i Broadcast(uint32_t value) { return _mm_set1_epi32(static_cast<int>(value)); }
    static unsigned Contains(const uint32_t* p, __m128i bits) {
        const auto v = _mm_loadu_si128(reinterpret_cast<const __m128i*>(p));
        const auto pass = _mm_cmpeq_epi32(_mm_and_si128(v, bits), bits);
        return static_cast<unsigned>(_mm_movemask_ps(_mm_castsi128_ps(pass)));
    }
    static unsigned Write(uint32_t* dst, uint32_t i, unsigned mask) {
        unsigned n = 0;
        while (mask) {
            dst[n++] = i + std::countr_zero(mask);
            mask &= mask - 1;
        }
        return n;
    }
    static __m128 Load(const float* p) { return _mm_loadu_ps(p); }
    static __m128 Add(__m128 a, __m128 b) { return _mm_add_ps(a, b); }
    static __m128 Mul(__m128 a, __m128 b) { return _mm_mul_ps(a, b); }
    static void Store(float* p, __m128 v) { _mm_storeu_ps(p, v); }
};
} // namespace

extern constinit const Kernels sse2 = MakeKernels<Sse2>();
} // namespace tour::simd::detail
#endif
