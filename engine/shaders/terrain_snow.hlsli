// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#ifdef __cplusplus
#include <glm/common.hpp>
namespace tour::snow {
using glm::smoothstep;
#endif

// The ecotope carries the broad altitude band. Terrain and contact
// simulation also reject faces too steep to hold snow.
inline float AlpineWeight(float snowLine, float elevation)
{
    return snowLine > 0.f ? smoothstep(snowLine - 420.f, snowLine + 120.f, elevation) : 0.f;
}

// Sheltered slopes retain more powder than the exposed summit.
inline float PowderRetention(float snowLine, float elevation)
{
    return 1.f - smoothstep(snowLine + 1550.f, snowLine + 2400.f, elevation);
}

// Full-cover loose depth in metres below the authored surface. Sheltered
// slopes collect more than the exposed peak. The signed track grid stores
// up to 127 cm of compression. Fractional snow cover is applied separately.
inline float PowderDepth(float snowLine, float elevation)
{
    return .98f + .29f * PowderRetention(snowLine, elevation);
}

inline float TerrainSnowCover(float snowLine, float elevation, float up)
{
    float retention = PowderRetention(snowLine, elevation);
    return AlpineWeight(snowLine, elevation)
         * smoothstep(.27f - .10f * retention, .72f - .23f * retention, up);
}

#ifdef __cplusplus
} // namespace tour::snow
#endif
