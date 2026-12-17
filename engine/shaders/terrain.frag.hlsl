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
#include "terrain_surface.hlsli"
#include "terrain_shadow.hlsli"

static const float PI = 3.14159265359f;

float4 mainPS(VSOut IN) : SV_Target0
{
    float2 uv = (IN.worldPos.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    TerrainSurface ground = TerrainGroundSurface(IN, uv);
    float3 N = ground.normal;
    float3 albedo = ground.albedo;
    FrameUniforms frame = pcT.frameUniforms.Get();
    EnvironmentFrameData env = frame.env;
    float viewDepth = length(IN.worldPos - frame.cameraPos.xyz);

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
