// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Matches SurfaceBumps::At(worldXZ / 4). The same firm bed drives CPU
// contacts and GPU terrain. Snow depth is applied on top of that bed.
float TerrainBumpHash(uint key)
{
    key = (key ^ (key >> 16)) * 0x7feb352du;
    key = (key ^ (key >> 15)) * 0x846ca68bu;
    return float(key >> 8) * (1.0f / 16777216.0f);
}

float3 TerrainBumps(float2 xz, float amplitude)
{
    const float2 u = float2(.8f, .6f), v = float2(-.6f, .8f);
    const float pitch = 4.0f * 1.15f;
    float2 p = float2(dot(xz, u), dot(xz, v)) / pitch;
    uint2 cell = uint2(int2(floor(p)));
    float2 f = frac(p), w = f * f * (3.0f - 2.0f * f);
    float2 slope = (6.0f / pitch) * f * (1.0f - f);
    const uint dx = 0x9e3779b9u, dz = 0x85ebca6bu;
    uint key = cell.x * dx + cell.y * dz + 137u;
    float a = TerrainBumpHash(key), b = TerrainBumpHash(key + dx);
    float c = TerrainBumpHash(key + dz), d = TerrainBumpHash(key + dx + dz);
    float lo = lerp(a,b,w.x), hi = lerp(c,d,w.x);
    return amplitude * float3(lerp(lo,hi,w.y),
        u * slope.x * lerp(b-a,d-c,w.y) + v * slope.y * (hi-lo));
}

// Layout matches CompressionViews::BindTerrain. Fetch just the field under
// this vertex. Samples are at texel centres and depths are positive down.
float3 TerrainCompression(uint64_t table, float2 xz)
{
    uint count = vk::RawBufferLoad<uint>(table + 16u);
    for (uint i = 0; i < count; ++i)
    {
        uint64_t row = table + (i + 1u) * 32u;
        uint4 data = vk::RawBufferLoad<uint4>(row);
        float2 uv = (xz - asfloat(data.xy)) / asfloat(data.z);
        if (any(uv < 0.0f) || any(uv >= 1.0f))
            continue;
        uint side = data.w;
        float2 xy = clamp(uv * float(side) - .5f, 0.0f, float(side - 1u));
        uint2 ij = min(uint2(xy), side - 2u);
        float2 t = xy - float2(ij);
        uint64_t p = vk::RawBufferLoad<uint64_t>(row + 16u, 8u) + 4u * (ij.y * side + ij.x);
        float a = vk::RawBufferLoad<float>(p), b = vk::RawBufferLoad<float>(p + 4u);
        float c = vk::RawBufferLoad<float>(p + side * 4u);
        float d = vk::RawBufferLoad<float>(p + side * 4u + 4u);
        float lo = lerp(a,b,t.x), hi = lerp(c,d,t.x);
        return float3(lerp(lo,hi,t.y),
            float2(lerp(b-a,d-c,t.y),hi-lo) * (float(side) / asfloat(data.z)));
    }
    return 0;
}
