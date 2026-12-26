// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "common.hlsli"

// Random-id debug view (combo/env only — ViewMode::RandomId): flat-colors
// every procedural placement instance by its per-instance stable random id
// (stableLow, the low 32 bits of the scatter's StableID). Lets the scatter's
// deterministic per-instance identity read directly — patterns, repeats and
// override correlation are visible as color structure. The regular scene
// renders Lit under this view (default.vert carries no placement id, so this
// FS only ever pairs with placement_instanced.vert, which forwards
// (prototypeId, stableLow) at location 12).
//
// Pre-scaled by 1/exposure like the other flat debug readouts (hdr * exposure
// -> ACES would crush a raw 0..1 color). No fog, no lighting.

struct PSIn
{
    [[vk::location(12)]] nointerpolation uint2 placementId : TEXCOORD11;
};

struct PSOut
{
    float4 outColor : SV_Target;
};

// Integer avalanche hash -> 24-bit RGB. Deterministic, flat (per-instance),
// and decorrelated enough that neighbouring ids read as distinct hues.
uint3 RandomIdColor(uint x)
{
    x ^= x >> 16u;
    x *= 0x45d9f3bu;
    x ^= x >> 16u;
    x *= 0x45d9f3bu;
    x ^= x >> 16u;
    return uint3(x & 0xffu, (x >> 8u) & 0xffu, (x >> 16u) & 0xffu);
}

PSOut mainPS(float4 clipPos : SV_Position, PSIn IN)
{
    PSOut OUT;

    float3 color = float3(RandomIdColor(IN.placementId.y)) * (1.0f / 255.0f);

    FrameUniforms frame = pc.frameUniforms.Get();
    color /= max(frame.exposure, 1e-6f);

    OUT.outColor = float4(SanitizeHdr(color), 1.0f);
    return OUT;
}
