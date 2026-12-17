// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define SKY_PASS
#include "common.hlsli"
#include "environment.hlsli"

struct VSOut
{
    float4 pos : SV_Position;
    float3 worldRay : TEXCOORD0;
    nointerpolation float3 skyScale : TEXCOORD2;
    nointerpolation float3 fogColor : TEXCOORD3;
};

VSOut mainVS(uint id : SV_VertexID)
{
    VSOut o;
    float2 uv = float2(
        (id << 1) & 2,
        id & 2
    );
    o.pos = float4(uv * 2.0f - 1.0f, 0.0f, 1.0f);
    o.skyScale = EnvCameraSky(pc.frameUniforms.Get(), o.fogColor);
    // Reversed Z puts the far plane at zero. Keep the ray in view
    // space until rotation so a distant camera never contributes a large
    // translation to the interpolator. Orthographic rays are parallel.
    float3 viewRay = mul(pc.frameUniforms.Get().invProj, float4(o.pos.xy, 0.0f, 1.0f)).xyz;
    if (pc.frameUniforms.Get().proj[3][3] != 0.0f)
        viewRay = float3(0.0f, 0.0f, -1.0f);
    o.worldRay = mul((float3x3)pc.frameUniforms.Get().invView, viewRay);
    return o;
}
