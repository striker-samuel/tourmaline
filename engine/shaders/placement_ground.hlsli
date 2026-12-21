// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "terrain_stitch.hlsli"

// Mirror the 40-byte Grounding header, SurfaceLookup and 48-byte Patch
// records. No mesh readback or camera-dependent edits to persistent poses.
// Cull, depth, shadow, mirror and lit draws all query the same flight.
struct RootPatch {
    float4 region;
    uint64_t samples;
    uint first;
    uint grid;
};

float RootVertexY(RootPatch leaf, uint2 v, uint64_t table, uint width)
{
    uint row = leaf.grid & 255u;
    uint step = (leaf.grid >> 8u) & 255u;
    uint2 coord = step ? v * step : v;
    uint index = leaf.first + coord.y * row + coord.x;
    uint2 page = coord + uint2(leaf.first % row, leaf.first / row);
    // Large maps economize on stored root samples. Match PatchPoint's
    // atlas displacement at those roots and at shared page boundaries.
    if (row < 17u || (width > 64u && (any(page == 0) || any(page == 128)))) {
        float4 map = vk::RawBufferLoad<float4>(table + 16u);
        float2 elevation = vk::RawBufferLoad<float2>(table + 32u);
        uint slot = vk::RawBufferLoad<uint>(table + 12u);
        float2 xz = leaf.region.xy + float2(v) * (leaf.region.z / 16.f);
        float raw = textures[NonUniformResourceIndex(slot)].SampleLevel(samplers[2],
            (xz - map.xy) * map.w, 0).r;
        return elevation.x + raw * elevation.y;
    }
    float y = vk::RawBufferLoad<float>(leaf.samples + 8u * index);
    if (leaf.region.w > 0 && all(v > 0u) && all(v < 16u) && any(v & 1u)) {
        int delta = (int(v.x & 1u) - int(v.y & 1u) * int(row)) * int(step);
        float a = vk::RawBufferLoad<float>(leaf.samples + 8u * uint(int(index) - delta));
        float b = vk::RawBufferLoad<float>(leaf.samples + 8u * uint(int(index) + delta));
        y = lerp(y, (a + b) * .5f, leaf.region.w);
    }
    return y;
}

// The shared edge collapses odd vertices towards the lower even vertex.
// At a seam the covering triangle can therefore come from the next cell.
bool RootBarycentrics(float2 p, uint2 a, uint2 b, uint2 c, out float2 uv)
{
    float2 u = float2(b) - a, v = float2(c) - a, d = p - a;
    float det = u.x * v.y - u.y * v.x;
    uv = float2(d.x * v.y - d.y * v.x, d.y * u.x - d.x * u.y) / max(1.f, det);
    return det > 0 && all(uv >= 0.f) && uv.x + uv.y <= 1.f;
}

float PlacementGroundY(uint64_t table, float3 p)
{
    if (!table)
        return p.y;
    uint width = vk::RawBufferLoad<uint>(table + 8u);
    float4 map = vk::RawBufferLoad<float4>(table + 16u);
    float2 root = (p.xz - map.xy) / map.z;
    if (any(root < 0.f) || any(root >= float(width)))
        return p.y;
    uint2 block = uint2(root);
    uint64_t entries = table + 40u;
    uint id = vk::RawBufferLoad<uint>(entries + (block.y * width + block.x) * 4u);
    if (id == 0xffffffffu)
        return p.y;
    if (id & 0x80000000u) {
        uint2 cell = uint2(frac(root) * 8.f);
        id = vk::RawBufferLoad<uint>(entries + ((id & 0x7fffffffu) + cell.y * 8u + cell.x) * 4u);
        if (id == 0xffffffffu)
            return p.y;
    }
    uint2 base = vk::RawBufferLoad<uint2>(table);
    uint64_t address = (uint64_t(base.y) << 32 | base.x) + id * 48u;
    RootPatch leaf;
    leaf.region = vk::RawBufferLoad<float4>(address);
    uint4 data = vk::RawBufferLoad<uint4>(address + 16u);
    leaf.samples = uint64_t(data.y) << 32 | data.x;
    leaf.first = data.z;
    leaf.grid = data.w;
    float2 local = clamp((p.xz - leaf.region.xy) * (16.f / leaf.region.z), 0.f, 16.f);
    uint2 cell = min(uint2(local), 15u);
    float2 f = local - cell;
    // Match the index buffer's (0,1)-(1,0) diagonal. Four-way bilinear
    // interpolation can float metres above the triangle on a steep slope.
    bool upper = f.x + f.y > 1.f;
    float2 uv = upper ? 1.f - f : f;
    uint2 i = cell + uint(upper);
    uint2 j = cell + uint2(!upper, upper);
    uint2 k = cell + uint2(upper, !upper);
    uint edges = leaf.grid >> 16u;
    bool atX = (cell.x == 0 && (edges & 1u)) || (cell.x == 15 && (edges & 2u));
    bool atY = (cell.y == 0 && (edges & 4u)) || (cell.y == 15 && (edges & 8u));
    [branch] if (atX || atY) {
        uint2 extent = min(uint2(atY, atX), 15u - cell);
        [loop] for (uint n = 0; n < (extent.x + 1u) * (extent.y + 1u); ++n) {
            uint2 q = cell + uint2(n % (extent.x + 1u), n / (extent.x + 1u));
            uint2 x = TerrainStitch(q + uint2(1, 0), edges);
            uint2 y = TerrainStitch(q + uint2(0, 1), edges);
            float2 weights;
            uint2 o = TerrainStitch(q, edges);
            if (RootBarycentrics(local, o, x, y, weights)) {
                i = o; j = x; k = y; uv = weights;
                break;
            }
            o = TerrainStitch(q + 1u, edges);
            if (RootBarycentrics(local, o, y, x, weights)) {
                i = o; j = y; k = x; uv = weights;
                break;
            }
        }
    }
    float a = RootVertexY(leaf, i, table, width);
    float b = RootVertexY(leaf, j, table, width);
    float c = RootVertexY(leaf, k, table, width);
    return a + uv.x * (b - a) + uv.y * (c - a);
}
