// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Terrain push and bindless declarations must precede this include.
// The R16 ground is the common receiver across all geometry LODs. A pak
// with raised static geometry supplies a separate R16 caster surface.
// Terrain and its water surface share the sunlight visibility rules.
float TerrainSunVisibility(float3 P, float3 N, float3 L, float2 pixel)
{
    if (pcT.hfShadow < 1 || pcT.numCascades == 0)
        return 1.0f;
    Light light = pcT.bLights.Get().lights[0];
    if (light.shadow_map_index < 0)
        return 1.0f;
    if (pcT.frameUniforms.Get().evsmMode != 0u)
        return GetShadowFactorEvsmCascaded(0, P, N, -L, light.shadow_map_index,
            pcT.numCascades, pcT.frameUniforms.Get().view, pcT.cascadeBuffer,
            (uint)light.shadow_map_index, EVSM_EXPONENT, pixel);
    return GetShadowFactorCascaded(pcT.comparisonSamplerId, P, N, -L, light.shadow_map_index,
        pcT.numCascades, pcT.frameUniforms.Get().view, pcT.cascadeBuffer);
}

#include "heightfield_sun.hlsli"

// A height envelope fills overhangs down to the ground. Hand off
// static meshes to that approximation only as their real shadows fade.
float TerrainProxyWeight(float3 P)
{
    if (pcT.numCascades == 0u)
        return 1.f;
    if (pcT.bLights.Get().lights[0].shadow_map_index < 0)
        return 1.f;
    uint last = pcT.numCascades - 1u;
    float end = pcT.cascadeBuffer.Get().dir.cascades[last].splitEnd;
    float begin = last ? pcT.cascadeBuffer.Get().dir.cascades[max(last, 1u)-1u].splitEnd : 0.f;
    float fraction = max(.15f, pcT.cascadeBuffer.Get().dir.finalCascadeFade);
    float z = -mul(pcT.frameUniforms.Get().view, float4(P, 1.f)).z;
    return smoothstep(end - max(.01f, fraction * (end - begin)), end, z);
}

float TerrainRaymarchShadow(float2 uv, float groundY, float3 toSun, float viewDepth, float proxy = 1.f)
{
    HeightfieldSunData field = { pcT.shadowHeightSlot, pcT.occlusionSlot, pcT.hfSteps,
        pcT.invWorldSize, pcT.baseY, pcT.range, pcT.invAtlasRes,
        pcT.frameUniforms.Get().terrainShadowReach, pcT.frameUniforms.Get().terrainShadowViewDistance };
    return HeightfieldSunVisibility(field, uv, groundY, toSun, viewDepth, pcT.atlasSlot,
                                    pcT.atlasSlot == pcT.shadowHeightSlot ? 1.f : proxy);
}
