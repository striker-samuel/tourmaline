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

// TerrainTracks::Directory contains the signed window origin, bump height,
// snow line and 256 byte offsets. Missing or out-of-window pages are flat.
// This is the count in this flight's published window, independent of
// the number of page uploads or the number of stamps in the world.
bool TerrainTracksMapped(uint64_t table)
{
    return vk::RawBufferLoad<uint>(table + 1040u) != 0u;
}

// Decode one signed centimetre without requiring 8-bit storage features.
float TerrainTrackDepth(uint64_t table, int2 texel)
{
    uint2 page = uint2(texel >> 7) & 15u;
    uint offset = vk::RawBufferLoad<uint>(table + 16u + (page.y * 16u + page.x) * 4u);
    [branch] if (!offset)
        return 0;
    uint2 xy = uint2(texel) & 127u;
    uint word = vk::RawBufferLoad<uint>(table + offset + xy.y * 128u + (xy.x & ~3u));
    return float(int(word << (24u - (xy.x & 3u) * 8u)) >> 24) * .01f;
}

// Depth plus interpolated centered differences for shading. Fade within
// the window before toroidal addressing wraps to an unrelated page.
float3 TerrainTrackSample(uint64_t table, float2 xz, bool shade = false)
{
    [branch] if (!TerrainTracksMapped(table))
        return 0;
    float2 center = (float2(vk::RawBufferLoad<int2>(table)) + 8.0f) * 16.0f;
    float2 delta = abs(xz - center);
    float edge = max(delta.x, delta.y);
    [branch] if (edge >= 112.0f)
        return 0;
    float2 p = xz * 8.0f - .5f;
    int2 cell = int2(floor(p));
    float2 t = frac(p);
    float a = TerrainTrackDepth(table, cell);
    float b = TerrainTrackDepth(table, cell + int2(1,0));
    float c = TerrainTrackDepth(table, cell + int2(0,1));
    float d = TerrainTrackDepth(table, cell + int2(1,1));
    float lo = lerp(a,b,t.x), hi = lerp(c,d,t.x);
    float2 slope = 0.f;
    [branch] if (shade && any(float4(a,b,c,d) != 0.f))
    {
        // The derivative of bilinear height alone jumps every 12.5 cm.
        // Interpolate the gradients across the same four samples instead.
        float left = lerp(TerrainTrackDepth(table,cell+int2(-1,0)),
                          TerrainTrackDepth(table,cell+int2(-1,1)),t.y);
        float right = lerp(TerrainTrackDepth(table,cell+int2(2,0)),
                           TerrainTrackDepth(table,cell+int2(2,1)),t.y);
        float back = lerp(TerrainTrackDepth(table,cell+int2(0,-1)),
                          TerrainTrackDepth(table,cell+int2(1,-1)),t.x);
        float front = lerp(TerrainTrackDepth(table,cell+int2(0,2)),
                           TerrainTrackDepth(table,cell+int2(1,2)),t.x);
        slope = 4.f * float2(lerp(lerp(b,d,t.y)-left,right-lerp(a,c,t.y),t.x),
                             lerp(hi-back,front-lo,t.y));
    }
    return (1.0f - smoothstep(90.0f,112.0f,edge)) * float3(lerp(lo,hi,t.y), slope);
}
