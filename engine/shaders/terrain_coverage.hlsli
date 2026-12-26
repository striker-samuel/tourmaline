// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Interpolate the authored hole mask across triangles at every LOD.
void ClipTerrain(float4 attributes) {
    clip(attributes.a - 0.5f);
}

// One deterministic threshold per pixel, shared by depth, G-buffer and
// color. Interleaved gradient noise avoids the 16 simultaneous steps of
// a 4x4 Bayer tile. No frame number, so stationary plants do not flicker.
void ClipScatter(float2 pixel, float coverage)
{
    if (coverage < 1.f) {
        float noise = frac(52.982f * frac(dot(floor(pixel), float2(.06711056f, .00583715f))));
        if (noise >= coverage)
            discard;
    }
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
