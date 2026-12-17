// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#define TERRAIN_NOPC
#include "common.hlsli"
#include "environment.hlsli"
#include "terrain_push.hlsli"

// TerrainGrid binds a single set of RGBA8 masks per block at every LOD.
// The instance stream selects the same origin and skirt for every pass.
struct VSIn
{
    [[vk::location(0)]] float4 attributes : COLOR0;
    [[vk::location(1)]] float4 block : POSITION;
    uint vertex : SV_VertexID;
};

struct VSOut
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] float3 normal : TEXCOORD1;
    [[vk::location(2)]] float4 tangentBFlip : TEXCOORD2;
    [[vk::location(3)]] float4 color : COLOR1;
};

// L0 is 65 x 65 followed by bottom, top, left and right rings.
// BuildSharedGridIndices selects every second/fourth mask on coarser LODs.
uint2 GridPoint(uint vertex, out bool skirt)
{
    uint id = vertex % 4485u;
    uint i = id % 65u;
    uint j = id / 65u;
    skirt = j >= 65u;
    if (j < 65u)
        return uint2(i, j);
    return j < 67u ? uint2(i, (j - 65u) * 64u) : uint2((j - 67u) * 64u, i);
}

#ifndef TERRAIN_FAR
// Match SampleH01 on the CPU. Hardware bilinear subtexel precision can
// shift near silhouettes relative to placement, depth and the shoreline.
// Gather the four clamped texels at the center of the footprint and do
// the two interpolations with the original floating-point weights.
float GridHeight(float2 local, float pitch)
{
    precise float2 p = clamp(local, 0.0f, rcp(pcT.invWorldSize) - 0.0001f) / pitch - 0.5f;
    float2 cell = floor(p);
    float2 f = p - cell;
    float4 taps = textures[NonUniformResourceIndex(pcT.atlasSlot)].GatherRed(
        samplers[2], (cell + 1.0f) * pcT.invAtlasRes);
    precise float2 h = taps.wx + (taps.zy - taps.wx) * f.x;
    precise float height = pcT.baseY + (h.x + (h.y - h.x) * f.y) * pcT.range;
    return height;
}
#endif

VSOut mainVS(VSIn IN)
{
    bool skirt;
    uint2 grid = GridPoint(IN.vertex, skirt);
    precise float2 xz = IN.block.xy + float2(grid) * (pcT.blockSize / 64.0f);
    float2 origin = float2(pcT.originX, pcT.originZ);
    float pitch = IN.block.w;
#ifdef TERRAIN_FAR
    float2 uv = (xz - origin) * pcT.invWorldSize;
    float2 dx = float2(pcT.invAtlasRes, 0.0f);
    float y = pcT.baseY + TerrainHeight01(pcT.atlasSlot, uv) * pcT.range;
    float2 slope = float2(
        TerrainHeight01(pcT.atlasSlot, uv + dx) - TerrainHeight01(pcT.atlasSlot, uv - dx),
        TerrainHeight01(pcT.atlasSlot, uv + dx.yx) - TerrainHeight01(pcT.atlasSlot, uv - dx.yx))
        * (0.5f * pcT.range * pcT.invWorldSize / pcT.invAtlasRes);
#else
    float2 dx = float2(pitch, 0.0f);
    float y = GridHeight(xz - origin, pitch);
    float2 slope = float2(
        GridHeight(xz + dx - origin, pitch) - GridHeight(xz - dx - origin, pitch),
        GridHeight(xz + dx.yx - origin, pitch) - GridHeight(xz - dx.yx - origin, pitch))
        / (2.0f * pitch);
#endif
    float3 world = float3(xz.x, skirt ? y - IN.block.z : y, xz.y);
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
    OUT.color = IN.attributes;
    return OUT;
}
