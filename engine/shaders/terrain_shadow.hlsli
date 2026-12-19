// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Terrain push and bindless declarations must precede this include.
// The R16 ground is the common receiver across all geometry LODs. A pak
// with raised static geometry supplies a separate R16 caster surface.
// Terrain and its water surface share the sunlight visibility rules.
float TerrainSunVisibility(float3 P, float3 N, float3 L, float2 pixel)
{
    if (pcT.hfShadow < 1 || pcT.numCascades == 0)
        return 1.0f;
    Light light = pcT.bLights.Get().lights[0];
    if (light.shadow_map_index < 0)
        return 1.0f;
    if (pcT.frameUniforms.Get().evsmMode != 0u)
        return GetShadowFactorEvsmCascaded(0, P, N, -L, light.shadow_map_index,
            pcT.numCascades, pcT.frameUniforms.Get().view, pcT.cascadeBuffer,
            (uint)light.shadow_map_index, EVSM_EXPONENT, pixel);
    return GetShadowFactorCascaded(pcT.comparisonSamplerId, P, N, -L, light.shadow_map_index,
        pcT.numCascades, pcT.frameUniforms.Get().view, pcT.cascadeBuffer);
}

// Conservative upper bound over a segment, including the neighbours used
// by bilinear filtering. Select the smallest packed level for which the
// segment spans at most two cells on either axis. Offsets mirror
// OcclusionLevelX in terrain_occlusion.h (4096 source, levels 2..12).
float TerrainSegmentMax(float2 a, float2 b)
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
    uint slot = NonUniformResourceIndex(pcT.occlusionSlot);
    // The chosen level guarantees q-p is 0 or 1 along each axis.
    // Gather the 2x2 footprint once. Mask the unused row/column so a
    // neighbouring cell (possibly in another packed level) cannot affect it.
    float2 center = float2(p + 1) * float2(1.f / 2048.f, 1.f / 1024.f);
    float4 cells = textures[slot].GatherRed(samplers[2], center).wzxy;
    float2 rows = p.x == q.x ? cells.xz : max(cells.xz, cells.yw);
    float h = p.y == q.y ? rows.x : max(rows.x, rows.y);
    return pcT.baseY + h * pcT.range;
}

float TerrainRayDistance(float i, float invCount, float start, float stride, float extra)
{
    float f = i * invCount;
    return start + stride * i + extra * f * f * f;
}

float TerrainRaymarchShadow(float2 uv, float groundY, float3 toSun, float viewDepth)
{
    const float reach = 4096.0f;
    float horizontal = length(toSun.xz);
    if (toSun.y <= 0.0f || horizontal < 1e-4f || pcT.hfSteps <= 0 ||
        any(uv < 0.0f) || any(uv > 1.0f))
        return 1.0f;

    float2 dir = toSun.xz * (pcT.invWorldSize / horizontal);
    float slope = toSun.y / horizontal;
    float pitch = pcT.invAtlasRes / pcT.invWorldSize;
    // Near the eye leave contact-scale detail to the shadow maps. Increase
    // sampling density toward the receiver and widen the penumbra as the
    // blocker recedes. Distance is horizontal metres, independent of LOD.
    float start = max(pitch * 1.25f, lerp(4.0f, 1.0f, smoothstep(0, 250, viewDepth)));
    float bias = max(0.06f, pitch * 0.045f);
    float spread = min(0.016f, slope * 0.45f);
    float end = min(reach, (pcT.baseY + pcT.range - groundY) / max(slope - spread, 1e-5f));
    if (end <= start)
        return 1.0f;
    int count = clamp(pcT.hfSteps, 4, 64);
    float invCount = rcp(float(count));
    float stride = min(pitch, (end - start) * invCount);
    float extra = end - start - stride * count;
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
        if (pcT.occlusionSlot != 0xFFFFFFFFu)
        {
            float farT = TerrainRayDistance(last - 1, invCount, start, stride, extra);
            float top = TerrainSegmentMax(a, uv + dir * farT);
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
            float y = pcT.baseY + TerrainHeight01(pcT.shadowHeightSlot, sampleUv) * pcT.range;
            float clearance = groundY + slope * t + bias - y;
            float width = max(0.05f, spread * t);
            float lit = smoothstep(-width, width, clearance);
            lit = lerp(lit, 1.0f, smoothstep(0.84f * reach, reach, t));
            visibility = min(visibility, lit);
            if (visibility <= 0.0f)
                return 0.0f;
        }
    }
    return visibility;
}
