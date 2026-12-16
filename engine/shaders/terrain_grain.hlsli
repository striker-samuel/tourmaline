// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Value and analytic local gradient of cubic noise. Reduce the amplitude
// before each band becomes smaller than a few pixels in the projected image.
float3 TerrainGrain(float2 xz, float footprint, float spacing, float2 axis)
{
    float fade = 1.0f - smoothstep(0.18f, 0.6f, footprint / spacing);
    float2 other = float2(-axis.y, axis.x);
    float2 p = float2(dot(xz, axis), dot(xz, other)) / spacing;
    uint2 cell = asuint(int2(floor(p)));
    uint h = cell.x * 1597334677u + cell.y * 3812015801u;
    uint4 bits = h + uint4(0u, 1597334677u, 3812015801u, 1114383182u);
    bits = (bits ^ (bits >> 16)) * 2246822519u;
    bits = (bits ^ (bits >> 13)) * 3266489917u;
    float4 a = float4(bits >> 8) * (1.0f / 16777216.0f) - 0.5f;
    float2 f = frac(p);
    float2 w = f * f * (3.0f - 2.0f * f);
    float2 r = lerp(a.xz, a.yw, w.x);
    float2 grad = float2(lerp(a.y - a.x, a.w - a.z, w.y), r.y - r.x);
    grad *= 6.0f * f * (1.0f - f);
    return fade * float3(lerp(r.x, r.y, w.y), axis * grad.x + other * grad.y);
}
