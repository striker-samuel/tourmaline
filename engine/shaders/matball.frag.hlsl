// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// MATERIAL BALL PREVIEW — the FS half (see matball.vert.hlsl for the pass
// contract). One program, two draws, branched on the interpolated flag:
//   flag=0 — the DEFAULT SKY background: the analytic EvaluateSkyColor
//     over the CPU-built corner rays, the fixed default env below
//   flag=1 — the BALL: the material's PBR under that same env —
//     the analytic sun's GGX direct + the sky/ground hemisphere ambient
//     (EvaluateSkyGradient at N and at the fresnel reflection R, blended
//     by SchlickFresnel — a cheap stand-in for the 1-integral prefiltered
//     IBL the runtime chain bakes; honest for a thumbnail's glance read)
//     + the bindless texture slots (packed scalar channels, normals and emission).
// Tonemap in linear space. The sRGB attachment applies the transfer curve.
#define MATBALL_PASS
#include "common.hlsli"
#include "environment.hlsli"
#include "gpu_platform.hlsli"

// Mirrors app::MatBallPush in ThumbnailGenerator.cpp.
struct MatBallPush
{
    float4x4 viewProj;       // 0
    float4 eye;              // 64
    MaterialValues material; // 80
};

GPU_PUSH(MatBallPush, mb);

struct VSOut
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] float3 normal : TEXCOORD1;
    [[vk::location(2)]] float2 uv : TEXCOORD2;
    [[vk::location(3)]] float flag : TEXCOORD3;
};

// THE DEFAULT SKY SETTING (fixed — deliberately not the scene's env: the
// sidecar must look the same for every material, every project): a
// clear midday-ish sky, a warm sun at ~35deg elevation from +X. Values in
// the same linear/HDR units the runtime env block carries.
static const EnvironmentFrameData kDefaultEnv =
{
    /* skyZenith       */ float4(0.20f, 0.42f, 0.85f, 1.0f),
    /* skyHorizon      */ float4(0.62f, 0.74f, 0.90f, 0.9f),
    /* ground          */ float4(0.28f, 0.24f, 0.20f, 1.0f),
    /* sunDirection    */ float4(0.716f, 0.574f, 0.396f, 0.9997f),
    /* sunColor        */ float4(1.0f, 0.95f, 0.88f, 5.0f),
    /* fogColor        */ float4(0.6f, 0.7f, 0.85f, 0.0f),
    /* fogDensityHeight*/ float4(0.0f, 0.0f, 0.0f, 0.0f),
    /* fogEndAndFlags  */ float4(1000.0f, 1.0f, 0.0f, 0.0f) // y=1: sky ON
};

// GGX specular (the standard single-term cut of default_lit_body's
// chain — distribution + Smith geometry + Schlick F).
static float D_GGX(float NdotH, float a)
{
    const float a2 = a * a;
    const float d = NdotH * NdotH * (a2 - 1.0f) + 1.0f;
    return a2 / (3.14159265f * d * d);
}
static float G_Smith(float NdotV, float NdotL, float rough)
{
    const float k = (rough + 1.0f) * (rough + 1.0f) / 8.0f;
    return (NdotV / (NdotV * (1.0f - k) + k))
        * (NdotL / (NdotL * (1.0f - k) + k));
}

