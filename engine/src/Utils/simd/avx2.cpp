// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "kernels.h"

#ifdef TOUR_SIMD_X64
#include <array>
#include <immintrin.h>

namespace tour::simd::detail {
namespace {
struct Avx2 {
    static constexpr unsigned Width = 8;
    static __m256i Broadcast(uint32_t value) { return _mm256_set1_epi32(static_cast<int>(value)); }
    static unsigned Contains(const uint32_t* p, __m256i bits) {
        const auto v = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(p));
        const auto pass = _mm256_cmpeq_epi32(_mm256_and_si256(v, bits), bits);
        return static_cast<unsigned>(_mm256_movemask_ps(_mm256_castsi256_ps(pass)));
    }
    static unsigned Write(uint32_t* dst, uint32_t i, unsigned mask) {
        // A full packet always has eight writable positions because written <= i.
        // Unused entries are overwritten by the next packet or removed on resize.
        static constexpr auto order = [] {
            std::array<std::array<int, 8>, 256> table{};
            for (unsigned m = 1; m < table.size(); ++m) {
                unsigned n = 0;
                for (unsigned lane = 0; lane < 8; ++lane)
                    if (m & (1u << lane))
                        table[m][n++] = static_cast<int>(lane);
            }
            return table;
        }();
        const auto offsets = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(order[mask].data()));
        _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst), _mm256_add_epi32(Broadcast(i), offsets));
        return std::popcount(mask);
    }
    static __m256 Load(const float* p) { return _mm256_loadu_ps(p); }
    static __m256 Add(__m256 a, __m256 b) { return _mm256_add_ps(a, b); }
    static __m256 Mul(__m256 a, __m256 b) { return _mm256_mul_ps(a, b); }
    static void Store(float* p, __m256 v) { _mm256_storeu_ps(p, v); }
};
} // namespace

extern constinit const Kernels avx2 = MakeKernels<Avx2>();
} // namespace tour::simd::detail
#endif
