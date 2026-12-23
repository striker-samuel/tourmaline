// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "terrain_stitch.hlsli"

// Mirror the 48-byte Grounding header, SurfaceLookup and 48-byte Patch
// records. No mesh readback or camera-dependent edits to persistent poses.
// PlacementRoots resolves the poses shared by all views in this flight.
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
    if ((leaf.grid & TERRAIN_ROOT_PAINT) != 0u || row < 17u || (width > 64u && (any(page == 0) || any(page == 128)))) {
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

bool GroundPatchAt(uint64_t table, float3 p, out RootPatch leaf, out uint width)
{
    leaf = (RootPatch)0;
    width = 0;
    if (!table)
        return false;
    width = vk::RawBufferLoad<uint>(table + 8u);
    float4 map = vk::RawBufferLoad<float4>(table + 16u);
    float2 root = (p.xz - map.xy) / map.z;
    if (any(root < 0.f) || any(root >= float(width)))
        return false;
    uint2 block = uint2(root);
    uint64_t entries = table + 48u;
    uint id = vk::RawBufferLoad<uint>(entries + (block.y * width + block.x) * 4u);
    if (id == 0xffffffffu)
        return false;
    if (id & 0x80000000u) {
        uint2 cell = uint2(frac(root) * 8.f);
        id = vk::RawBufferLoad<uint>(entries + ((id & 0x7fffffffu) + cell.y * 8u + cell.x) * 4u);
        if (id == 0xffffffffu)
            return false;
    }
    uint2 base = vk::RawBufferLoad<uint2>(table);
    uint64_t address = (uint64_t(base.y) << 32 | base.x) + id * 48u;
    leaf.region = vk::RawBufferLoad<float4>(address);
    uint4 data = vk::RawBufferLoad<uint4>(address + 16u);
    leaf.samples = uint64_t(data.y) << 32 | data.x;
    leaf.first = data.z;
    leaf.grid = data.w;
    return true;
}

// Shared paint sampling for canopy receivers and surface emitters. Avoid
// reading any page when the query lies outside the selected terrain.
bool GroundPaintAt(uint64_t table, float3 p, out float4 paint, out float h)
{
    paint = 0.f;
    h = 0.f;
    uint width;
    RootPatch leaf;
    if (!GroundPatchAt(table, p, leaf, width))
        return false;
    uint row = leaf.grid & 255u;
    uint step = (leaf.grid >> 8u) & 255u;
    // A root page has step zero and samples the entire resident row.
    // Render it while a detailed tile is streaming, including smaller
    // resident rows on large maps. Clamp before taking the +1 taps.
    if (row < 2u)
        return false;
    bool rootPaint = (leaf.grid & TERRAIN_ROOT_PAINT) != 0u;
    uint first = rootPaint ? 0u : leaf.first;
    uint cells = step && !rootPaint ? 16u : row - 1u;
    float2 local = saturate((p.xz - leaf.region.xy) / leaf.region.z);
    if (rootPaint)
        local = (uint2(leaf.first % 129u, leaf.first / 129u) + local * (16u * step)) / 128.f;
    step = rootPaint ? 1u : max(1u, step);
    local *= float(cells);
    uint2 cell = min(uint2(local), cells - 1u);
    float2 f = local - cell;
    uint i = first + step * (cell.y * row + cell.x);
    uint64_t addr = leaf.samples + 8u * i;
    uint2 a = vk::RawBufferLoad<uint2>(addr);
    uint2 b = vk::RawBufferLoad<uint2>(addr + 8u * step);
    uint2 c = vk::RawBufferLoad<uint2>(addr + 8u * step * row);
    uint2 d = vk::RawBufferLoad<uint2>(addr + 8u * step * (row + 1u));
    float4 weights = float4(1.f-f.x, f.x, 1.f-f.x, f.x) * float4(1.f-f.y, 1.f-f.y, f.y, f.y);
    h = dot(asfloat(uint4(a.x,b.x,c.x,d.x)), weights);
    if (rootPaint || row < 17u) {
        float4 map = vk::RawBufferLoad<float4>(table + 16u);
        float2 elevation = vk::RawBufferLoad<float2>(table + 32u);
        uint slot = vk::RawBufferLoad<uint>(table + 12u);
        h = elevation.x + elevation.y * textures[NonUniformResourceIndex(slot)].SampleLevel(
            samplers[2], (p.xz - map.xy) * map.w, 0).r;
    }
    uint4 channels = uint4(a.y,b.y,c.y,d.y);
    [unroll] for (uint j = 0; j < 4; ++j)
        paint[j] = dot(float4((channels >> (8u*j)) & 255u), weights) / 255.f;
    return true;
}

// The same painted canopy carried by terrain vertices, sampled under a
// shadowed receiver. Ignore geometry well above or below the forest floor.
float GroundCrownCover(uint64_t table, float3 p)
{
    float4 paint;
    float h;
    if (!GroundPaintAt(table, p, paint, h))
        return 0.f;
    return paint.g * smoothstep(-3.f, -.25f, p.y - h) * (1.f-smoothstep(3.f, 11.f, p.y-h));
}

float PlacementGroundY(uint64_t table, float3 p)
{
    uint width;
    RootPatch leaf;
    if (!GroundPatchAt(table, p, leaf, width))
        return p.y;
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
