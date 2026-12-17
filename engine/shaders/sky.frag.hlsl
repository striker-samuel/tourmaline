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

    // Blend the horizon band toward fog so distant geometry fading to fog
    // meets the dome seamlessly. Uses horizon-band weight, not depth.
    float fogMode = pc.frameUniforms.Get().env.fogEndAndFlags.z;
    if (fogMode > 0.5f)
    {
        float4 fogColor = pc.frameUniforms.Get().env.fogColor;
        float3 fogHdr = IN.fogColor * max(fogColor.w, 0.0f);
        float band = 1.0f - saturate(abs(dir.y) * 4.0f);
        sky = lerp(sky, fogHdr, band * 0.5f);
    }

    OUT.outColor = float4(SanitizeHdr(sky), 1.0f);
    return OUT;
}
