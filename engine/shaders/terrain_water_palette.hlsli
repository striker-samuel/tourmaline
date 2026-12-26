// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "world_palette.hlsli"
#include "terrain_snow.hlsli"
#include "terrain_patch.hlsli"

// Sample the same resident paint grid as the water material. Adjacent
// segments evaluate identical weights at a shared crossing.
float4 ShorePaint(float2 uv, uint n, GPU_PTR_READ(TerrainPatches) roots)
{
    float2 grid = saturate(uv) * n;
    uint2 cell = min(uint2(grid),n-1u);
    TerrainPatch patch = roots.Get().items[cell.y*n+cell.x];
    uint row = patch.grid & 255u;
    float2 coord = (grid-cell)*(row-1u);
    uint2 ij = min(uint2(coord),row-2u);
    uint i = ij.y*row+ij.x;
    float2 t = coord-ij;
    uint4 shift = uint4(0,8,16,24);
    float4 a = (patch.samples.Get().data[i].y >> shift) & 255u;
    float4 b = (patch.samples.Get().data[i+1u].y >> shift) & 255u;
    float4 c = (patch.samples.Get().data[i+row].y >> shift) & 255u;
    float4 d = (patch.samples.Get().data[i+row+1u].y >> shift) & 255u;
    return lerp(lerp(a,b,t.x),lerp(c,d,t.x),t.y)/255.f;
}

#ifdef TERRAIN_WATER
float4 ShorePaint(float2 uv)
{
    return ShorePaint(uv, pcT.blocksPerAxis, pcT.patches);
}

void WaterPalette(float3 weights, float elevation, out float4 deep, out float4 shallows)
{
    deep = WorldPaletteSample(pcT.frameUniforms, PALETTE_WATER, weights, float4(.013,.093,.115,1));
    shallows = WorldPaletteSample(pcT.frameUniforms, PALETTE_SHALLOWS, weights, float4(.23,.22,.14,1));
    // Water draws reuse the swash addresses at bytes 32..47 as two
    // RGBA8 rows, snow line and enable bits. Swash never calls this.
    uint mask = uint(pcT.windVolumes >> 32);
    if (mask != 0u)
    {
        float snow = AlpineWeight(asfloat(uint(pcT.windVolumes)), elevation);
        if (mask & 1u)
            deep = lerp(deep, PaletteDecode(uint(pcT.surfaceAddress), PALETTE_WATER), snow);
        if (mask & 2u)
            shallows = lerp(shallows, PaletteDecode(uint(pcT.surfaceAddress >> 32), PALETTE_SHALLOWS), snow);
    }
}
#endif