// Fixed filmic (Unreal-2-ish ACES approximation — the same family the
// runtime tonemap uses): a self-contained
// display path for the thumbnail bytes.
static float3 TonemapFilmic(float3 x)
{
    const float3 a = x * (2.51f * x + 0.03f);
    const float3 b = x * (2.43f * x + 0.59f) + 0.14f;
    return saturate(a / b);
}
float4 mainPS(VSOut IN) : SV_Target0
{
    if (IN.flag < 0.5f) {
        // ---- The default-sky BACKGROUND ------------------------------
        const float3 dir = normalize(IN.normal); // the CPU-built ray
        return float4(TonemapFilmic(
            EvaluateSkyColor(dir, kDefaultEnv)), 1.0f);
    }

    const MaterialValues m = mb.material;
    float3 N = normalize(IN.normal);
    const float3 V = normalize(mb.eye.xyz - IN.worldPos);
    // Evaluate gradients before any discard, including on the silhouette.
    const float2 dx = ddx(IN.uv);
    const float2 dy = ddy(IN.uv);
    const float3 px = ddx(IN.worldPos);
    const float3 py = ddy(IN.worldPos);
    if (dot(N, V) <= 0.0f)
        discard;

    float4 base = m.diffuse;
    if (m.tex.x >= 0)
        base *= textures[NonUniformResourceIndex((uint)m.tex.x)]
            .SampleGrad(samplers[0], IN.uv, dx, dy);
    if (m.params2.w == 1.0f && base.a < m.params.x)
        discard;
    float3 emissive = m.emissiveFactor.rgb * max(m.params2.z, 0.0f);
    if (m.tex2.x >= 0)
        emissive *= textures[NonUniformResourceIndex((uint)m.tex2.x)]
            .SampleGrad(samplers[0], IN.uv, dx, dy).rgb;
    if (m.params.w == 1.0f)
        return float4(TonemapFilmic(base.rgb + emissive), 1.0f);

    float metal = m.params.y;
    float rough = m.params.z;
    if (m.tex.y >= 0) {
        const float4 mr = textures[NonUniformResourceIndex((uint)m.tex.y)]
            .SampleGrad(samplers[0], IN.uv, dx, dy);
        rough *= MaterialChannelSample(mr, MaterialChannelIndex(m.tex2.w, 4u, 1));
        metal *= MaterialChannelSample(mr, MaterialChannelIndex(m.tex2.w, 6u, 2));
    }
    rough = clamp(rough, 0.045f, 1.0f);
    float ambient = 1.0f;
    if (m.tex.w >= 0) {
        const float4 ao = textures[NonUniformResourceIndex((uint)m.tex.w)]
            .SampleGrad(samplers[0], IN.uv, dx, dy);
        ambient = lerp(1.0f, MaterialChannelSample(ao, MaterialChannelIndex(m.tex2.w, 0u, 0)),
                       saturate(m.params2.x));
    }
    if (m.tex2.y >= 0) {
        const float4 cavity = textures[NonUniformResourceIndex((uint)m.tex2.y)]
            .SampleGrad(samplers[0], IN.uv, dx, dy);
        ambient *= lerp(1.0f, MaterialChannelSample(cavity, MaterialChannelIndex(m.tex2.w, 2u, 0)),
                        m.tex2.z < 0 ? 1.0f : saturate(float(m.tex2.z) * 0.001f));
    }

    // Recover tangent orientation from the primitive UVs. Degenerate
    // triangles near the sphere poles retain the geometric normal.
    const float det = dx.x * dy.y - dx.y * dy.x;
    if (m.tex.z >= 0 && abs(det) > 1e-10f) {
        const float3 du = (px * dy.y - py * dx.y) * sign(det);
        const float3 dv = (py * dx.x - px * dy.x) * sign(det);
        float3 T = du - N * dot(N, du);
        const float tt = dot(T, T);
        if (tt > 1e-18f) {
            T *= rsqrt(tt);
            const float3 B = cross(N, T) * (dot(cross(N,T),dv) < 0.0f ? -1.0f : 1.0f);
            const float2 xy = (textures[NonUniformResourceIndex((uint)m.tex.z)]
                .SampleGrad(samplers[0], IN.uv, dx, dy).xy * 2.0f - 1.0f) * m.params2.y;
            N = normalize(T * xy.x + B * xy.y + N * sqrt(saturate(1.0f - dot(xy, xy))));
        }
    }
    const float3 L = normalize(kDefaultEnv.sunDirection.xyz);
    const float3 H = normalize(V + L);
    const float NdotV = max(dot(N, V), 1e-4f);
    const float NdotL = saturate(dot(N, L));
    const float NdotH = saturate(dot(N, H));

    // Direct sun (GGX).
    const float3 F0 = lerp(float3(0.04f, 0.04f, 0.04f),
        base.rgb, metal);
    const float a = rough * rough;
    const float3 F = F0
        + (1.0f - F0) * pow(1.0f - saturate(dot(V, H)), 5.0f);
    const float3 spec = (D_GGX(NdotH, a) * G_Smith(NdotV, NdotL, rough) * NdotL
        * F * kDefaultEnv.sunColor.rgb * kDefaultEnv.sunColor.w)
        / (4.0f * NdotV * max(NdotL, 1e-4f) + 1e-4f);
    const float3 kd = (1.0f - F) * (1.0f - metal);
    const float3 diffuse = kd * base.rgb * NdotL
        * kDefaultEnv.sunColor.rgb * kDefaultEnv.sunColor.w / 3.14159265f;

    // Ambient: the sky/ground hemisphere (the gradient at N, split by
    // the up-facing ratio) + the fresnel-weighted sky reflection (the
    // gradient at R — the "chrome ball in a default sky" read).
    const float3 ambSky = EvaluateSkyGradient(N, kDefaultEnv);
    const float3 ambDiff = kd * base.rgb * ambSky * 0.5f
        + kd * base.rgb * kDefaultEnv.ground.rgb * 0.3f;
    const float3 R = reflect(-V, N);
    const float3 ambSpec = EvaluateSkyGradient(R, kDefaultEnv)
        * (F0 + (1.0f - F0) * pow(1.0f - NdotV, 5.0f)) * 0.5f;

    const float3 hdr = diffuse + spec + (ambDiff + ambSpec) * ambient + emissive;
    return float4(TonemapFilmic(hdr), 1.0f);
}
