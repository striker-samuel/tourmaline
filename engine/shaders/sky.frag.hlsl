// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define SKY_PASS
#include "common.hlsli"
#include "environment.hlsli"

struct PSIn
{
    float4 pos : SV_Position;
    float3 worldRay : TEXCOORD0;
    nointerpolation float3 skyScale : TEXCOORD2;
    nointerpolation float3 fogColor : TEXCOORD3;
};

struct PSOut
{
    float4 outColor : SV_Target0;
};

PSOut mainPS(PSIn IN)
{
    PSOut OUT;

    // Normalize after interpolation to preserve the sun-disc silhouette.
    float3 dir = normalize(IN.worldRay);
    float3 sky = EvaluateSkyColorFromFrame(dir, pc.frameUniforms, IN.skyScale);

    // Blend the horizon band toward the distant atmosphere so geometry
    // fading to fog meets the dome seamlessly. The target is the SAME
    // single-scattering horizon haze the dome computes (AtmosphereHorizonHaze),
    // blended with the authored fog color by sun elevation: the physical
    // haze dominates in daylight (warm, coherent sunrise/sunset) while the
    // authored fog keeps the night/baseline haze the scattering model has no
    // sun to produce. Full weight at the horizon matches the water.
    float fogMode = pc.frameUniforms.Get().env.fogEndAndFlags.z;
    if (fogMode > 0.5f)
    {
        FrameUniforms frame = pc.frameUniforms.Get();
        float4 zenith = frame.env.skyZenith;
        zenith.rgb *= IN.skyScale;
        float3 physicalHaze = AtmosphereHorizonHaze(
            zenith, frame.env.sunDirection, frame.env.sunColor,
            frame.atmosphere, frame.airScale.zw);
        // Match the C++ day/night daylight ramp (smoothstep(-2deg, 8deg,
        // elevation)) so the physical/authored blend tracks the same
        // twilight the fog-color modulation uses.
        float daylight = smoothstep(-0.035f, 0.14f, frame.env.sunDirection.y);
        float3 authoredFog = IN.fogColor * max(frame.env.fogColor.w, 0.0f);
        float3 fogHdr = lerp(authoredFog, physicalHaze, daylight);
        float band = 1.0f - saturate(abs(dir.y) * 4.0f);
        sky = lerp(sky, fogHdr, band);
    }

    OUT.outColor = float4(SanitizeHdr(sky), 1.0f);
    return OUT;
}
