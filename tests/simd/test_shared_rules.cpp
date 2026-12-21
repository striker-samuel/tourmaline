// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "../../engine/shaders/gpu_rules.hlsli"

#include <cstdlib>
#include <initializer_list>

void CheckSharedRules() {
    using namespace tour::gpu;
    for (uint32_t g : {0u, 1u, 2u, UINT32_MAX})
        for (uint32_t a : {0u, 1u, 2u})
            for (uint32_t expected : {0u, 1u, UINT32_MAX}) {
                const bool live = g > 0 && a == 1;
                if (LiveIdentity(g, a) != live || MatchIdentity(g, a, expected) != (live && expected == g))
                    std::abort();
            }
    for (uint32_t flags = 0; flags < 16; ++flags)
        for (uint32_t b : {0u, 1u, 3u, 4u, UINT32_MAX}) {
            const bool present = flags & 1;
            const uint32_t indices = flags & 2;
            const uint32_t id = flags & 4 ? 1u : UINT32_MAX;
            const uint32_t generation = flags & 8;
            const uint32_t meshlet = (flags & 3) == 3 && b < 4 ? b : UINT32_MAX;
            const uint32_t indexed = flags == 15 && b < 4 ? b : UINT32_MAX;
            if (MeshletBin(present, indices, b, 4) != meshlet ||
                IndexedBin(present, indices, id, generation, b, 4) != indexed)
                std::abort();
        }
    // A wide-integer oracle detects wraparound in the 32-bit device code.
    const auto sizes = {0u, 1u, 3u, 4u, 31u, UINT32_MAX - 1u, UINT32_MAX};
    for (auto size : sizes)
        for (auto first : sizes)
            for (auto capacity : sizes) {
                const bool fits = uint64_t(first) + capacity <= size;
                if (ContainsRange(size, first, capacity) != fits)
                    std::abort();
                for (auto base : sizes)
                    for (auto rank : sizes)
                        for (auto ceiling : {4u, UINT32_MAX}) {
                            const uint64_t local = uint64_t(base) + rank;
                            const uint64_t pos = first + local;
                            const uint32_t expected = fits && local < capacity && pos < ceiling
                                ? static_cast<uint32_t>(pos) : UINT32_MAX;
                            if (CommandSlot(size, ceiling, first, capacity, base, rank) != expected)
                                std::abort();
                        }
            }
}
