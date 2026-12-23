// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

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
    float h = max(max(textures[slot].Load(int3(p, 0)).r,
                      textures[slot].Load(int3(q, 0)).r),
                  max(textures[slot].Load(int3(p.x, q.y, 0)).r,
                      textures[slot].Load(int3(q.x, p.y, 0)).r));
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
    float spread = min(0.016f, slope * 0.45f);
    float end = min(reach, (field.baseY + field.range - groundY) / max(slope - spread, 1e-5f));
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
            if (top < groundY + (slope - spread) * t + bias - 0.05f)
                continue;
        }
        [loop]
        for (int i = first; i < last; ++i)
        {
            t = TerrainRayDistance(i, invCount, start, stride, extra);
            float2 sampleUv = uv + dir * t;
            if (any(sampleUv < 0.0f) || any(sampleUv > 1.0f))
                return visibility;
            float h = textures[NonUniformResourceIndex(slot)]
                .SampleLevel(samplers[2], sampleUv, 0).r;
            float y = field.baseY + h * field.range;
            float clearance = groundY + slope * t + bias - y;
            float width = max(0.05f, spread * t);
            float lit = smoothstep(-width, width, clearance);
            [branch] if (proxy > 0.f && proxy < 1.f && lit < 1.f)
            {
                // Crossfade visibility rather than changing the height
                // of a cliff as the camera travels through the last split.
                float bed = textures[NonUniformResourceIndex(bedSlot)].SampleLevel(samplers[2], sampleUv, 0).r;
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
