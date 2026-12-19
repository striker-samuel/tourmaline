// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "world_palette.hlsli"
#include "terrain_grain.hlsli"

float MeadowGrowth(float2 p)
{
    return TerrainGrain(p, 0, 21.f, float2(.8f, .6f)).x
         + .38f * TerrainGrain(p, 0, 7.f, float2(-.28f, .96f)).x;
}

// Match MountainDescent::Cover. G remains placement and A remains coverage.
float2 TerrainRunCover(float3 paint, float height)
{
    float2 weights = saturate(float2(1.0f-paint.r-paint.b, paint.r));
    return weights * (1.0f - smoothstep(680.0f, 930.0f, height));
}

float TerrainVolcanicRock(float up, float elevation)
{
    return max(1.0 - smoothstep(0.55, 0.96, up), smoothstep(240.0, 1440.0, elevation));
}

// Main and mirrored views read the same interpolated mask at every LOD.
// In the ecotope layout G is reserved for placement and A for coverage.
float TerrainSnowCover(float snowLine, float elevation, float up)
{
    return smoothstep(snowLine - 240.0f, snowLine + 380.0f, elevation)
         * smoothstep(0.27f, 0.72f, up);
}

static const float3 TerrainPowder = float3(0.76f, 0.83f, 0.94f);

float4 TerrainGroundMaterial(GPU_PTR_READ(FrameUniforms) framePtr, float3 paint, float up,
                             uint ecotopes, float elevation)
{
    float3 soil;
    if (ecotopes != 0u)
    {
        float3 meadow = float3(0.195, 0.305, 0.094);
        float3 heath = float3(0.52, 0.306, 0.112);
        float3 wetland = float3(0.065, 0.157, 0.079);
        soil = heath * paint.r + wetland * paint.b
             + meadow * saturate(1.0 - paint.r - paint.b);
    }
    else
        soil = lerp(float3(0.16, 0.20, 0.11), float3(0.55, 0.56, 0.50), paint.r);
    float wetlandWeight = ecotopes != 0u ? saturate(paint.b) : 0.0f;
    float4 material = WorldPaletteSample(framePtr, PALETTE_GROUND, PaletteWeights(paint.rb),
        float4(soil, lerp(0.90f, 0.70f, wetlandWeight)));
    // Retain the volcanic rock overlay above painted soil.
    if (ecotopes == 2u)
    {
        float bare = TerrainVolcanicRock(up, elevation);
        float3 rock = lerp(float3(0.043, 0.037, 0.045), float3(0.18, 0.069, 0.032),
                           smoothstep(0.55, 0.975, up));
        material.rgb = lerp(material.rgb * 0.58, rock, bare);
    }
    else
        material.rgb = lerp(material.rgb, float3(0.36, 0.33, 0.30), saturate((1.0 - up) * 3.2));
    return material;
}
