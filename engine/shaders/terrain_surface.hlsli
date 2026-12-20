// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include "terrain_material.hlsli"
#include "terrain_coverage.hlsli"
#include "terrain_grain.hlsli"
#include "terrain_tracks.hlsli"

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
    float ambientVisibility;
    float snow;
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
        blade.ambientVisibility = 1.0f;
        blade.snow = 0;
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
    surface.ambientVisibility = 1.0f;
    surface.snow = 0;
    [branch] if (pcT.reliefSettings.z != 0xffffffffu)
    {
        float4 overview = textures[NonUniformResourceIndex(pcT.reliefSettings.z)]
            .SampleGrad(samplers[2], uv, dxWorld.xz * pcT.invWorldSize, dyWorld.xz * pcT.invWorldSize);
        surface.albedo = overview.rgb;
        surface.ambientVisibility = overview.a;
    }
    surface.roughness = lerp(0.55f, material.a, dry);
    ApplyTerrainRelief(surface, IN.worldPos, IN.color.rb, max(length(dxWorld), length(dyWorld)), elevation);
    [branch] if (pcT.tracks != 0)
    {
        float snowLine = vk::RawBufferLoad<float>(pcT.tracks + 12u);
        if (snowLine > 0.0f)
        {
            // Match the descent cover. Cold powder replaces the cracked
            // rock detail. Dry heath grades into darker wet sand at sea level.
            float snow = smoothstep(snowLine - 150.f, snowLine + 50.f, elevation)
                       * smoothstep(.19f, .52f, N.y + .05f * grain.x);
            float sand = (1.f - smoothstep(680.f,930.f,IN.worldPos.y)) * saturate(IN.color.r);
            float shore = IN.worldPos.y - pcT.waterLevel;
            float beachDry = smoothstep(1.f,7.5f,shore + 1.8f * grain.x);
            float wind = (1.f-smoothstep(.1f,.5f,footprint))
                       * sin(dot(xz,float2(2.4f,4.6f)) + grain.x * 6.f);
            float3 dune = lerp(float3(.94f,.78f,.51f), material.rgb * 1.10f,
                               smoothstep(34.f,210.f,shore + 12.f * grain.x));
            float3 sandColor = lerp(material.rgb * float3(.24f,.21f,.18f), dune, beachDry)
                             * (1.f + .10f * grain.x + .05f * wind);
            surface.albedo = lerp(surface.albedo, sandColor, sand);
            surface.roughness = lerp(surface.roughness, lerp(.26f,.80f,beachDry), sand);
            surface.snow = snow;
            float3 powder = float3(.84f,.92f,1.f) * (1.f + .094f * grain.x);
            surface.albedo = lerp(surface.albedo, powder, snow);
            surface.roughness = lerp(surface.roughness, .88f, snow);
            float2 powderSlope = .062f * grain.yz;
            if (snow > 0.f && footprint < .17f)
                powderSlope += .085f * TerrainGrain(xz, footprint, .28f, float2(.8f,-.6f)).yz;
            surface.normal = normalize(lerp(surface.normal,N,saturate(snow + sand))
                                     + float3(powderSlope.x, 0, powderSlope.y) * snow
                                     + float3(.025f,0,.048f) * wind * sand);
        }
        float3 rut = TerrainTrackSample(pcT.tracks, xz, true);
        float packed = saturate(rut.x * 5.0f);
        float bank = saturate(-rut.x * 7.0f);
        float3 slopeChange = float3(rut.y, 0, rut.z);
        surface.normal = normalize(surface.normal + slopeChange * surface.normal.y);
        surface.shadowNormal = normalize(surface.shadowNormal + slopeChange * surface.shadowNormal.y);
        surface.albedo *= 1.0f - packed * lerp(.35f, .18f, IN.color.b) + .16f * bank;
        surface.ambientVisibility *= 1.0f - .28f * packed;
        surface.roughness *= 1.0f - .25f * packed;
    }
    return surface;
}
