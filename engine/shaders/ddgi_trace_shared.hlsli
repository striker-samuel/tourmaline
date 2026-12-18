// SPDX-License-Identifier: MIT
#pragma once
#include "common.hlsli"
#include "ddgi_common.hlsli"

// Compact diffuse proxy shared by both ray-query paths. The coarsest
// resident mip approximates each material without per-hit UV fetches.
// Factor-only assets keep their original response. In particular, a white
// metallic factor on a mapped material is a multiplier, not a pure metal.
void RayHitMaterial(RayMaterial mat, out float3 baseColor, out float metallic) {
    baseColor = max(mat.albedoEmissive.rgb, 0.0f);
    metallic = mat.pbr.x;
    const uint base = uint(mat.pbr.z);
    const uint mr = uint(mat.pbr.w);
    if (base != 0u)
        baseColor *= textures[NonUniformResourceIndex(base - 1u)]
                         .SampleLevel(samplers[0], float2(0.5f, 0.5f), 16.0f).rgb;
    if ((mr >> 2u) != 0u) {
        const float4 sampleMR = textures[NonUniformResourceIndex((mr >> 2u) - 1u)]
                                    .SampleLevel(samplers[0], float2(0.5f, 0.5f), 16.0f);
        metallic *= MaterialChannelSample(sampleMR, int(mr & 3u));
    }
    metallic = saturate(metallic);
}

float3 DdgiSkyRadiance(FrameUniforms frame, float3 direction) {
    // Miss: evaluate the environment radiance in this direction. Sky up,
    // ground down, scaled by the UNGATED sky scale (ground.w =
    // iblIntensity = skyIntensity), never skyZenith.w (the specular sky
    // intensity) AND never fogEndAndFlags.w: that flag is the
    // diffuse-IBL-isolation gate, and it is 0 while DDGI owns the
    // ambient (IblWanted() is false) — folding it in would zero the
    // field this tracer is supposed to produce. EvaluateSpecularEnv
    // makes the same call (ungated ground.w). The DDGI field REPLACES
    // the gated analytic ambient, so it must capture the sky itself.
    const float ibl = max(frame.env.ground.w, 0.0f);
    const float exponent = max(frame.env.skyHorizon.w, 0.001f);
    const float up = saturate(direction.y);
    const float dn = saturate(-direction.y);
    const float3 skyPart =
        lerp(frame.env.skyHorizon.rgb, frame.env.skyZenith.rgb, pow(up, exponent));
    const float3 gndPart =
        lerp(frame.env.skyHorizon.rgb, frame.env.ground.rgb, saturate(dn * 1.5f));
    const float3 hemi = lerp(gndPart, skyPart, saturate(direction.y * 0.5f + 0.5f));
    return max(0, hemi * ibl);
}

DdgiRay DdgiEmptyRay(float3 direction, float maxDistance) {
    DdgiRay result;
    result.direction = direction;
    result.distance = maxDistance;
    result.radiance = 0;
    result.flags = 0;
    return result;
}

// Ungated hemispherical sky irradiance for a surface normal (the analytic
// sky the DDGI field is computed against). Mirrors EvaluateIrradiance but
// WITHOUT the fogEndAndFlags.w diffuse-IBL-isolation gate, which is 0 while
// DDGI owns the ambient.
float3 DdgiSkyIrradiance(float3 N, FrameUniforms frame) {
    const float ibl = max(frame.env.ground.w, 0.0f);
    const float exponent = max(frame.env.skyHorizon.w, 0.01f);
    const float up = saturate(N.y);
    const float dn = saturate(-N.y);
    const float3 skyPart =
        lerp(frame.env.skyHorizon.rgb, frame.env.skyZenith.rgb, pow(up, exponent));
    const float3 gndPart =
        lerp(frame.env.skyHorizon.rgb, frame.env.ground.rgb, saturate(dn * 1.5f));
    const float3 hemi = lerp(gndPart, skyPart, saturate(N.y * 0.5f + 0.5f));
    return max(0, hemi * ibl);
}
