// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define DS_PASS
#include "common.hlsli"

struct TileReport { uint words[131072]; };
struct Footprint { uint bits[4096]; };
struct OverlayPush {
    GPU_PTR_READ(TileReport) report;
    GPU_PTR_READ(Footprint) baseline;
    uint renderSize;
    uint outputSize;
    uint flags;
    uint ceiling;
};
GPU_PUSH(OverlayPush, pc);

bool affected(uint i) { return (pc.report.Get().words[i] & 0x01000000u) != 0; }

float4 mainPS(float4 pos : SV_Position) : SV_Target0
{
    uint2 size = uint2(pc.renderSize & 65535, pc.renderSize >> 16);
    uint2 output = uint2(pc.outputSize & 65535, pc.outputSize >> 16);
    uint2 pix = min(uint2(pos.xy * float2(size) / float2(output)), size - 1);
    uint2 local = pix & 7;
    uint2 t = pix >> 3;
    uint2 grid = (size + 7) >> 3;
    uint i = t.y * grid.x + t.x;
    uint word = pc.report.Get().words[i];
    uint count = (word >> 16) & 255;
    bool inside = (word & 0x01000000u) != 0;
    bool over = (pc.flags & 1u) != 0;
    bool contour = (pc.flags & 2u) != 0;
    bool compare = (pc.flags & 4u) != 0;
    bool glyph = (pc.flags & 8u) != 0;
    float3 heat = DsCountHeat(count, pc.ceiling);
    float4 color = float4(heat, over ? (count ? 0.60 : 0.12) : 1.0);
    if (glyph && count != 0 && DsCountGlyph(count, local))
        color = float4(1,1,1,0.93);
    if (count > pc.ceiling && local.x + local.y < 3)
        color = float4(1,0,1,1);
    if (compare) {
        bool was = (pc.baseline.Get().bits[i / 32] & (1u << (i % 32))) != 0;
        if (was || inside) {
            // Color and shape both identify the change. Repeat on each 8-pixel tile.
            bool x = local.x >= 1 && local.x <= 5;
            bool y = local.y >= 1 && local.y <= 5;
            bool mark;
            float3 ink;
            if (inside && was) {
                mark = x && (local.y == 2 || local.y == 4);
                ink = float3(0.10,0.45,0.86);
            } else if (inside) {
                mark = (x && local.y == 3) || (y && local.x == 3);
                ink = float3(0.04,0.68,0.26);
            } else {
                mark = x && local.y == 3;
                ink = float3(0.95,0.19,0.03);
            }
            color = mark ? float4(1,1,1,1) : float4(ink, over ? 0.73 : 1);
        }
    } else if (contour && inside) {
        bool edge = false;
        if (local.x == 0) edge |= !affected(i - min(1u,t.x)) || t.x == 0;
        if (local.y == 0) edge |= !affected(i - (t.y ? grid.x : 0)) || t.y == 0;
        if (local.x == 7 || pix.x+1 == size.x)
            edge |= !affected(i + (t.x+1 < grid.x ? 1 : 0)) || t.x+1 == grid.x;
        if (local.y == 7 || pix.y+1 == size.y)
            edge |= !affected(i + (t.y+1 < grid.y ? grid.x : 0)) || t.y+1 == grid.y;
        if (edge) color = float4(1,0.89,0.17,1);
    }
    return color;
}
