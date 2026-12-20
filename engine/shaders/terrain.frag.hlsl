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
    // Editor inspection reads the same interpolated channels as shading.
    // Keep coverage clipping and terrain relief, bypass soil/rock blending.
    const uint channel = pcT.reliefSettings.y;
    if (channel != 0u && pcT.grassPass == 0u)
    {
        float4 mask = saturate(IN.color);
        float3 tint;
        if (channel == 1u)
        {
            tint = float3(0.13, 0.46, 0.10) * saturate(1.0 - mask.r - mask.b)
                 + float3(0.85, 0.36, 0.06) * mask.r
                 + float3(0.065, 0.40, 0.82) * mask.b;
        }
        else
        {
            float value = channel == 2u ? mask.g : mask.a;
            tint = lerp(float3(0.02, 0.025, 0.03), float3(0.10, 0.85, 0.62), value);
        }
        float shade = 0.45 + 0.55 * saturate(dot(ground.normal, normalize(float3(-0.4, 0.8, 0.6))));
        // Match the other debug views. The scene tonemapper applies
        // frame exposure to HDR input, including this overlay.
        return float4(tint * shade / max(pcT.frameUniforms.Get().exposure, 1e-6), 1.0);
    }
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
        // Bias follows the geometric surface, independent of parallax.
        shadow = TerrainSunVisibility(IN.worldPos, ground.shadowNormal, L, IN.pos.xy);
        // Only Main has the camera depth that produced contact / RT visibility.
        // Mirrored views pass hfShadow=0 and must never sample this screen.
        if (frame.contactShadowIndex != 0xffffffffu)
        {
            float2 screen = IN.pos.xy * frame.invViewportSize;
            float visibility = textures[NonUniformResourceIndex(frame.contactShadowIndex)]
                .SampleLevel(samplers[0], screen, 0).r;
            shadow = min(shadow, saturate(visibility));
        }
        // Heightfield raymarch: min() keeps the darkest occluder without
        // double-darkening where both agree.
        if (pcT.hfShadow >= 2 && NdotL > 0.0f && shadow > 0.0f)
        {
            float groundY = pcT.baseY + TerrainHeight01(pcT.atlasSlot, uv) * pcT.range;
            shadow = min(shadow, TerrainRaymarchShadow(uv, groundY, L, viewDepth));
        }
    }
    sunE *= shadow;

    float3 fogHdr;
    float fogDensity;
    float3 skyE = EnvSurfaceLighting(IN.worldPos, N, frame, fogHdr, fogDensity);
    skyE = DistantTerrainDiffuse(frame, IN.worldPos, N, skyE);
    float3 color = albedo * (sunE / PI + skyE * ground.ambientVisibility);
    float fog = ComputeFogFactorDensity(viewDepth, IN.worldPos.y, env,
        fogDensity);
    color = lerp(color, fogHdr, fog);

    return float4(color, 1.0);
}
