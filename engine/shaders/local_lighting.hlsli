// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "common.hlsli"

// Shared incident light, before receiver-specific BRDF and shadowing.
bool SamplePunctualLight(ForwardPlusLight pl, float3 worldPos, float3 N,
    float translucency, float time, out float3 Lp, out float facing, out float3 radiance)
{
    Lp = 0.f;
    facing = 0.f;
    radiance = 0.f;
    // Cheapest reject first: squared distance vs squared range.
    // No sqrt / division until the light survives this test.
    float3 toLight = pl.position - worldPos;
    float dist2 = dot(toLight, toLight);
    if (pl.range > 0.0f && dist2 > pl.range * pl.range)
        return false;
    float dist = sqrt(dist2);
    Lp = toLight / max(dist, 1e-6f);

    // Regular materials still reject rear-facing lights immediately.
    facing = dot(N, Lp);
    float NdotLp = max(facing, 0.0f);
    if (NdotLp <= 0.0f && translucency <= 0.0f)
        return false;

    // Angular falloff for spots.
    float angular = 1.0f;
    float2 spotUV = float2(0.5f, 0.5f);
    if (pl.type == 1)
    {
        float3 axis = normalize(pl.direction);
        float cosA = dot(-Lp, axis);
        float cosInner = cos(pl.innerAngle);
        float cosOuter = cos(pl.outerAngle);
        if (cosA < cosOuter)
            return false;
        angular = smoothstep(cosOuter, cosInner, cosA);
        // Cone UV for the cookie / spatial light functions (same
        // projection as the spot-shadow tiles). LAZY: only the cookie
        // and the spatial band function (type 3) consume it — the
        // projection basis (normalize/cross/tan/divide) is per-pixel
        // per-light ALU the plain cone falloff never needs, so compute
        // it only when a consumer actually exists.
        if (pl.cookieIndex >= 0 || pl.functionType == 3)
            spotUV = SpotConeUV(axis, -Lp, pl.outerAngle);
    }

    // Frostbite-style windowed falloff, candela convention:
    // radiance = color * intensity * window / (4 * PI * r^2).
    float window_ = 1.0f;
    if (pl.range > 0.0f)
    {
        float x = dist / max(pl.range, 1e-6f);
        window_ = pow(saturate(1.0f - x * x * x * x), 2.0f);
    }
    float atten = window_ / max(12.56637061436f * dist * dist, 1e-2f);
    float3 plColor = pl.color.rgb * pl.intensity;

    // Light cookie (spot): gobo texture projected through the
    // cone; modulates the light color (diffuse + specular).
    if (pl.type == 1 && pl.cookieIndex >= 0)
    {
        uint cookieIdx = NonUniformResourceIndex((uint) pl.cookieIndex);
        plColor *= textures[cookieIdx].Sample(samplers[0], spotUV).rgb;
    }

    // Light function: procedural per-light intensity curve
    // (flicker / pulse / cone bands).
    if (pl.functionType > 0)
    {
        plColor *= EvaluateLightFunction(
            pl.functionType, pl.functionSpeed, pl.functionScale,
            g_time(time), spotUV, pl.type == 1);
    }

    radiance = plColor * (atten * angular);
    return true;
}

// All receivers share the lit mesh 8x8 visibility lists. Terrain and
// placements pass all channels. Mesh clay uses the authored receiver mask.
float3 LocalDiffuseIrradiance(FrameUniforms frame, GPU_PTR(ForwardPlusLightBuffer) lights,
    uint lightCount, uint2 pix, float3 worldPos, float3 normal, float transmission, uint receiverMask)
{
    float3 irradiance = 0.f;
    if (lightCount == 0u || frame.dsEnabled == 0u || frame.dsTileCountX == 0u ||
        pix.x >= (uint)frame.viewportSize.x || pix.y >= (uint)frame.viewportSize.y)
        return irradiance;

    uint tile = (pix.y >> 3u) * frame.dsTileCountX + (pix.x >> 3u);
    uint first = frame.dsTileState.Get().states[tile * 4u];
    uint count = min(frame.dsTileState.Get().states[tile * 4u + 1u],
                     (uint)DS_MAX_LIGHTS_PER_TILE);
    if (first >= (uint)DS_MAX_LIST_UINTS)
        return irradiance;
    count = min(count, (uint)DS_MAX_LIST_UINTS - first);
    uint localIdx = (pix.x & 7u) + (pix.y & 7u) * 8u;
    for (uint i = 0u; i < count; ++i)
    {
        uint entry = frame.dsLightList.Get().entries[first + i];
        uint li = entry & ((1u << DS_LIGHT_IDX_BITS) - 1u);
        if (li >= min(lightCount, (uint)MAX_FP_LIGHTS))
            continue;
        ForwardPlusLight pl = lights.Get().lights[li];
        if ((pl.layerMask & receiverMask) == 0u)
            continue;
        uint slot = entry >> DS_LIGHT_IDX_BITS;
        float visibility = 1.f;
        if (slot != DS_SLOT_ALL_LIT)
            visibility = DsLoadVisibility(frame.dsVisibility, slot, localIdx);
        if (visibility <= 0.f)
            continue;

        float3 L, radiance;
        float facing;
        if (SamplePunctualLight(pl, worldPos, normal, transmission, frame.time, L, facing, radiance))
        {
            float wrapped = saturate((facing + .35f) / 1.35f);
            irradiance += radiance * (visibility * lerp(saturate(facing), wrapped, transmission));
        }
    }
    return irradiance;
}
