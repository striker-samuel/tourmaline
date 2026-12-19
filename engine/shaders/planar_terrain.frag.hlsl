// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#define TERRAIN_NOPC
#include "light.hlsli"
#include "common.hlsli"
#include "environment.hlsli"
#include "shadows.hlsli"
#include "terrain_push.hlsli"
#include "terrain_shadow.hlsli"
#include "terrain_material.hlsli"
#include "terrain_coverage.hlsli"

struct VSOut {
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] float3 normal : TEXCOORD1;
    [[vk::location(2)]] float2 reliefSlope : TEXCOORD2;
    [[vk::location(3)]] float4 color : COLOR1;
};
float4 mainPS(VSOut IN) : SV_Target0 {
    ClipTerrain(IN.color);
    FrameUniforms frame = pcT.frameUniforms.Get();
    EnvironmentFrameData env = frame.env;
    float3 N = normalize(IN.normal);
    float3 albedo = TerrainGroundMaterial(pcT.frameUniforms, IN.color.rgb, N.y, pcT.ecotopes, IN.worldPos.y).rgb;
    float3 L = normalize(env.sunDirection.xyz + 1e-9);
    float3 sunE = env.sunColor.rgb * max(env.sunColor.w,0.0) * saturate(dot(N,L));
    // A mirrored hillside must not receive direct sun through the
    // mountain shading it in Main. Only read the resident heightfield.
    if (pcT.hfShadow >= 2 && L.y > 0 && dot(N, L) > 0)
    {
        float2 uv = (IN.worldPos.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
        float ground = pcT.baseY + TerrainHeight01(pcT.atlasSlot, uv) * pcT.range;
        sunE *= TerrainRaymarchShadow(uv, ground, L, length(IN.worldPos - frame.cameraPos));
    }
    float3 unusedFog;
    float unusedDensity;
    float3 sky = EnvSurfaceLighting(IN.worldPos, N, frame, unusedFog, unusedDensity);
    sky = DistantTerrainDiffuse(frame, IN.worldPos, N, sky);
    return float4(SanitizeHdr(albedo * (sunE / 3.14159265 + sky)), 1);
}
