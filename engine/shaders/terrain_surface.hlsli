// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include "terrain_material.hlsli"
#include "terrain_coverage.hlsli"
#include "terrain_grain.hlsli"

struct VSOut
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] float3 normal : TEXCOORD1;
    [[vk::location(2)]] float2 reliefSlope : TEXCOORD2;
    [[vk::location(3)]] float4 color : COLOR1;
};

struct TerrainSurface
{
    float3 normal;
    float3 shadowNormal;
    float3 albedo;
    float roughness;
};

#include "terrain_relief.hlsli"

// Main and the camera prepass evaluate the same LOD blend, soil grain,
// ecotopes and damp shoreline. Compute derivatives before discarding holes.
TerrainSurface TerrainGroundSurface(VSOut IN, float2 uv)
{
    if (pcT.grassPass != 0u)
    {
        TerrainSurface blade;
        blade.normal = normalize(IN.normal);
        blade.shadowNormal = blade.normal;
        blade.albedo = IN.color.rgb;
        blade.roughness = 0.86f;
        return blade;
    }
    float2 xz = IN.worldPos.xz;
    float3 dxWorld = ddx(IN.worldPos), dyWorld = ddy(IN.worldPos);
    float footprint = max(length(dxWorld.xz), length(dyWorld.xz));
    ClipTerrain(IN.color);
    float pitch = pcT.invAtlasRes / pcT.invWorldSize;
    float2 dx = float2(pcT.invAtlasRes, 0.0f);
    float2 slope = float2(
        TerrainHeight01(pcT.atlasSlot, uv + dx) - TerrainHeight01(pcT.atlasSlot, uv - dx),
        TerrainHeight01(pcT.atlasSlot, uv + dx.yx) - TerrainHeight01(pcT.atlasSlot, uv - dx.yx))
        * (0.5f * pcT.range / pitch);
    slope += IN.reliefSlope;
    float3 fieldN = normalize(float3(-slope.x, 1.0f, -slope.y));
    float3 N = normalize(lerp(fieldN, IN.normal, smoothstep(0.7f, 2.0f, footprint / pitch)));
    // Fine soil breakup stays fixed in world space across all block LODs.
    float3 grain = TerrainGrain(xz, footprint, 26.0f, float2(0.80f, 0.60f))
                 + TerrainGrain(xz, footprint, 7.1f, float2(0.96f, -0.28f))
                 + TerrainGrain(xz, footprint, 2.3f, float2(0.28f, 0.96f))
                 + TerrainGrain(xz, footprint, 0.61f, float2(0.6f, -0.8f));
    N = normalize(N - float3(grain.y, 0.0f, grain.z) * 0.045f);
    float elevation = IN.worldPos.y + 55.0f * grain.x;
    float4 material = TerrainGroundMaterial(IN.color.rgb, N.y, pcT.ecotopes, elevation);
    float3 albedo = material.rgb * (1.0f + 0.24f * grain.x);
    // Narrow band of damp soil above the waterline, tied to the
    // rasterized height so it follows every geometry LOD.
    float dry = smoothstep(0.0f, 1.1f, IN.worldPos.y - pcT.waterLevel);
    albedo = lerp(float3(0.16, 0.135, 0.09) * (1.0 + 0.26 * grain.x), albedo, dry);

    TerrainSurface surface;
    surface.normal = N;
    surface.shadowNormal = N;
    surface.albedo = albedo;
    surface.roughness = lerp(0.55f, material.a, dry);
    ApplyTerrainRelief(surface, IN.worldPos, IN.color.rb, max(length(dxWorld), length(dyWorld)), elevation);
    // Let steep faces shed the snow. Use the heightfield slope before the
    // rock normal map so exposed cliffs stay stable as relief fades out.
    float snowLine = asfloat(pcT.reliefSettings.y);
    if (snowLine > 0.0f)
    {
        float snow = smoothstep(snowLine - 240.0f, snowLine + 380.0f, elevation)
                   * smoothstep(0.27f, 0.72f, N.y + 0.11f * grain.x);
        float3 powder = float3(0.76f, 0.83f, 0.94f) * (1.0f + 0.055f * grain.x);
        surface.albedo = lerp(surface.albedo, powder, snow);
        surface.roughness = lerp(surface.roughness, 0.88f, snow);
        surface.normal = normalize(lerp(surface.normal, N, snow));
    }
    return surface;
}
