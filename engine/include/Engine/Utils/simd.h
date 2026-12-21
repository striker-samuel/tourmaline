// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>
#include <vector>

namespace tour::simd {

// A lane represents one independent record. Keep the final partial packet
// outside the vector loop so neither callback requires padding.
template <size_t Width, class Packet, class Tail>
inline void ForEachBlock(size_t count, Packet packet, Tail tail) {
    static_assert(Width > 0);
    const size_t end = count - count % Width;
    for (size_t i = 0; i < end; i += Width)
        packet(i);
    for (size_t i = end; i < count; ++i)
        tail(i);
}

template <class T> struct Components3 {
    T x, y, z;
};
using Columns3 = Components3<std::span<const float>>;

// Width in 32-bit lanes. Selected once, including OS register-state support.
[[nodiscard]] unsigned NativeWidth() noexcept;

// Dispatch once, then specialize the entire loop. The packet callback gets
// a compile-time lane count and an offset. This selects the block shape.
// Keep native instructions in the independently compiled backends.
template <class Packet, class Tail>
inline void ForEachNativeBlock(size_t count, Packet packet, Tail tail) {
    const auto run = [&](auto width) {
        ForEachBlock<decltype(width)::value>(
            count, [&](size_t i) { packet(width, i); }, [&](size_t i) { tail(i); });
    };
    switch (NativeWidth()) {
    case 16: return run(std::integral_constant<size_t, 16>{});
    case 8: return run(std::integral_constant<size_t, 8>{});
    case 4: return run(std::integral_constant<size_t, 4>{});
    default: return run(std::integral_constant<size_t, 1>{});
    }
}

// Return ascending indices whose flags contain every requested bit.
// The input must be independent of the output vector.
void SelectIndices(std::span<const uint32_t> flags, uint32_t required, std::vector<uint32_t>& out);

// One result per object, from six equal-length contiguous columns. Output
// must be disjoint from the inputs. Mismatched sizes fail before any write.
[[nodiscard]] bool Dot3(Columns3 a, Columns3 b, std::span<float> out) noexcept;

} // namespace tour::simd
