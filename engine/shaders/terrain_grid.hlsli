// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#define TERRAIN_NOPC
#include "common.hlsli"
#include "environment.hlsli"
#include "terrain_push.hlsli"
#include "terrain_grain.hlsli"
#include "terrain_deformation.hlsli"

struct VSOut
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] float3 normal : TEXCOORD1;
    [[vk::location(2)]] float2 reliefSlope : TEXCOORD2;
    [[vk::location(3)]] float4 color : COLOR1;
};

struct TerrainPoint
{
    float3 world;
    float4 paint;
};

TerrainPoint PatchPoint(TerrainPatch leaf, uint2 grid)
{
    uint row = leaf.grid & 255u;
    uint step = (leaf.grid >> 8u) & 255u;
    uint edges = leaf.grid >> 16u;
    // Collapse odd boundary vertices, including their skirts, onto the
    // shared even sample on a 2:1 interface. Parent morph is interior-only.
    if ((grid.x == 0 && (edges & 1u)) || (grid.x == 16 && (edges & 2u)))
        grid.y &= ~1u;
    if ((grid.y == 0 && (edges & 4u)) || (grid.y == 16 && (edges & 8u)))
        grid.x &= ~1u;
    precise float2 xz = leaf.region.xy + float2(grid) * (leaf.region.z / 16.0f);
    uint2 coord = step ? grid * step : grid * (row - 1u) / 16u;
    uint index = leaf.first + coord.y * row + coord.x;
    uint2 data = leaf.samples.Get().data[index];
    float y = asfloat(data.x);
    float2 uv = (xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    // Large root grids economise on coarse samples. Both sides of a
    // root boundary must still use identical displacement.
    uint2 pageCoord = coord + uint2(leaf.first % row, leaf.first / row);
    if (row < 17u || (pcT.blocksPerAxis > 64u && (any(pageCoord == 0) || any(pageCoord == 128))))
        y = pcT.baseY + TerrainHeight01(pcT.atlasSlot, uv) * pcT.range;
#ifndef TERRAIN_FAR
    if (leaf.region.w > 0 && all(grid > 0u) && all(grid < 16u) && any(grid & 1u))
    {
        // A cell is split along the (0,1)-(1,0) diagonal.
        int delta = (int(grid.x & 1u) - int(grid.y & 1u) * int(row)) * int(step);
        float a = asfloat(leaf.samples.Get().data[int(index) - delta].x);
        float b = asfloat(leaf.samples.Get().data[int(index) + delta].x);
        y = lerp(y, (a + b) * 0.5f, leaf.region.w);
    }
#endif
    TerrainPoint p;
    p.world = float3(xz.x, y, xz.y);
    p.paint = float4((data.y >> uint4(0, 8, 16, 24)) & 255u) * (1.0f / 255.0f);
    return p;
}

static const uint TERRAIN_REFINED = 1u << 28u;

// The same two bands used in the soil material provide centimetre-scale
// displacement. The gradient here is in metres per metre. Zero displacement
// at the waterline and stitched edges preserves shoreline and LOD coverage.
float3 TerrainDisplacement(TerrainPatch leaf, float3 world)
{
    float radius = min(42.0f, leaf.region.z * 0.4f);
    float dist = length(world - pcT.frameUniforms.Get().cameraPos.xyz);
    float4 focus = 0;
    [branch] if (pcT.deformationAddress != 0)
    {
        focus = vk::RawBufferLoad<float4>(pcT.deformationAddress);
        radius = min(58.0f, leaf.region.z * .47f);
        dist = length(world.xz - focus.xz);
    }
    float fade = 1.0f - smoothstep(radius * 0.55f, radius, dist);
    fade *= smoothstep(0.15f, 1.3f, world.y - pcT.waterLevel);
    uint edges = leaf.grid >> 16u;
    float2 g = (world.xz - leaf.region.xy) * (16.0f / leaf.region.z);
    if (edges & 1u) fade *= saturate(g.x);
    if (edges & 2u) fade *= saturate(16.0f - g.x);
    if (edges & 4u) fade *= saturate(g.y);
    if (edges & 8u) fade *= saturate(16.0f - g.y);
    [branch] if (fade <= 0.0f)
        return 0;
    [branch] if (pcT.deformationAddress != 0)
    {
        // Use the same bilinear height samples as the rolling solver.
        // Fade the correction back to the original stitched triangles.
        float2 uv = (world.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
        float bed = pcT.baseY + TerrainHeight01(pcT.atlasSlot, uv) * pcT.range;
        float3 delta = TerrainBumps(world.xz,focus.w) - TerrainCompression(pcT.deformationAddress,world.xz);
        delta.x += bed - world.y;
        return fade * delta;
    }
    float3 a = TerrainGrain(world.xz, 0, 7.1f, float2(0.96f, -0.28f));
    float3 b = TerrainGrain(world.xz, 0, 2.3f, float2(0.28f, 0.96f));
    return fade * (0.17f * float3(a.x, a.yz / 7.1f) + 0.10f * float3(b.x, b.yz / 2.3f));
}

// Subdivide the exact original triangle, including its stitched vertices,
// paint and morph. The shared diagonal is (0,1)-(1,0) at both scales.
TerrainPoint SubcellPoint(TerrainPatch leaf, uint2 cell, uint2 sub, out float2 extraSlope)
{
    bool upper = sub.x + sub.y > 16u;
    float2 uv = float2(upper ? 16u - sub : sub) * (1.0f / 16.0f);
    TerrainPoint a = PatchPoint(leaf, cell + (upper ? 1u : 0u));
    TerrainPoint b = PatchPoint(leaf, cell + uint2(!upper, upper));
    TerrainPoint c = PatchPoint(leaf, cell + uint2(upper, !upper));
    TerrainPoint p;
    precise float3 world = a.world * (1.0f - uv.x - uv.y) + b.world * uv.x + c.world * uv.y;
    p.paint = a.paint * (1.0f - uv.x - uv.y) + b.paint * uv.x + c.paint * uv.y;
    float3 relief = TerrainDisplacement(leaf, world);
    world.y += relief.x;
    extraSlope = relief.yz;
    p.world = world;
    return p;
}

#ifndef TERRAIN_GRASS
// BuildBlockIndices(16) appends bottom, top, left and right skirt rings.
uint2 GridPoint(uint vertex, out bool skirt)
{
    uint i = vertex % 17u;
    uint j = vertex / 17u;
    skirt = j >= 17u;
    if (!skirt)
        return uint2(i, j);
    return j < 19u ? uint2(i, (j - 17u) * 16u) : uint2((j - 19u) * 16u, i);
}

VSOut mainVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    uint id = instance;
    if (pcT.firstVisible != 0u)
        id = pcT.draws.Get().words[pcT.firstVisible + instance];
    TerrainPatch leaf = pcT.patches.Get().items[id];
    bool skirt;
    uint2 grid = GridPoint(vertex, skirt);
    float2 extraSlope = 0;
    TerrainPoint p;
    [branch] if (leaf.grid & TERRAIN_REFINED)
    {
        uint2 cell = (leaf.grid >> uint2(20u, 24u)) & 15u;
        p = SubcellPoint(leaf, cell, grid, extraSlope);
        // Keep only the outer skirt of the parent. Internal walls would
        // otherwise write depth below every cell boundary.
        uint ring = vertex / 17u;
        skirt = skirt && ((ring == 17u && cell.y == 0u) || (ring == 18u && cell.y == 15u)
                       || (ring == 19u && cell.x == 0u) || (ring == 20u && cell.x == 15u));
    }
    else
        p = PatchPoint(leaf, grid);
    float2 uv = (p.world.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    float2 dx = float2(pcT.invAtlasRes, 0.0f);
    float2 slope = float2(
        TerrainHeight01(pcT.atlasSlot, uv + dx) - TerrainHeight01(pcT.atlasSlot, uv - dx),
        TerrainHeight01(pcT.atlasSlot, uv + dx.yx) - TerrainHeight01(pcT.atlasSlot, uv - dx.yx))
        * (0.5f * pcT.range * pcT.invWorldSize / pcT.invAtlasRes);
    float3 world = p.world;
    if (skirt)
        world.y -= 3.0f;
    float4x4 viewProj = pcT.frameUniforms.Get().viewProj;
    if (pcT.mainRenderView < MAX_RENDER_VIEWS)
        viewProj = pcT.renderViews.Get().views[pcT.mainRenderView].m_viewProjectionMatrix;

    VSOut OUT;
    OUT.pos = mul(viewProj, float4(world, 1.0f));
    OUT.worldPos = world;
    slope += extraSlope;
    OUT.normal = normalize(float3(-slope.x, 1.0f, -slope.y));
#ifndef TERRAIN_FAR
    // Keep the original half-precision normal used by the near material.
    OUT.normal = f16tof32(f32tof16(OUT.normal));
#endif
    OUT.reliefSlope = extraSlope;
    OUT.color = p.paint;
    return OUT;
}
#endif
