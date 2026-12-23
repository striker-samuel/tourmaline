// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#include "common.hlsli"
#include "terrain_patch.hlsli"

// One indexed grid per contour segment. The first eight words contain
// the indexed indirect command and padding. Each cell emits at most two
// segments, so the append count cannot exceed the allocated range.
struct ShorePush {
    GPU_PTR_WRITE(TerrainDraws) output;
    uint firstIndex;
    uint cells;
    float3 eye;
    float level;
    float2 origin;
    float invWorld;
    float baseY;
    float range;
    uint atlas;
    uint indexCount;
    uint reserved;
};
GPU_PUSH(ShorePush, pc);

// Evaluate a shared edge in the same order in both cells. Otherwise
// rounding in the crossing position can change the normal and swell.
float2 Crossing(float2 a, float2 b, float ha, float hb)
{
    return ha > 0 ? lerp(a,b,ha/(ha-hb)) : lerp(b,a,hb/(hb-ha));
}

void EmitContour(float2 a, float2 b, float2 c, float3 h)
{
    uint mask = uint(h.x > 0) | (uint(h.y > 0) << 1) | (uint(h.z > 0) << 2);
    if (mask == 0u || mask == 7u)
        return;
    float2 points[3] = {a, b, c};
    uint odd = firstbitlow(countbits(mask) == 1 ? mask : 7u ^ mask);
    uint j = (odd + 1u) % 3u, k = (odd + 2u) % 3u;
    float2 p = Crossing(points[odd], points[j], h[odd], h[j]);
    float2 q = Crossing(points[odd], points[k], h[odd], h[k]);
    if (all(p == q))
        return;
    uint slot;
    InterlockedAdd(pc.output.Get().words[1], 1u, slot);
    uint i = 8u + 4u * slot;
    pc.output.Get().words[i] = asuint(p.x);
    pc.output.Get().words[i + 1] = asuint(p.y);
    pc.output.Get().words[i + 2] = asuint(q.x);
    pc.output.Get().words[i + 3] = asuint(q.y);
}

float Height(float2 p)
{
    float2 uv = saturate((p - pc.origin) * pc.invWorld);
    return pc.baseY - pc.level +
        textures[NonUniformResourceIndex(pc.atlas)].SampleLevel(samplers[2], uv, 0).r * pc.range;
}

[numthreads(8, 8, 1)]
void mainCS(uint3 id : SV_DispatchThreadID)
{
    // A separate reset dispatch avoids a cross-workgroup initialization race.
    if (!pc.cells)
    {
        if (all(id.xy == 0u))
        {
            pc.output.Get().words[0] = pc.indexCount;
            pc.output.Get().words[1] = 0;
            pc.output.Get().words[2] = pc.firstIndex;
            pc.output.Get().words[3] = 0;
            pc.output.Get().words[4] = 0;
        }
        return;
    }
    const float spacing = 8.f;
    float radius = (.5f * pc.cells - 2.f) * spacing;
    float dy = pc.eye.y - pc.level;
    if (abs(dy) >= radius)
        return;
    float2 lo = (floor(pc.eye.xz / spacing) + float2(id.xy) - .5f * pc.cells) * spacing;
    float2 hi = lo + spacing;
    float2 d = clamp(pc.eye.xz, lo, hi) - pc.eye.xz;
    if (dot(d,d) + dy * dy >= radius * radius)
        return;
    float4 h = float4(Height(lo), Height(float2(hi.x,lo.y)),
                      Height(float2(lo.x,hi.y)), Height(hi));
    EmitContour(lo, float2(hi.x,lo.y), float2(lo.x,hi.y), h.xyz);
    EmitContour(float2(lo.x,hi.y), float2(hi.x,lo.y), hi, h.zyw);
}
