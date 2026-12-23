// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Core/double_float.h>
#include <glm/glm.hpp>

#include <array>
#include <cstddef>
#include <cstdint>

namespace tour::gpu_scene {

// gpu_scene_blend_order.cs.hlsl. One row per compatible transparent source.
// Multi-LOD meshes have a narrow per-flight override at geometry.w.
struct BlendSource {
    glm::vec4 sphere; // world-oriented offset from the split instance translation
    DoubleFloat3 center;
    glm::uvec4 geometry, identity;
};
struct BlendLodOverride {
    glm::vec4 sphere;
    glm::uvec4 geometry;
};
struct BlendOrderPush {
    uint64_t sources, lods, inputKeys, outputKeys, ranks, hist, commands, work;
    uint32_t count, shift, phase, pad;
    DoubleFloat3 eye;
    std::array<glm::vec4, 6> planes;
};
static_assert(sizeof(BlendSource) == 80 && offsetof(BlendSource, geometry) == 48 &&
              sizeof(BlendLodOverride) == 32);
static_assert(sizeof(BlendOrderPush) == 208 && offsetof(BlendOrderPush, count) == 64 &&
              offsetof(BlendOrderPush, planes) == 112);

// Two key/index arrays, one local rank per key, 16 histogram counts per
// block. Align every address so both vector and scalar BDA loads are valid.
struct BlendOrderLayout {
    uint32_t blocks;
    size_t keysB, ranks, histogram, bytes;
};
[[nodiscard]] constexpr BlendOrderLayout BlendScratch(uint32_t count) noexcept {
    const uint32_t blocks = (count + 255u) / 256u;
    const size_t padded = size_t(blocks) * 256u;
    return {blocks, padded * 8, padded * 16, padded * 20, padded * 20 + size_t(blocks) * 64};
}
} // namespace tour::gpu_scene
