// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "common.hlsli"

// The bake stores positions only. Keep the actual solid silhouette and
// show its facets even when the source material is a cutout atlas.
// Layer bits match WorldRenderer::kRayGround / kRayLower / kRayUpper.
float4 mainPS(float4 pixel : SV_Position,
              [[vk::location(2)]] float3 world : TEXCOORD1,
              [[vk::location(7)]] nointerpolation uint material : TEXCOORD5) : SV_Target
{
    float3 face = cross(ddx(world), ddy(world));
    float3 n = face * rsqrt(max(dot(face, face), 1e-20f));
    float3 a = abs(n);
    float2 uv = (a.y > max(a.x, a.z) ? world.xz : (a.x > a.z ? world.zy : world.xy)) * 0.25f;
    float2 dx = ddx(uv);
    float2 dy = ddy(uv);
    // A single screen-door mask for all hull faces reveals the context
    // through closed volumes without sorting or accumulating opacity.
    uint layer = pc.pad_pc & 255u;
    if (layer != 1u && (pc.pad_pc >> 8u) < 255u)
    {
        float noise = frac(52.982f * frac(dot(floor(pixel.xy), float2(.06711056f, .00583715f))));
        if (noise >= float(pc.pad_pc >> 8u) / 255.f)
            discard;
    }
    float3 tint = layer == 1u ? float3(0.24f, 0.26f, 0.29f) :
                  layer == 2u ? float3(0.95f, 0.38f, 0.06f) : float3(0.15f, 0.73f, 0.32f);
    if (material != 0xffffffffu)
    {
        MaterialValues mat = pc.bMats.Get().mats[material];
        float3 base = mat.diffuse.rgb;
        if (mat.tex.x >= 0)
            base *= textures[NonUniformResourceIndex(uint(mat.tex.x))].SampleGrad(samplers[0], uv, dx, dy).rgb;
        tint = lerp(tint, base, 0.55f);
    }
    float light = 0.25f + 0.75f * abs(dot(n, float3(0.36f, 0.8f, -0.48f)));
    return float4(SanitizeHdr(tint * light / max(pc.frameUniforms.Get().exposure, 1e-6f)), 1.0f);
}
