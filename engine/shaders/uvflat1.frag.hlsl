// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Flat UV (lightmap) fragment: sample lobe 0 of the baked lightmap
// atlas at the unwrapped atlas uv — the "chart layout over baked
// content" view. Same Reinhard + gamma display mapping as the F8 baked
// debug (the editor renders LDR direct). LIGHTMAPS DEPRECATED.
#include "common.hlsli"

struct PSIn
{
    float4 color : COLOR0;
    float2 uv : TEXCOORD0;
    float3 worldPos : TEXCOORD1;
    float3 normal : TEXCOORD2;
    float4 tangent : TANGENT;
    float2 lightmapUv : TEXCOORD3;
    bool isFrontFace : SV_IsFrontFace;
};

struct PSOut
{
    float4 outColor : SV_Target;
};

PSOut mainPS(float4 clipPos : SV_Position, PSIn IN)
{
    PSOut OUT;

    // Lightmap atlas sampling is retired; keep this legacy view empty.
    OUT.outColor = float4(0.0f, 0.0f, 0.0f, 1.0f);
    return OUT;
}
