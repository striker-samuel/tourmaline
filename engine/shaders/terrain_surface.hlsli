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
    float trackDepth; // signed displacement sampled at the receiver
    float snow;
    float scatter; // loose powder weight after compaction
};

#include "terrain_relief.hlsli"

// Main and the camera prepass evaluate the same LOD blend, soil grain,
// ecotopes and damp shoreline. Compute derivatives before discarding holes.
TerrainSurface TerrainGroundSurface(VSOut IN, float2 uv)
{
    if (pcT.surfaceMode == 1u)
    {
        ClipGrass(IN.color, IN.pos.xy);
        TerrainSurface blade;
        blade.normal = normalize(IN.normal);
        blade.shadowNormal = blade.normal;
        blade.albedo = IN.color.rgb;
        blade.roughness = 0.86f;
        blade.ambientVisibility = 1.0f;
        blade.snow = 0;
        blade.scatter = 0;
        blade.trackDepth = 0;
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
    float3 broad = TerrainGrain(xz, footprint, 26.0f, float2(0.80f, 0.60f));
    float3 grain = broad + TerrainGrain(xz, footprint, 7.1f, float2(0.96f, -0.28f))
                 + TerrainGrain(xz, footprint, 2.3f, float2(0.28f, 0.96f))
                 + TerrainGrain(xz, footprint, 0.61f, float2(0.6f, -0.8f));
    N = normalize(N - float3(grain.y, 0.0f, grain.z) * 0.045f);
    float elevation = IN.worldPos.y + 55.0f * grain.x;
    float4 material = TerrainGroundMaterial(IN.color.rgb, N.y, pcT.ecotopes, elevation);
    float3 albedo = material.rgb * (1.0f + 0.24f * grain.x);
    float shore = IN.worldPos.y - pcT.waterLevel;
    float dry = smoothstep(0.0f, pcT.tracks != 0 ? 3.f : 1.1f, shore);
    albedo = lerp(float3(0.16, 0.135, 0.09) * (1.0 + 0.26 * grain.x), albedo, dry);

    TerrainSurface surface;
    surface.normal = N;
    surface.shadowNormal = N;
    surface.albedo = albedo;
    surface.ambientVisibility = 1.0f;
    surface.snow = 0;
    surface.scatter = 0;
    surface.trackDepth = 0;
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
        float powderDepth = 0.f;
        float snowLine = vk::RawBufferLoad<float>(pcT.tracks + 12u);
        if (snowLine > 0.0f)
        {
            // The descent paints meadow and dry heath into the ecotope mask.
            // Heath becomes a dune field below the tree line. Keep wetland
            // and the unpainted rock on the original material path.
            if (IN.worldPos.y < 930.0f)
            {
                float2 cover = TerrainRunCover(IN.color.rgb, IN.worldPos.y);
                float ripple = sin(dot(xz, float2(2.4f, 4.6f)) + grain.x * 6.0f);
                float wind = (1.0f - smoothstep(.1f, .5f, footprint)) * ripple;
                float4 soil = WorldPaletteSample(pcT.frameUniforms, PALETTE_GROUND,
                    PaletteWeights(IN.color.rb), material);
                float3 grass = soil.rgb * (1.f + .14f * grain.x + .31f * MeadowGrowth(xz));
                // Pale windblown sand above a darker, smoother intertidal strip.
                // Both bands follow the actual terrain and the configured ocean.
                float pale = 1.f - smoothstep(34.f, 158.f, shore + 15.f * grain.x);
                // Reuse the soil noise for broad wet tongues and smaller dry
                // patches. Keep the sand saturated at the waterline itself.
                float wetReach = 1.f + .85f * broad.x;
                float beachDry = smoothstep(1.25f, 7.5f, shore / wetReach + clamp(grain.x, -1.f, 1.f));
                float3 dune = lerp(soil.rgb * 1.16f, lerp(soil.rgb, float3(.97f,.81f,.55f), .76f), pale);
                float3 sand = lerp(soil.rgb * float3(.24f,.21f,.18f), dune, beachDry)
                            * (1.f + .10f * grain.x + .05f * wind);
                surface.albedo = surface.albedo * saturate(1.0f - cover.x - cover.y)
                               + grass * cover.x + sand * cover.y;
                surface.roughness = lerp(surface.roughness,soil.a,cover.x);
                surface.roughness = lerp(surface.roughness,lerp(.26f,soil.a,beachDry),cover.y);
                surface.normal = normalize(lerp(surface.normal,N,cover.x + cover.y)
                                         + float3(.025f,0,.048f) * wind * cover.y);
            }
            float snow = TerrainSnowCover(snowLine, elevation, N.y + 0.11f * grain.x);
            surface.snow = snow;
            powderDepth = PowderDepth(snowLine, elevation);
            float3 powder = TerrainPowder * (1.0f + 0.055f * grain.x);
            surface.albedo = lerp(surface.albedo, powder, snow);
            surface.roughness = lerp(surface.roughness, 0.88f, snow);
            surface.normal = normalize(lerp(surface.normal, N, snow));
        }
        float3 rut = TerrainTrackSample(pcT.tracks, xz, true);
        surface.trackDepth = rut.x;
        float packed = saturate(rut.x * 5.0f);
        float bank = saturate(-rut.x * 7.0f);
        // A compressed base scatters less than freshly heaped powder.
        float remaining = max(0.f, powderDepth - rut.x);
        surface.scatter = surface.snow * (1.f - exp2(-1.85f * remaining)) * (1.f - .66f * packed);
        float3 slopeChange = float3(rut.y, 0, rut.z);
        surface.normal = normalize(surface.normal + slopeChange * surface.normal.y);
        surface.shadowNormal = normalize(surface.shadowNormal + slopeChange * surface.shadowNormal.y);
        surface.albedo *= 1.0f - packed * lerp(.35f, .18f, surface.snow) + .16f * bank;
        surface.ambientVisibility *= 1.0f - .28f * packed;
        surface.roughness *= 1.0f - .25f * packed;
    }
    return surface;
}
