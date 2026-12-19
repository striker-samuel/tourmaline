// SPDX-License-Identifier: MIT
#pragma once
#include "terrain_patch.hlsli"

// Mirror of tour::DdgiTerrain. Only the immutable ground atlas is a
// surface. The raised shadow atlas also contains buildings with a BLAS.
struct DdgiTerrain {
    uint64_t roots;
    uint slot, resolution;
    float originX, originZ, invSize, baseY;
    float range, snowLine;
    uint blocks, ecotopes;
};

float2 DdgiGroundUv(DdgiTerrain g, float2 xz)
{
    return (xz - float2(g.originX, g.originZ)) * g.invSize;
}

// Use the resident coarse root masks, which stay valid as detailed
// patches stream. R/B are palette weights and A cuts holes in the ground.
float4 DdgiPaintTap(TerrainPatch patch, uint index)
{
    return float4((patch.samples.Get().data[index].y >> uint4(0,8,16,24)) & 255u) / 255.f;
}

float4 DdgiGroundPaint(DdgiTerrain g, float2 uv)
{
    float2 grid = saturate(uv) * g.blocks;
    uint2 block = min(uint2(grid), g.blocks - 1u);
    TerrainPatch patch = GPU_PTR_READ(TerrainPatches)(g.roots).Get().items[block.y * g.blocks + block.x];
    uint row = patch.grid & 255u;
    float2 local = (grid - float2(block)) * (row - 1u);
    uint2 ij = min(uint2(local), row - 2u);
    uint first = ij.y * row + ij.x;
    float2 f = local - float2(ij);
    return lerp(lerp(DdgiPaintTap(patch, first), DdgiPaintTap(patch, first + 1u), f.x),
                lerp(DdgiPaintTap(patch, first + row), DdgiPaintTap(patch, first + row + 1u), f.x), f.y);
}

float DdgiGroundLift(DdgiTerrain g, float3 p, float clearance)
{
    if (g.roots == 0)
        return 0.f;
    float2 uv = DdgiGroundUv(g, p.xz);
    if (any(uv < 0.f) || any(uv > 1.f))
        return 0.f;
    float h = textures[g.slot].SampleLevel(samplers[2], uv, 0).r;
    float lift = g.baseY + g.range * h + clearance - p.y;
    if (lift <= 0.f)
        return 0.f;
    return DdgiGroundPaint(g, uv).a >= .5f ? lift : 0.f;
}

struct DdgiGroundHit {
    float t;
    float3 normal;
    float3 paint;
};

// Traverse successive bilinear cells up to the nearest mesh. Within a
// cell the signed vertical gap is quadratic along the ray. Solving for
// its first descending zero catches a ridge even if both ends are clear.
bool DdgiMarchGround(DdgiTerrain g, float3 origin, float3 dir, float tMin, float tMax,
                     out DdgiGroundHit hit)
{
    hit = (DdgiGroundHit)0;
    if (g.roots == 0 || min(origin.y, origin.y + tMax * dir.y) > g.baseY + g.range)
        return false;
    const float2 uv = DdgiGroundUv(g, origin.xz);
    const float2 du = dir.xz * g.invSize;
    // Clip to the actual atlas footprint. Keep vertical rays stationary.
    const bool2 still = abs(du) < 1e-14f;
    if (any(still & ((uv < 0.f) | (uv > 1.f))))
        return false;
    const float2 inv = rcp(select(still, 1e-14f, du));
    float2 a = -uv * inv, b = (1.f - uv) * inv;
    float2 enter = select(still, -1e20f, min(a,b)), leave = select(still, 1e20f, max(a,b));
    float t = max(tMin, max(enter.x, enter.y));
    float end = min(tMax, min(leave.x, leave.y));
    if (t >= end)
        return false;

    const float2 start = uv * g.resolution - .5f;
    const float2 v = du * g.resolution;
    int2 cell = int2(floor(start + t * v));
    const int2 stepCell = select(v < 0.f, -1, 1);
    const float2 dt = rcp(max(abs(v), 1e-12f));
    float2 boundary = (float2(cell) + select(v < 0.f, 0.f, 1.f) - start) * stepCell * dt;
    // A clipped ray crosses at most resolution+1 boundaries on each axis.
    [loop]
    for (uint i = 0u; i < 2u * g.resolution + 3u && t < end; ++i)
    {
        const float next = min(end, min(boundary.x, boundary.y));
        // Gather order is (01,11,10,00). Clamp sampler matches TerrainHeight01.
        const float2 center = float2(cell + 1) / float(g.resolution);
        float4 h = textures[g.slot].GatherRed(samplers[2], center).wzxy * g.range;
        const float2 slope = h.yz - h.xx;
        const float mixed = h.w - h.z - slope.x;
        const float2 p = saturate(start + v * t - float2(cell));
        const float2 grad = slope + mixed * p.yx;
        const float c = (origin.y - g.baseY) + dir.y * t
                      - (h.x + dot(slope, p) + mixed * p.x * p.y);
        const float rate = dir.y - dot(grad, v);
        const float quad = -mixed * v.x * v.y;
        const float disc = rate * rate - 4.f * quad * c;
        // Rationalized smaller crossing avoids cancellation for nearly
        // planar cells. A ray entering from outside below a cliff hits now.
        float denom = sqrt(max(disc, 0.f)) - rate;
        float offset = c <= 0.f ? 0.f : 2.f * c / max(denom, 1e-12f);
        if ((c <= 0.f || (disc >= 0.f && denom > 0.f)) && offset <= next - t)
        {
            float4 paint = DdgiGroundPaint(g, uv + (t + offset) * du);
            if (paint.a >= .5f)
            {
                hit.t = t + offset;
                float2 d = (grad + mixed * v.yx * offset) * (g.invSize * g.resolution);
                hit.normal = normalize(float3(-d.x, 1.f, -d.y));
                hit.paint = paint.rgb;
                return true;
            }
        }
        bool2 advance = boundary <= next;
        cell += select(advance, stepCell, 0);
        boundary += select(advance, dt, 0.f);
        t = max(t, next);
    }
    return false;
}
