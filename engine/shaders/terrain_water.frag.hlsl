// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#include "light.hlsli"
#include "common.hlsli"
#include "environment.hlsli"
#include "shadows.hlsli"
#include "terrain_push.hlsli"
#include "terrain_shadow.hlsli"
#include "terrain_grain.hlsli"

struct WaterIn {
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] nointerpolation float3 skyScale : TEXCOORD1;
    [[vk::location(2)]] float4 deep : TEXCOORD2;
    [[vk::location(3)]] float4 shallows : TEXCOORD3;
};

// Ripples animate shading on a fixed plane. By design they emit no
// wave motion vectors. Temporal passes retain the opaque prepass velocity.
// Advect different bands along the wind. Stretch the crests across
// the flow and rotate each lattice to break up parallel wave trains.
float2 Ripple(float2 p, float footprint, float2 wind, float spacing, float speed, float time)
{
    float2 crossWind = float2(-wind.y, wind.x);
    float2 q = float2(dot(p, wind) - time * speed, dot(p, crossWind) * 0.39f);
    float2 gradient = TerrainGrain(q, footprint, spacing, float2(0.8f, 0.6f)).yz;
    return wind * gradient.x + crossWind * (0.39f * gradient.y);
}

[earlydepthstencil]
float4 mainPS(WaterIn input) : SV_Target0
{
    FrameUniforms frame = pcT.frameUniforms.Get();
    EnvironmentFrameData env = frame.env;
    float3 P = input.worldPos;
    float2 p = P.xz;
    float2 uv = (p - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    float ground = pcT.baseY + TerrainHeight01(pcT.atlasSlot, uv) * pcT.range;
    float depth = max(pcT.waterLevel - ground, 0.0f);
    float distanceToEye = length(frame.cameraPos - P);
    float3 V = (frame.cameraPos - P) / max(distanceToEye, 0.0001f);
    float3 L = normalize(env.sunDirection.xyz + 1e-9f);
    float t = frame.time;
    float footprint = max(length(ddx(p)), length(ddy(p)));
    float2 slope = 0.035f * Ripple(p, footprint, float2(0.60, 0.80), 6.1f, 1.65f, t)
                 + 0.055f * Ripple(p, footprint, float2(-0.19, 0.98), 2.6f, 1.12f, t)
                 + 0.059f * Ripple(p, footprint, float2(0.12, 0.99), 1.1f, 0.81f, t)
                 + 0.040f * Ripple(p, footprint, float2(0.87, 0.49), 0.44f, 0.53f, t)
                 + 0.029f * Ripple(p, footprint, float2(-0.68, 0.73), 0.18f, 0.32f, t);
    slope *= input.shallows.a * lerp(0.35f, 1.0f, smoothstep(0, 1.5f, depth));
    float3 N = normalize(float3(slope.x, 1, slope.y));
    float3 R = reflect(-V, N);

    float NoV = saturate(dot(N, V));
    float fresnel = 0.0204f + 0.9796f * pow(1 - NoV, 5);
    float3 reflected = EvaluateSkyGradient(float3(R.x, abs(R.y), R.z), env) * input.skyScale;
    if (pcT.waterReflection != 0xffffffffu) {
        // With an uncropped mirrored camera the flat plane is invariant
        // under reflection. Oblique clipping only changes clip-space Z.
        float2 screen = input.pos.xy * frame.invViewportSize;
        float2 tap = screen + float2(dot(frame.view[0].xz, slope), dot(frame.view[2].xz, slope))
                            * (0.15f * saturate(depth * 0.8f));
        float2 edge = min(tap, 1 - tap);
        float weight = smoothstep(0, 0.025f, min(edge.x, edge.y));
        float4 mirror = textures[NonUniformResourceIndex(pcT.waterReflection)].SampleLevel(
            samplers[2], saturate(tap), 0);
        // Transparent black in uncovered texels. Linear filtering returns premultiplied RGB.
        reflected = reflected * (1 - weight * saturate(mirror.a)) + weight * mirror.rgb;
    }

    float3 up = float3(0, 1, 0);
    float visibility = TerrainSunVisibility(P, up, L, input.pos.xy);
    if (pcT.hfShadow >= 2 && L.y > 0 && visibility > 0)
        visibility = min(visibility, TerrainRaymarchShadow(uv, pcT.waterLevel, L, distanceToEye));
    float3 sun = env.sunColor.rgb * max(env.sunColor.w, 0) * visibility;
    float3 fogHdr;
    float fogDensity;
    float3 indirect = EnvSurfaceLighting(P, up, frame, fogHdr, fogDensity);
    // Approximate the bed and its optical path using the terrain atlas.
    // Avoid reading the Main color/depth attachments during their write.
    float path = depth / max(0.65f, sqrt(0.4375f + 0.5625f * NoV * NoV));
    float3 transmission = exp(-path * input.deep.a * float3(0.95f, 0.49f, 0.32f));
    float3 body = lerp(input.deep.rgb, input.shallows.rgb, transmission) *
                  (indirect + sun * (saturate(dot(L, N)) / 3.14159265f));
    float3 glint = sun * (1.1f * pow(saturate(dot(R, L)), 2350.0f) * saturate(8 * L.y));
    float3 color = lerp(body, reflected + glint, fresnel);
    float fog = ComputeFogFactorDensity(distanceToEye, P.y, env, fogDensity);
    return float4(SanitizeHdr(lerp(color, fogHdr, fog)), 1);
}
