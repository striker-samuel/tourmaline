// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Interpolate the authored hole mask across triangles at every LOD.
void ClipTerrain(float4 attributes) {
    clip(attributes.a - 0.5f);
}

// Screen-space dissolve dither in 0..1, deterministic per pixel. Shared by
// the depth, gbuffer and lit passes so a fading grass site dissolves the
// same everywhere. Callers discard when the threshold exceeds `fade`.
float GrassDither(float2 screenPos)
{
    uint2 p = uint2(screenPos) & 3u;
    const float bayer[16] = { 0.f,  8.f,  2.f,  10.f, 12.f, 4.f,  14.f, 6.f,
                              3.f,  11.f, 1.f,  9.f,  15.f, 7.f,  13.f, 5.f };
    return (bayer[p.y * 4u + p.x] + 0.5f) / 16.f;
}

// Grass reuses reliefSlope for UV because it has no terrain normal delta.
// Clip the same holes before writing camera depth, materials or lit colour.
float3 ClipGrass(float2 uv, bool depthOnly = false)
{
    if (pcT.firstVisible == 0xffffffffu)
        return 1.f;
    uint rgba = pcT.firstVisible & 65535u;
    uint mask = pcT.firstVisible >> 16;
    // The R8 chain is an exact copy of the low-resolution RGBA alpha
    // mips. Magnified clumps still need their thin stems. Capture gradients
    // before the per-fragment choice and before clipping any lanes.
    [branch] if (mask != 65535u)
    {
        float2 dx = ddx(uv), dy = ddy(uv);
        float lod = textures[NonUniformResourceIndex(mask)].CalculateLevelOfDetailUnclamped(samplers[0], uv);
        [branch] if (lod >= 0.f)
        {
            float alpha = textures[NonUniformResourceIndex(mask)].SampleGrad(samplers[0], uv, dx, dy).r;
            clip(alpha - .38f);
            // The camera prepass also writes albedo for SSR/AO when the
            // G-buffer is active. Fetch it only for surviving fragments.
            if (depthOnly)
                return 1.f;
            return textures[NonUniformResourceIndex(rgba)].SampleGrad(samplers[0], uv, dx, dy).rgb;
        }
        float4 close = textures[NonUniformResourceIndex(rgba)].SampleGrad(samplers[0], uv, dx, dy);
        clip(close.a - .38f);
        return close.rgb;
    }
    float4 plant = textures[NonUniformResourceIndex(rgba)].Sample(samplers[0], uv);
    clip(plant.a - .38f);
    return plant.rgb;
}
