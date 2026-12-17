// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#define TERRAIN_NOPC
#include "common.hlsli"
#include "environment.hlsli"
#include "terrain_push.hlsli"

struct VSOut
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] float3 normal : TEXCOORD1;
    [[vk::location(2)]] float4 tangentBFlip : TEXCOORD2;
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
    TerrainPoint p = PatchPoint(leaf, GridPoint(vertex, skirt));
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
    OUT.normal = normalize(float3(-slope.x, 1.0f, -slope.y));
#ifndef TERRAIN_FAR
    // Keep the original half-precision normal used by the near material.
    OUT.normal = f16tof32(f32tof16(OUT.normal));
#endif
    OUT.tangentBFlip = float4(normalize(float3(1.0f, slope.x, 0.0f)), -1.0f);
    OUT.color = p.paint;
    return OUT;
}
#endif
