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
    return snowLine > 0.f ? smoothstep(snowLine - 590.f, snowLine + 45.f, elevation) : 0.f;
}

// Only authored canopy solids use this joint tag. Zero alpha by itself
// is legal on a cutout. The negative U range stores X minus 16 metres.
inline bool CrownSnowSolid(float alpha, float u)
{
    return alpha == 0.f && u < -8.f && u > -24.f;
}

// A separate tag distinguishes ground attachments from the needle beds.
// Their red and green bytes are a local pivot in [-4, 4] metres.
inline bool CrownLitter(float blue, float alpha)
{
    return blue * 255.f > 28.5f && blue * 255.f < 29.5f &&
           alpha * 255.f > 127.5f && alpha * 255.f < 128.5f;
}

// Sheltered pockets fill first. A whole pocket shares a pivot and a
// retention value so its triangles stay closed as the snow melts.
inline float CrownSnowLoad(float alpine, float retention)
{
    // Even exposed forks hold a compact core once the ground cover
    // passes 60 percent. Smaller pockets clear sooner on the way down.
    float start = .025f + .30f * (1.f - retention);
    return smoothstep(start, start + .55f, alpine);
}

// Spherical lighting normals alone would give an entire tree a white cap.
// Blend in smaller ledges from the leaf atlas and its open-sky fraction.
// All weights are normalized. Bark uses the resolved surface slope alone.
inline float CrownSnowCover(float alpine, float up, float spray, float tips, float exposure)
{
    float ledge = up + (.49f - .66f * up) * spray - .28f * (1.f - exposure);
    return smoothstep(.22f, .76f, ledge) * alpine * (.26f + .58f * exposure)
         * (1.f - .78f * (1.f - tips) * spray);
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
    // Wind packs snow onto steep ledges. Keep near-vertical rock bare
    // and retain a narrower band of powder on exposed summit faces.
    return AlpineWeight(snowLine, elevation)
         * smoothstep(.15f - .04f * retention, .54f - .14f * retention, up);
}

#ifdef __cplusplus
} // namespace tour::snow
#else
static const float3 TerrainPowder = float3(0.76f, 0.83f, 0.94f);

// Reduce support for snow on wind-scoured faces.
// The caller supplies the same filtered world-space strata used for the
// rock normal. A broad ledge or a pocket between ribs retains its powder.
float AlpineRibScour(float snowLine, float elevation, float up, float shelf, float strata)
{
    float high = smoothstep(snowLine + 900.f, snowLine + 1560.f, elevation);
    float face = smoothstep(.25f, .48f, up) * (1.f - smoothstep(.62f, .765f, up));
    float ledge = smoothstep(.01f, .05f, shelf);
    float rib = smoothstep(.04f, .18f, abs(strata));
    return .61f * high * face * (1.f - ledge) * rib;
}

// Thin crests transmit a little of the incident beam at grazing angles.
// Keep the material response identical across the heightfield and the
// attached drifts. Callers supply the shadowed beam and local sky.
float PowderWrap(float3 n, float3 bed, float3 light)
{
    float cosine = lerp(dot(n, light), dot(bed, light), .55f);
    return max(0.f, cosine + .42f) / (1.42f * 1.42f);
}

void PowderScatter(float3 beam, float3 light, float3 view, float3 bed, float wrap,
                   float weight, inout float3 direct, inout float3 sky)
{
    float back = saturate(dot(-view, light));
    back *= back;
    float3 tint = float3(.61f, .84f, 1.f);
    float grazing = 1.f - saturate(dot(view, bed));
    float rim = back * back * grazing * grazing;
    float3 transmitted = beam * wrap * tint * (1.f + .74f * back * back + 2.6f * rim);
    direct = lerp(direct, transmitted, .57f * weight);
    sky *= lerp(1.f, tint, .32f * weight);
}
#endif
