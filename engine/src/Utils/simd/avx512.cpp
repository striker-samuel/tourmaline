// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "kernels.h"

#ifdef TOUR_SIMD_X64
#include <immintrin.h>

namespace tour::simd::detail {
namespace {
struct Avx512 {
    static constexpr unsigned Width = 16;
    static __m512i Broadcast(uint32_t value) { return _mm512_set1_epi32(static_cast<int>(value)); }
    static unsigned Contains(const uint32_t* p, __m512i bits) {
        const auto v = _mm512_loadu_si512(p);
        return _mm512_cmpeq_epi32_mask(_mm512_and_si512(v, bits), bits);
    }
    static unsigned Write(uint32_t* dst, uint32_t i, unsigned mask) {
        const auto offsets = _mm512_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7,
                                              8, 9, 10, 11, 12, 13, 14, 15);
        _mm512_mask_compressstoreu_epi32(dst, static_cast<__mmask16>(mask),
                                         _mm512_add_epi32(Broadcast(i), offsets));
        return std::popcount(mask);
    }
    static __m512 Load(const float* p) { return _mm512_loadu_ps(p); }
    static __m512 Add(__m512 a, __m512 b) { return _mm512_add_ps(a, b); }
    static __m512 Mul(__m512 a, __m512 b) { return _mm512_mul_ps(a, b); }
    static void Store(float* p, __m512 v) { _mm512_storeu_ps(p, v); }
};
} // namespace

extern constinit const Kernels avx512 = MakeKernels<Avx512>();
} // namespace tour::simd::detail
#endif
