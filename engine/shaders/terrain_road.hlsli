// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// The RG8 image starts with a little-endian page table packed linearly.
// Zero misses skip the second fetch. Real pages contain normalised lateral
// distance (0.5 at the verge) and wheel-track strength. See island_roads.py.
float2 TerrainRoad(uint atlas, float2 uv)
{
    const float2 clear = float2(1.f, 0.f);
    [branch] if (atlas == 65535u || any(uv < 0.f) || any(uv >= 1.f))
        return clear;
    float2 pos = uv * 625.f;
    uint2 page = uint2(pos);
    uint key = page.y * 625u + page.x;
    uint2 bytes = uint2(textures[NonUniformResourceIndex(atlas)]
        .Load(int3(key & 2047u, key >> 11u, 0)).rg * 255.f + .5f);
    uint slot = bytes.x | (bytes.y << 8u);
    [branch] if (slot == 0u)
        return clear;
    uint w, h;
    textures[NonUniformResourceIndex(atlas)].GetDimensions(w, h);
    // Centres of the first/last interior texels lie at 1.5 and 62.5.
    // The guard pixels on either side match the neighbouring page.
    float2 tc = float2(slot & 31u, slot >> 5u) * 64.f + 1.f + frac(pos) * 62.f;
    return textures[NonUniformResourceIndex(atlas)].SampleLevel(samplers[2], tc / float2(w, h), 0).rg;
}
