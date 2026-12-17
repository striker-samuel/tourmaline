// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace tour {

// For parallel sunlight the shadow ceiling at (x,z) is independent of
// receiver altitude. March it once per world cell, then compare fog samples
// against it. Snapping the footprint keeps the samples stable as the eye moves.
inline constexpr uint32_t TerrainFogSize = 512;

struct TerrainFogPush {
    uint32_t heightSlot = UINT32_MAX;
    uint32_t samplerIndex = 0;
    uint32_t steps = 0;
    float invWorldSize = 0;
    float originX = 0, originZ = 0;
    float startX = 0, startZ = 0;
    float cellSize = 0, pitch = 0;
    float dirX = 0, dirZ = 0;
    float risePerMetre = 0;
    float reach = 0;
};
static_assert(sizeof(TerrainFogPush) == 56 && offsetof(TerrainFogPush, cellSize) == 32);

inline TerrainFogPush MakeTerrainFogPush(uint32_t slot,
                                         uint32_t sampler,
                                         int steps,
                                         float originX,
                                         float originZ,
                                         float worldSize,
                                         float heightRange,
                                         uint32_t atlasRes,
                                         float eyeX,
                                         float eyeZ,
                                         float distance,
                                         float sunX,
                                         float sunY,
                                         float sunZ) {
    TerrainFogPush p{};
    const float horizontal = std::hypot(sunX, sunZ);
    if (slot == UINT32_MAX || steps <= 0 || !atlasRes || !(worldSize > 0) || !(heightRange > 0) ||
        !(sunY > 0) || !(horizontal > 1e-4f) || !(distance > 0))
        return p;
    p.samplerIndex = sampler;
    p.steps = static_cast<uint32_t>(std::clamp(steps, 4, 32));
    p.invWorldSize = 1.0f / worldSize;
    p.originX = originX;
    p.originZ = originZ;
    p.pitch = worldSize / atlasRes;
    p.cellSize = std::max(p.pitch, distance / (TerrainFogSize / 2 - 2));
    const auto start = [&](float eye, float origin) {
        return origin + (std::floor((eye - origin) / p.cellSize) - TerrainFogSize / 2) * p.cellSize;
    };
    p.startX = start(eyeX, originX);
    p.startZ = start(eyeZ, originZ);
    p.dirX = sunX / horizontal;
    p.dirZ = sunZ / horizontal;
    p.risePerMetre = sunY / (horizontal * heightRange);
    p.reach = std::min(4096.0f, 1.0f / p.risePerMetre);
    if (p.reach > p.pitch && eyeX + distance >= originX && eyeZ + distance >= originZ &&
        eyeX - distance <= originX + worldSize && eyeZ - distance <= originZ + worldSize)
        p.heightSlot = slot;
    return p;
}

} // namespace tour
