// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#ifdef __cplusplus
#include <glm/common.hpp>
namespace tour::terrain_lod {
using glm::smoothstep;
#endif

// Screen-space receivers only. The lit ground retains the full material.
// The 112 m track window extends to nearly 160 m at its corners.
inline float TerrainOverviewWeight(float distanceToEye, float height, float waterLevel,
                                   float snowLine, float rain)
{
    float weight = smoothstep(160.f, 240.f, distanceToEye);
    weight *= smoothstep(35.f, 65.f, height - waterLevel);
    // AlpineWeight starts 590 m below the snow line. Allow another 110 m
    // for the four bands of grain that perturb the material elevation.
    if (snowLine > 0.f)
        weight *= smoothstep(700.f, 800.f, snowLine - height);
    return weight * (1.f - smoothstep(0.f, .05f, rain));
}

inline float TerrainRiverWeight(float clearance)
{
    return smoothstep(27.f, 45.f, clearance);
}

#ifdef __cplusplus
} // namespace tour::terrain_lod
#endif
