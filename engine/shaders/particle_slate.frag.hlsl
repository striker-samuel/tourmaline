// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "gpu_platform.hlsli"
struct SlatePush { float2 extent; uint tick; uint variant; };
GPU_PUSH(SlatePush, slate);

// Particle Lab calibration plate. A live, asymmetric display makes stale
// captures, double encoding and flipped UVs visible without a loaded map.
float4 mainPS(float4 pos : SV_Position) : SV_Target0 {
    float2 uv = pos.xy / slate.extent;
    float2 grid = uv * float2(8, 5);
    uint2 cell = (uint2)grid;
    uint index = cell.y * 8 + cell.x;
    float3 base = (cell.x + cell.y + slate.variant) % 2 ?
        float3(.028,.102,.164) : float3(.135,.30,.425);
    float2 p = frac(grid) - .5;
    float2 q = abs(float2(abs(p.x) - .119,p.y));
    // Seven segments, two digits per tile.
    static const uint masks[10] = {63,6,91,79,102,109,125,7,127,111};
    uint digit = p.x < 0 ? index/10 : index%10;
    uint bit = q.x > .061 && q.y > .023 && q.y < .147 ?
        (abs(p.x)<.119 ? (p.y<0 ? 32:16) : (p.y<0 ? 2:4)) :
        (q.y < .018 ? 64 : abs(q.y-.16)<.018 ? (p.y<0 ? 1:8) : 0);
    if(q.x < .1 && (masks[digit]&bit)) base = float3(.74,.87,.96);
    float x = float(slate.tick % 120)/120 + .0625;
    if(abs(uv.x-frac(x)) < .018) base = float3(.97,.33,.06);
    return float4(base,1);
}
