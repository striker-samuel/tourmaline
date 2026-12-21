// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "kernels.h"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>

namespace {
using namespace tour::simd;

void Check(bool ok) {
    if (!ok) {
        std::fputs("SIMD contract failure\n", stderr);
        std::abort();
    }
}

template <size_t Width>
void CheckTraversal() {
    for (size_t n = 0; n <= 3 * Width + 1; ++n) {
        size_t next = 0;
        ForEachBlock<Width>(
            n,
            [&](size_t i) {
                Check(i == next && n - i >= Width);
                next += Width;
            },
            [&](size_t i) {
                Check(i == next && n - i < Width);
                ++next;
            });
        Check(next == n);
    }
}

void CheckMasks(const detail::Kernels& ops) {
    std::array<uint32_t, 17> flags{};
    std::array<uint32_t, 18> actual{};
    for (unsigned mask = 0; mask < 65536; ++mask) {
        for (unsigned i = 0; i < 16; ++i)
            flags[1 + i] = mask & (1u << i) ? 0x80000007u : 5u;
        actual.front() = actual.back() = UINT32_MAX;
        const size_t count = ops.select({flags.data() + 1, 16}, 0x80000005u, actual.data() + 1);
        Check(actual.front() == UINT32_MAX && actual.back() == UINT32_MAX);
        size_t j = 0;
        for (unsigned i = 0; i < 16; ++i)
            if (mask & (1u << i))
                Check(actual[1 + j++] == i);
        Check(j == count);
    }
}

void CheckTails(const detail::Kernels& ops) {
    std::array<uint32_t, 70> flags{};
    std::array<float, 70> x{}, y{}, z{}, actual{};
    for (unsigned i = 0; i < flags.size(); ++i) {
        flags[i] = i * 0x9e3779b9u;
        x[i] = static_cast<float>(i) - 25.0f;
        y[i] = static_cast<float>(i % 5) * 0.25f;
        z[i] = static_cast<float>(i % 7) - 3.0f;
    }
    for (unsigned n = 0; n <= 67; ++n) {
        const std::span<const uint32_t> input(flags.data() + 1, n);
        for (uint32_t required : {0u, 1u, 0x80000005u, 0xffffffffu}) {
            std::vector<uint32_t> expected;
            for (unsigned i = 0; i < n; ++i)
                if ((input[i] & required) == required)
                    expected.push_back(i);
            std::vector<uint32_t> result(n + 2, UINT32_MAX);
            const size_t count = ops.select(input, required, result.data() + 1);
            Check(count == expected.size());
            Check(result.front() == UINT32_MAX && result.back() == UINT32_MAX);
            Check(std::equal(expected.begin(), expected.end(), result.begin() + 1));
            SelectIndices(input, required, result);
            Check(expected == result);
        }
        const Columns3 a{{x.data() + 1, n}, {y.data() + 1, n}, {z.data() + 1, n}};
        const Columns3 b{a.y, a.z, a.x};
        actual.fill(-999.0f);
        ops.dot(a, b, actual.data() + 1);
        for (unsigned i = 1; i <= n; ++i)
            Check(actual[i] == x[i] * y[i] + y[i] * z[i] + z[i] * x[i]);
        Check(actual.front() == -999.0f && actual[n + 1] == -999.0f);
        Check(Dot3(a, b, {actual.data() + 1, n}));
        Check(!Dot3(a, b, {actual.data(), n + 1}) && actual.front() == -999.0f);
    }
}
} // namespace

void CheckShaderMasks();
void CheckSharedRules();
void CheckAlgorithms();
void CheckAlgorithmProfile();

int main() {
    CheckShaderMasks();
    CheckSharedRules();
    CheckAlgorithms();
    CheckAlgorithmProfile();
    size_t cursor = 0;
    tour::simd::ForEachNativeBlock(
        45,
        [&](auto width, size_t i) {
            constexpr size_t lanes = decltype(width)::value;
            Check(lanes == tour::simd::NativeWidth() && i == cursor);
            cursor += lanes;
        },
        [&](size_t i) { Check(i == cursor++); });
    Check(cursor == 45);
    CheckTraversal<1>();
    CheckTraversal<3>();
    CheckTraversal<4>();
    CheckTraversal<8>();
    CheckTraversal<16>();
    CheckTraversal<32>();
    CheckTraversal<64>();
    CheckTraversal<128>();
    for (unsigned width : {1u, 4u, 8u, 16u}) {
        const auto& ops = tour::simd::detail::Choose(width);
        Check(ops.width == std::min(width, tour::simd::NativeWidth()));
        if (ops.width != width)
            continue;
        CheckMasks(ops);
        CheckTails(ops);
        std::printf("Passed %u lane(s)\n", width);
    }
    std::printf("Selected %u lanes\n", tour::simd::NativeWidth());
}
