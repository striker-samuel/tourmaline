// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#ifdef __cplusplus
#include <algorithm>
#include <glm/vec4.hpp>
namespace tour::terrain_sun {
using float4 = glm::vec4;
using std::max;
using std::min;
#endif

// GatherRed orders the two rows wz and xy, left to right.
inline float SunBedBilinear(float4 h, float fx, float fy)
{
    float upper = h.w + fx * (h.z - h.w);
    float lower = h.x + fx * (h.y - h.x);
    return upper + fy * (lower - upper);
}

// Only track depths and rolling bumps are resolved at sub-texel distances.
// The longer heightfield ray already casts the ground shadow. In the local
// tangent frame the coarse bed therefore never occludes itself a second
// time. A raised lip can still shadow a depression at grazing incidence.
inline float SunDetailSlope(float sunSlope, float bedSlope)
{
    return max(0.f, sunSlope - bedSlope);
}

// Ray distance is horizontal, but penumbra is measured in elevation.
// d tan(angle) / d angle = 1 + slope^2. A constant vertical spread
// collapses on steep snow faces. Bound the cone above the horizon.
inline float SunSlopeSpread(float slope)
{
    return min(.016f * (1.f + slope * slope), slope * .45f);
}

// Resolve the local horizon over a fraction of a height texel along
// the sun ray. Limit the width to keep level ground lit at low sun.
inline float SunContactWidth(float pitch, float start, float slope)
{
    return max(.05f, min(pitch * .065f, start * .45f) * slope);
}

#ifdef __cplusplus
} // namespace tour::terrain_sun
#else

// Common world-space sun ray for terrain, water and lit particles. An
// airborne receiver uses its actual altitude rather than the bed height.
struct HeightfieldSunData
{
    uint shadowHeightSlot;
    uint occlusionSlot;
    int hfSteps;
    float invWorldSize;
    float baseY;
    float range;
    float invAtlasRes;
    float reach;
    float viewLimit;
};

// One R16 increment on a 5120 m bed is 7.8 cm. At grazing incidence
// the difference of two filtered heights can be smaller still. Evaluate
// both ends of a short ray at float precision. Centre the gather so the
// sampler cannot round a coordinate into the neighbouring cell.
float SunBedHeight01(uint slot, float2 uv, float invRes)
{
    float2 p = uv / invRes - .5f;
    float2 center = (floor(p) + 1.f) * invRes;
    float4 h = textures[NonUniformResourceIndex(slot)].GatherRed(samplers[2], center);
    float2 f = frac(p);
    return SunBedBilinear(h, f.x, f.y);
}

float SunBlockerHeight01(uint slot, float2 uv, float invRes, bool nearTap)
{
    // At longer distances the sun cone is wider than the filter error.
    // Keep hardware filtering there, including the independent 8-tap groups.
    [branch] if (nearTap)
        return SunBedHeight01(slot, uv, invRes);
    return textures[NonUniformResourceIndex(slot)].SampleLevel(samplers[2], uv, 0).r;
}

// Conservative upper bound over a segment, including the neighbours used
// by bilinear filtering. Select the smallest packed level for which the
// segment spans at most two cells on either axis. Offsets mirror
// OcclusionLevelX in terrain_occlusion.h (4096 source, levels 2..12).
float TerrainSegmentMax(HeightfieldSunData field, float2 a, float2 b)
{
    int2 lo = int2(floor(saturate(min(a, b)) * 4096.0f - 0.5f));
    int2 hi = int2(ceil(saturate(max(a, b)) * 4096.0f - 0.5f));
    lo = max(lo, 0);
    hi = min(hi, 4095);
    int2 extent = hi - lo;
    int level = max(2, 1 + firstbithigh(max(extent.x, extent.y)));
    // The packed row starts at x=0, 1024, 1536, ..., 2046. The
    // remaining space, including this level, is twice its width.
    int dim = int(4096u >> uint(level));
    int off = 2048 - 2 * dim;
    int2 p = (lo >> level) + int2(off, 0);
    int2 q = (hi >> level) + int2(off, 0);
    uint slot = NonUniformResourceIndex(field.occlusionSlot);
    // The chosen level spans at most two rows and two columns.
    // p + 1 is the exact centre of the gather footprint (power-of-two
    // atlas). The first row is wz, the second xy. Ignore neighbours
    // outside [p,q], including a possible adjacent packed level.
    float2 at = float2(p + 1) * float2(1.f / 2048.f, 1.f / 1024.f);
    float4 taps = textures[slot].GatherRed(samplers[2], at);
    float2 rows = q.x > p.x ? max(taps.wx, taps.zy) : taps.wx;
    float h = q.y > p.y ? max(rows.x, rows.y) : rows.x;
    return field.baseY + h * field.range;
}

float TerrainRayDistance(float i, float invCount, float start, float stride, float extra)
{
    float f = i * invCount;
    return start + stride * i + extra * f * f * f;
}

