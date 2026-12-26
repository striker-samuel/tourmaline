// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// The last eight bytes of the terrain Grounding header hold a stationary
// RG8 atlas of overhead and side projections. Filter over stand boundaries.
// Density comes from the current terrain paint, including live edits.
float2 StandCrownArea(uint64_t table, float2 xz, float2 fallback)
{
    if (!table)
        return fallback;
    uint2 atlas = vk::RawBufferLoad<uint2>(table + 40u);
    if (atlas.x == 0xffffffffu)
        return fallback;
    float4 map = vk::RawBufferLoad<float4>(table + 16u);
    float2 uv = (xz - map.xy) * map.w;
    return textures[NonUniformResourceIndex(atlas.x)].SampleLevel(samplers[2], uv, 0).rg * asfloat(atlas.y);
}

// Near-field diffuse transmission from sunlit crowns. Only the cascade
// test contributes here. Receiver contact, cloud and terrain shadow tests
// don't imply overhead foliage. The sky bounds the response at dusk.
float CanopyShadowWeight(float cover, float crownShadow, float distanceToEye)
{
    // A shadow at a woodland margin may come from an adjacent crown.
    // Once the shadow map confirms shade, a sparse receiver still sees
    // scattered light. Retain the original dense and bare limits.
    float dense = smoothstep(.02f, .42f, cover);
    float margin = .50f * smoothstep(.012f, .085f, cover);
    return lerp(dense, 1.f, margin) * crownShadow
         * (1.f - smoothstep(256.f, 512.f, distanceToEye));
}

float3 CanopyScatter(float3 beam, float3 L, float3 normal, float3 sky)
{
    float incident = saturate(1.65f * L.y) * saturate(.72f + .48f * dot(normal, L));
    float3 scatter = beam * (incident * .318309886f) * float3(.14f, .154f, .122f);
    return min(scatter, dot(sky, float3(.3f, .6f, .1f)) * 10.f);
}
