// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Tiled terrain fragment shader (near tiles + far L3).
//
// Lambert sun + EvaluateIrradiance sky ambient + env fog — the SAME env
// block the scene reads (FrameUniforms.env), so the terrain composites
// with the world's lighting/exposure.
//
// Minimum of PCF/EVSM visibility and heightfield visibility, including
// inter-ridge shadows beyond the last cascade.
//
// Push: ONE block (DXC single-push rule) — the scene mirror + terrain tail
// in terrain_push.hlsli (TERRAIN_NOPC excludes the scene pc from this
// stage). Shadow helpers use the direct (non-FromPC) variants on pcT.
#define TERRAIN_NOPC
#include "light.hlsli"
#include "common.hlsli"
#include "environment.hlsli"

// Must be defined after common.hlsli symbols.
#include "shadows.hlsli"
#include "terrain_push.hlsli"
#include "terrain_material.hlsli"
#include "terrain_shadow.hlsli"

static const float PI = 3.14159265359f;

struct VSOut
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] float3 normal : TEXCOORD1;
    [[vk::location(2)]] float4 tangentBFlip : TEXCOORD2;
    [[vk::location(3)]] float4 color : COLOR1;
};

#include "terrain_grain.hlsli"

float4 mainPS(VSOut IN) : SV_Target0
{
    float2 xz = IN.worldPos.xz;
    float footprint = max(length(ddx(xz)), length(ddy(xz)));
    // Vertex alpha carries hole coverage rather than material opacity.
    // This is the SOLE hole-masking mechanism: interpolated alpha clips
    // coastline triangles cleanly (the per-vertex NaN clip-coordinate
    // cutout that used to live in the VS was removed because it exploded
    // mixed land/water primitives).
    clip(IN.color.a - 0.5f);
    FrameUniforms frame = pcT.frameUniforms.Get();
    EnvironmentFrameData env = frame.env;

    float viewDepth = length(IN.worldPos - frame.cameraPos.xyz);
    float2 uv = (xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    float pitch = pcT.invAtlasRes / pcT.invWorldSize;
    float2 dx = float2(pcT.invAtlasRes, 0.0f);
    float2 slope = float2(
        TerrainHeight01(pcT.atlasSlot, uv + dx) - TerrainHeight01(pcT.atlasSlot, uv - dx),
        TerrainHeight01(pcT.atlasSlot, uv + dx.yx) - TerrainHeight01(pcT.atlasSlot, uv - dx.yx))
        * (0.5f * pcT.range / pitch);
    float3 fieldN = normalize(float3(-slope.x, 1.0f, -slope.y));
    float3 N = normalize(lerp(fieldN, IN.normal, smoothstep(0.7f, 2.0f, footprint / pitch)));
    // Fine soil breakup stays fixed in world space across all block LODs.
    float3 grain = TerrainGrain(xz, footprint, 26.0f, float2(0.80f, 0.60f))
                 + TerrainGrain(xz, footprint, 7.1f, float2(0.96f, -0.28f))
                 + TerrainGrain(xz, footprint, 2.3f, float2(0.28f, 0.96f))
                 + TerrainGrain(xz, footprint, 0.61f, float2(0.6f, -0.8f));
    N = normalize(N - float3(grain.y, 0.0f, grain.z) * 0.045f);
    float3 albedo = TerrainGroundAlbedo(IN.color.rgb, N.y, pcT.ecotopes);
    albedo *= 1.0f + 0.24f * grain.x;
    // Narrow band of damp soil above the waterline, tied to the
    // rasterized height so it follows every geometry LOD.
    float dry = smoothstep(0.0f, 1.1f, IN.worldPos.y - pcT.waterLevel);
    albedo = lerp(float3(0.16, 0.135, 0.09) * (1.0 + 0.26 * grain.x), albedo, dry);

    // Direct sun (Lambert 1/PI, the scene convention).
    float3 L = normalize(env.sunDirection.xyz + 1e-9);
    float NdotL = saturate(dot(N, L));
    float3 sunE = env.sunColor.rgb * max(env.sunColor.w, 0.0) * NdotL;

    // Shadow: shadowmap receive (lights[0] sun convention; the numCascades
    // guard is the pass-off switch, same as the cascade debug view).
    float shadow = 1.0f;
    if (pcT.hfShadow >= 1)
    {
        shadow = TerrainSunVisibility(IN.worldPos, N, L, IN.pos.xy);
        // Heightfield raymarch: min() keeps the darkest occluder without
        // double-darkening where both agree.
        if (pcT.hfShadow >= 2 && NdotL > 0.0f && shadow > 0.0f)
        {
            float groundY = pcT.baseY + TerrainHeight01(pcT.atlasSlot, uv) * pcT.range;
            shadow = min(shadow, TerrainRaymarchShadow(uv, groundY, L, viewDepth));
        }
    }
    sunE *= shadow;

    // Sky ambient (hemisphere blend of zenith/horizon/ground). Analytic
    // env zones override it per pixel: the covering OBB's tint +
    // intensity blend with the plain look by blendWeight * falloff.
    float3 skyE = EvaluateIrradiance(N, env);
    float zoneWeight = 0.0;
    EnvZoneLook zoneLook;
    if (EnvZoneAt(IN.worldPos, frame, zoneWeight, zoneLook))
        skyE = lerp(skyE, EnvZoneIrradiance(zoneLook, N, env), zoneWeight);

    float3 color = albedo * (sunE / PI + skyE);

    // Env fog (same factor/mode the scene pixels blend with). Zones own
    // the fog color + density: the zone look lerps with the plain env by
    // the same weight.
    float3 fogHdr = env.fogColor.rgb * env.fogColor.w;
    float fogDensity = env.fogDensityHeight.x;
    if (zoneWeight > 0.0)
    {
        float3 zoneFogHdr;
        float zoneFogDensity;
        EnvZoneFog(zoneLook, frame, zoneFogHdr, zoneFogDensity);
        fogHdr = lerp(fogHdr, zoneFogHdr, zoneWeight);
        fogDensity = lerp(fogDensity, zoneFogDensity, zoneWeight);
    }
    float fog = ComputeFogFactorDensity(viewDepth, IN.worldPos.y, env,
        fogDensity);
    color = lerp(color, fogHdr, fog);

    return float4(color, 1.0);
}
