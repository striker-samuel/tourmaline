// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "vertex_pack.hlsli"

// Shared RGBA8 receiver data for SSR, AO and diffuse SSGI.
struct GbufferOutput
{
    float4 gbuffer : SV_Target0;
    float4 gbuffer2 : SV_Target1;
};

// Octahedral encode (the inverse of vertex_pack.hlsli OctDecodeNormal;
// stored as xy*0.5+0.5 for the RGBA8 unorm target).
float2 OctEncodeNormal(float3 n)
{
    n /= (abs(n.x) + abs(n.y) + abs(n.z));
    float2 e = (n.z >= 0.0f) ? n.xy
        : float2((1.0f - abs(n.y)) * OctSignH(n.x),
                 (1.0f - abs(n.x)) * OctSignH(n.y));
    return e * 0.5f + 0.5f;
}

GbufferOutput EncodeGbuffer(float3 n, float roughness, float metallic,
                            float3 albedo, uint materialId)
{
    GbufferOutput result;
    result.gbuffer = float4(OctEncodeNormal(n), clamp(roughness, 0.04f, 1.0f), saturate(metallic));
    // 255 is the existing unindexed/overflow value, including procedural surfaces.
    result.gbuffer2 = float4(saturate(albedo), float(min(materialId, 255u)) / 255.0f);
    return result;
}
