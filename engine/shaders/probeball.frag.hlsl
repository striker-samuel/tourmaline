// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Chrome-ball visualization of the loaded cubemap probes (see
// Rendergraph/probeball.h): a DEDICATED pass whose fragment paints THE
// PROBE'S OWN baked cubemap onto the sphere surface — reflect(-V, N) into
// the bindless TextureCube at LOD 0 (the sharp, non-prefiltered base mip
// of the baked chain: roughness 0 by the cook's roughness = mip/(mips-1)
// convention), scaled by the cubemap panel intensity. No lit-path
// lighting, no fog: the ball reads as the raw capture it visualizes —
// EXCEPT the analytic sun's image: the captures exclude the sun disc by
// design (the lit path's analytic direct owns the sun ON surfaces) and
// this overlay has no lit-path direct term, so without a compensation a
// chrome ball's mirror of the open sky showed a sunless band while the
// direct sky bloomed the disc ("the bloom doesn't match the open sky").
// The FS adds the disc at the reflect direction — the sun's IMAGE in the
// mirror, using the same atmosphere-attenuated solar image as the runtime
// sky (atmosphere.hlsli), read from the frame env through the BDA.
#define PROBEBALL_PASS
#include "common.hlsli"
#include "gpu_platform.hlsli"
#include "atmosphere.hlsli"

// Mirrors smvk::probeball::ProbeBallPush (C++, probeball.h) exactly.
struct ProbeBallPush
{
    float4x4 viewProj; // 0  the rendering view's VP (reversed-Z, Y-flipped)
    float4 eye;         // 64 xyz camera, w night slot (-1 for day only)
    float4 xform;       // 80 xyz ball center, w radius
    float4 probe;       // 96 x cubemap index (float, cast), y mips,
                        //    z intensity, w sampler slot
    GPU_PTR_READ(FrameUniforms) frame; // 112 the env sun fields
};

GPU_PUSH(ProbeBallPush, pb);

struct VSOut
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] float3 normal : TEXCOORD1;
};

float4 mainPS(VSOut IN) : SV_Target0
{
    float3 N = normalize(IN.normal);
    float3 V = normalize(pb.eye.xyz - IN.worldPos);
    float3 R = reflect(-V, N);

    const uint cubemapIdx = uint(pb.probe.x);
    if (cubemapIdx == 0xffffffffu)
        return float4(1.0f, 0.0f, 1.0f, 1.0f); // magenta: no cubemap bound

    SamplerState smp = samplers[NonUniformResourceIndex(uint(pb.probe.w))];
    // LOD 0: the sharp base capture of the GGX chain (roughness 0).
    const float intensity = max(pb.probe.z, 0.0f);
    float3 rgb = SampleTimedCubemap(cubemapIdx, int(pb.eye.w),
        pb.frame.Get().cubemapNightWeight, smp, R, 0.0) * intensity;

    // The same attenuated solar image as the runtime dome, added to the
    // baked capture (which intentionally excludes the direct sun disc).
    const float4 sunDirection = pb.frame.Get().env.sunDirection;
    const float4 sunColor = pb.frame.Get().env.sunColor;
    rgb += AtmosphereSunDisc(R, sunDirection, sunColor,
        pb.frame.Get().atmosphere, pb.frame.Get().airScale.zw) * intensity;
    return float4(rgb, 1.0f);
}
