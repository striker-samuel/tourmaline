// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "foliage_atlas.hlsli"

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
float3 ClipGrass(float2 uv, float2 pixel, float coverage, bool depthOnly = false)
{
    if (pcT.firstVisible == 0xffffffffu)
    {
        ClipScatter(pixel, coverage);
        return 1.f;
    }
    uint rgba = pcT.firstVisible & 65535u;
    uint mask = pcT.firstVisible >> 16;
    Texture2D plants = textures[NonUniformResourceIndex(rgba)];
    uint width, height;
    plants.GetDimensions(width, height);
    // The woodland sheet is 4 x 4. Both the alpine and folded sheets
    // are 2 x 2. A compact R8 copy shares the original sheet's layout.
    float grid = width > 1024u ? 4.f : 2.f;
    float4 gradients = float4(ddx(uv), ddy(uv));
    // The R8 chain is an exact copy of the low-resolution RGBA alpha
    // mips. Magnified clumps still need their thin stems. Capture gradients
    // before the per-fragment choice, the atlas guard and the dissolve.
    float lod = -1.f;
    [branch] if (mask != 65535u)
        lod = textures[NonUniformResourceIndex(mask)].CalculateLevelOfDetailUnclamped(samplers[0], uv);
    BoundFoliageAtlas(grid.xx, float(width) / grid, .25f, uv, gradients);
    ClipScatter(pixel, coverage);
    [branch] if (lod >= 0.f)
    {
        float alpha = textures[NonUniformResourceIndex(mask)]
            .SampleGrad(samplers[0], uv, gradients.xy, gradients.zw).r;
        clip(alpha - .38f);
        if (depthOnly)
            return 1.f;
        return plants.SampleGrad(samplers[0], uv, gradients.xy, gradients.zw).rgb;
    }
    float4 plant = plants.SampleGrad(samplers[0], uv, gradients.xy, gradients.zw);
    clip(plant.a - .38f);
    return plant.rgb;
}
