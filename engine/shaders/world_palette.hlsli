// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Mirror WorldPartition/WorldPalette.h. Indices are compile-time constants
// at call sites. Three ecotope weights select all five attribute banks.
static const uint PALETTE_WATER = 0u;
static const uint PALETTE_SHALLOWS = 1u;
static const uint PALETTE_GROUND = 2u;
static const uint PALETTE_GRASS = 3u;
static const uint PALETTE_SIM = 4u;

float3 PaletteWeights(float2 heathWetland)
{
    float sum = heathWetland.x + heathWetland.y;
    return float3(saturate(1.0f - sum), heathWetland / max(1.0f, sum));
}

float4 PaletteDecode(uint word, uint bank)
{
    float4 v = float4((word >> uint4(0,8,16,24)) & 255u) / 255.0f;
    if (bank == PALETTE_SIM)
        return v; // moisture, fertility, traction, warmth
    // Decode before interpolation. Alpha is always linear.
    v.rgb = lerp(v.rgb / 12.92f, pow((v.rgb + 0.055f) / 1.055f, 2.4f), step(0.04045f, v.rgb));
    v.a *= bank == PALETTE_WATER ? 4.0f : (bank == PALETTE_GROUND ? 1.0f : 2.0f);
    return v;
}

float4 WorldPaletteSample(GPU_PTR_READ(FrameUniforms) framePtr, uint bank,
                          float3 weights, float4 fallback)
{
    uint4 sim = framePtr.Get().worldPalette[3];
    [branch]
    if ((sim.w & (1u << bank)) == 0u)
        return fallback;
    uint3 values = sim.xyz;
    if (bank != PALETTE_SIM)
    {
        uint index = min(bank, 3u);
        values = uint3(framePtr.Get().worldPalette[0][index],
                       framePtr.Get().worldPalette[1][index],
                       framePtr.Get().worldPalette[2][index]);
    }
    return weights.x * PaletteDecode(values.x, bank)
         + weights.y * PaletteDecode(values.y, bank)
         + weights.z * PaletteDecode(values.z, bank);
}
