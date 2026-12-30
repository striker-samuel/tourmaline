// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#ifndef TOUR_VIRTUAL_TEXTURE_HLSLI
#define TOUR_VIRTUAL_TEXTURE_HLSLI

// Mirrors tour::vt::Layout. One 130x130 layer per physical slot, one
// bilinear footprint at explicit LOD 0. No implicit derivatives in fallback.
// Bind a snapshot, its own cleared feedback buffer and the matching array.
float4 SampleVirtualPage(Texture2DArray<float4> pages, SamplerState linearClamp,
                         StructuredBuffer<uint> table, RWStructuredBuffer<uint> feedback,
                         uint2 extent, float2 uv, uint desiredMip)
{
    if (any(extent == 0) || any(extent > 65536) || !all(isfinite(uv)))
        return 0;
    uint first = 0;
    [loop]
    for (uint mip = 0; mip <= 9; ++mip)
    {
        uint2 grid = (extent + 127u) / 128u;
        bool root = all(grid == 1u);
        if (mip >= desiredMip || root)
        {
            float2 position = saturate(uv) * float2(extent);
            uint2 tile = min(uint2(position), extent - 1u) / 128u;
            uint id = first + tile.y * grid.x + tile.x;
            if (mip <= desiredMip)
                InterlockedOr(feedback[id >> 5], 1u << (id & 31u));
            uint layer = table[id];
            if (layer != 0xffffffffu)
            {
                float2 local = (position - float2(tile * 128u) + 1.0) / 130.0;
                return pages.SampleLevel(linearClamp, float3(local, float(layer)), 0);
            }
        }
        if (root)
            break;
        first += grid.x * grid.y;
        extent = max(extent >> 1u, 1u);
    }
    // A valid snapshot always includes the root.
    return 0;
}
#endif
