// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Probe inspection runs on the opaque receiver, regardless of which
// material program drew it. No albedo, direct lighting, fog or sky.
#define SSGI_DIFFUSE_PASS
#include "common.hlsli"
#include "ssr_receiver.hlsli"
#include "ddgi_sample.hlsli"

struct DdgiInspectPush
{
    GPU_PTR_READ(FrameUniforms) frame;
    uint depth, normals;
    uint width, height;
    uint view;
    float gain;
};
GPU_PUSH(DdgiInspectPush, inspect);

float4 mainPS(float4 pos : SV_Position) : SV_Target0
{
    const float PI = 3.14159265359f;
    const int3 pixel = int3(int2(pos.xy), 0);
    const float depth = textures[NonUniformResourceIndex(inspect.depth)].Load(pixel).r;
    if (!(depth > 0.f && depth <= 1.f))
        return float4(0, 0, 0, 1);

    const FrameUniforms frame = inspect.frame.Get();
    const float2 ndc = pos.xy / float2(inspect.width, inspect.height) * 2.f - 1.f;
    const float4 v = mul(frame.invProj, float4(ndc, depth, 1.f));
    const float3 relative = mul((float3x3)frame.invView, v.xyz / max(v.w, 1.e-9f));
    const float3 world = frame.cameraOriginHigh.xyz + (relative + frame.cameraOriginLow.xyz);
    float3 n = SsrOctDecode(textures[NonUniformResourceIndex(inspect.normals)].Load(pixel).xy);
    if (dot(n, relative) > 0.f)
        n = -n;

    const DdgiParams p = frame.ddgiParams.Get();
    const float reference = 1.f / max(frame.exposure, 1.e-6f);
    if (inspect.view == 34u) {
        const DdgiCascadeDebug c = DdgiSampleCascades(p, frame.cameraPos, world, n, n);
        return float4(SanitizeHdr(DdgiCascadeDebugColor(c, saturate(p.strength)) * reference), 1.f);
    }

    DdgiSampleResult live = (DdgiSampleResult)0;
    float weight = 0.f;
    if (inspect.view != 37u) {
        weight = DdgiOuterWeight(p, frame.cameraPos, world);
        if (weight > 0.f)
            live = DdgiSampleIrradiance(p, frame.cameraPos, world, n, n, n, false).diffuse;
        weight *= live.valid;
    }
    DdgiSampleResult page = (DdgiSampleResult)0;
    if (weight < 1.f && p.bakedPageCount != 0u)
        page = DdgiSampleBakedPages(p, world, n, n);
    float3 E = page.valid > 0.f ? lerp(page.irradiance, live.irradiance, weight) : live.irradiance;
    const float coverage = page.valid > 0.f ? 1.f : weight;
    if (inspect.view == 44u) {
        // The probe portion of a matte dielectric. Zero coverage is black.
        const float3 bounce = E * (0.72f * 0.96f / PI) * coverage * saturate(p.strength);
        return float4(SanitizeHdr(bounce * inspect.gain), 1.f);
    }
    const float unit = max(max(frame.env.ground.w, frame.env.sunColor.w / PI), 1.e-4f);
    float3 raw = coverage > 0.f ? E / (PI * unit) : float3(.8f, 0.f, .8f);
    return float4(SanitizeHdr(raw * reference), 1.f);
}