float TraceHeightfieldSun(HeightfieldSunData field, float2 uv, float groundY,
                               float3 toSun, float viewDepth,
                               uint bedSlot, float proxy)
{
    float reach = field.reach;
    float horizontal = length(toSun.xz);
    if (toSun.y <= 0.0f || horizontal < 1e-4f || field.hfSteps <= 0 ||
        any(uv < 0.0f) || any(uv > 1.0f))
        return 1.0f;

    float2 dir = toSun.xz * (field.invWorldSize / horizontal);
    float slope = toSun.y / horizontal;
    float pitch = field.invAtlasRes / field.invWorldSize;
    // A ridge can start in the receiver's own bilinear cell. Sample
    // within that cell before opening the stride out towards the horizon.
    float start = max(.5f, pitch * lerp(.25f, .75f, smoothstep(80.f, 450.f, viewDepth)));
    float bias = max(.06f, start * .035f);
    float spread = SunSlopeSpread(slope);
    float contact = SunContactWidth(pitch, start, slope);
    // Include both widths in the upper bound, even at the highest peak.
    float end = min(reach, (field.baseY + field.range - groundY + contact) / max(slope - spread, 1e-5f));
    if (end <= start)
        return 1.0f;
    int count = clamp(field.hfSteps, 4, 64);
    float invCount = rcp(float(count));
    float stride = min(.55f * pitch, (end - start) * invCount);
    float extra = end - start - stride * count;
    // Inside the directional cascades the static silhouettes already
    // have real caster geometry. Keep the terrain ray at every distance.
    // The raised pyramid is conservative for either choice of taps.
    uint slot = proxy <= 0.f ? bedSlot : field.shadowHeightSlot;
    float visibility = 1.0f;
    [loop]
    for (int first = 0; first < count; first += 8)
    {
        int last = min(first + 8, count);
        float t = TerrainRayDistance(first, invCount, start, stride, extra);
        float2 a = uv + dir * t;
        if (any(a < 0.0f) || any(a > 1.0f))
            break;
        // A cell maximum may reject an entire interval. It never proves
        // a hit: an adjacent peak can be tens of metres off the sun ray.
        if (field.occlusionSlot != 0xFFFFFFFFu)
        {
            float farT = TerrainRayDistance(last - 1, invCount, start, stride, extra);
            float top = TerrainSegmentMax(field, a, uv + dir * farT);
            if (top < groundY + slope * t + bias - max(contact, spread * t))
                continue;
        }
#ifdef TERRAIN_BATCH_SUN
        // Full groups with a single height field have independent taps.
        // Distance only increases, so a ray that leaves the atlas cannot
        // re-enter. Out-of-bounds lanes contribute the identity for min.
        // Reduce their visibility together, keeping the scalar path for
        // a partial group and the blend between the two height fields.
        [branch] if (last == first + 8 && (proxy <= 0.f || proxy >= 1.f))
        {
            [unroll]
            for (int j = 0; j < 8; ++j)
            {
                float tap = TerrainRayDistance(first + j, invCount, start, stride, extra);
                float2 at = uv + dir * tap;
                float height = SunBlockerHeight01(slot, at, field.invAtlasRes, first == 0 && j < 3);
                float delta = groundY + slope * tap + bias - (field.baseY + height * field.range);
                float radius = max(contact, spread * tap);
                float light = smoothstep(-radius, radius, delta);
                light = lerp(light, 1.0f, smoothstep(0.84f * reach, reach, tap));
                visibility = min(visibility, all(saturate(at) == at) ? light : 1.f);
            }
            if (visibility <= 0.f)
                return 0.f;
            continue;
        }
#endif
        [loop]
        for (int i = first; i < last; ++i)
        {
            t = TerrainRayDistance(i, invCount, start, stride, extra);
            float2 sampleUv = uv + dir * t;
            if (any(sampleUv < 0.0f) || any(sampleUv > 1.0f))
                return visibility;
            float h = SunBlockerHeight01(slot, sampleUv, field.invAtlasRes, i < 3);
            float y = field.baseY + h * field.range;
            float clearance = groundY + slope * t + bias - y;
            float width = max(contact, spread * t);
            float lit = smoothstep(-width, width, clearance);
            [branch] if (proxy > 0.f && proxy < 1.f && lit < 1.f)
            {
                // Crossfade visibility rather than changing the height
                // of a cliff as the camera travels through the last split.
                float bed = SunBlockerHeight01(bedSlot, sampleUv, field.invAtlasRes, i < 3);
                float above = groundY + slope*t + bias - (field.baseY + bed*field.range);
                lit = lerp(smoothstep(-width, width, above), lit, proxy);
            }
            lit = lerp(lit, 1.0f, smoothstep(0.84f * reach, reach, t));
            visibility = min(visibility, lit);
            if (visibility <= 0.0f)
                return 0.0f;
        }
    }
    return visibility;
}

// Camera range and ray length are independent. Fade the receiver over
// the last 15% of its range, then skip the entire march.
float HeightfieldSunVisibility(HeightfieldSunData field, float2 uv, float groundY,
                               float3 toSun, float viewDepth,
                               uint bedSlot = 0xffffffffu, float proxy = 1.f)
{
    if (field.viewLimit > 0.f && viewDepth >= field.viewLimit)
        return 1.f;
    float visibility = TraceHeightfieldSun(field, uv, groundY, toSun, viewDepth, bedSlot, proxy);
    if (field.viewLimit <= 0.f)
        return visibility;
    return lerp(visibility, 1.f, smoothstep(.85f * field.viewLimit, field.viewLimit, viewDepth));
}
#endif
