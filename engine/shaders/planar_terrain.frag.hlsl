// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#define TERRAIN_NOPC
#include "light.hlsli"
#include "common.hlsli"
#include "cloud_layers.hlsli"
#include "environment.hlsli"
#include "shadows.hlsli"
#include "terrain_push.hlsli"
#include "terrain_shadow.hlsli"
#include "terrain_material.hlsli"
#include "terrain_coverage.hlsli"
#include "terrain_road.hlsli"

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
    float2 uv = (IN.worldPos.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    // The mirror sees the same painted lowlands as Main. The overview
    // already averages the fine relief that is unresolved in this pass.
    float4 groundColor = float4(TerrainGroundMaterial(IN.color.rgb, N.y, TerrainPalette(), IN.worldPos.y).rgb, 1.f);
    if (pcT.reliefSettings.z != 0xffffffffu)
        groundColor = textures[NonUniformResourceIndex(pcT.reliefSettings.z & 65535u)].Sample(samplers[2], uv);
    [branch] if ((pcT.reliefSettings.z >> 16u) != 65535u)
    {
        float2 road = TerrainRoad(pcT.reliefSettings.z >> 16u, uv);
        groundColor.rgb = lerp(groundColor.rgb, float3(.127f,.092f,.063f),
                               .83f * (1.f-smoothstep(.34f,.56f,road.x)));
    }
    float3 L = normalize(env.sunDirection.xyz + 1e-9);
    float3 sunE = env.sunColor.rgb * max(env.sunColor.w,0.0) * saturate(dot(N,L));
    // A mirrored hillside must not receive direct sun through the
    // mountain shading it in Main. Only read the resident heightfield.
    if (pcT.hfShadow >= 2 && L.y > 0 && dot(N, L) > 0)
    {
        float ground = pcT.baseY + SunBedHeight01(pcT.atlasSlot, uv, pcT.invAtlasRes) * pcT.range;
        sunE *= TerrainRaymarchShadow(uv, ground, L, length(IN.worldPos - frame.cameraPos));
    }
    if (frame.clouds.cloudUvScale > 0.f && env.sunColor.w > 0.f && dot(N, L) > 0.f)
        sunE *= CloudSunVisibility(IN.worldPos, L, frame.time, frame.clouds);
    float3 fogColor;
    float density;
    float3 sky = EnvSurfaceLighting(IN.worldPos, N, frame, fogColor, density);
    sky = DistantTerrainDiffuse(frame, IN.worldPos, N, sky);
    float3 lit = groundColor.rgb * (sunE / 3.14159265f + sky * groundColor.a);
    // The water already applies haze from the eye to the receiver. Use
    // the oblique near plane (w-z in reversed Z) for the other leg only.
    if (pcT.mainRenderView < MAX_RENDER_VIEWS)
    {
        float4 plane = pcT.renderViews.Get().views[pcT.mainRenderView].m_viewPlanes[5];
        float eye = max(0.f, dot(plane, float4(frame.cameraPos.xyz, 1.f)));
        float hit = max(0.f, dot(plane, float4(IN.worldPos, 1.f)));
        float3 mirrorEye = frame.cameraPos.xyz - 2.f * eye * plane.xyz;
        float leg = length(IN.worldPos - mirrorEye) * (hit / max(eye + hit, 1.e-4f));
        lit = lerp(lit, fogColor, ComputeFogFactorDensity(leg, IN.worldPos.y, env, density));
    }
    return float4(SanitizeHdr(lit), 1);
}
