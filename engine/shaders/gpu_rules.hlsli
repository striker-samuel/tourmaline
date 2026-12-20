// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Pure predicates shared by HLSL and native C++ tests. Keep all intermediate
// arithmetic unsigned, including the case where a range ends at UINT32_MAX.
#ifdef __cplusplus
#include <cstdint>
namespace tour {
#endif
namespace gpu {
#ifdef __cplusplus
using uint = std::uint32_t;
#endif

inline bool ContainsRange(uint size, uint first, uint count) {
    return first <= size && count <= size - first;
}

inline bool LiveIdentity(uint generation, uint alive) {
    return generation != 0u && alive == 1u;
}

inline bool MatchIdentity(uint generation, uint alive, uint expected) {
    return LiveIdentity(generation, alive) && generation == expected;
}

inline uint MeshletBin(bool present, uint indexCount, uint bin, uint bins) {
    return present && indexCount != 0u && bin < bins ? bin : 0xffffffffu;
}

inline uint IndexedBin(bool hasGeometry, uint indexCount, uint slot, uint generation,
                       uint bin, uint bins) {
    return MeshletBin(hasGeometry && slot != 0xffffffffu && generation != 0u,
                      indexCount, bin, bins);
}

// Validate the entire physical bin and its block-local rank before adding.
// A valid slot can never be the sentinel because slots are zero-based.
inline uint CommandSlot(uint allocation, uint ceiling, uint first, uint capacity,
                        uint base, uint rank) {
    if (!ContainsRange(allocation, first, capacity) || base >= capacity || rank >= capacity - base)
        return 0xffffffffu;
    const uint slot = first + base + rank;
    return slot < ceiling ? slot : 0xffffffffu;
}

} // namespace gpu
#ifdef __cplusplus
} // namespace tour
#endif
