// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "common.hlsli"

// Ecotope palette debug view (combo/env only — ViewMode::Ecotopes): flat-
// colors every procedural placement instance (terrain/baked vegetation) by
// its prototype/species index — the canopy "ecotope palette", 0..7. The
// regular scene renders Lit under this view (default.vert carries no
// placement id, so this FS only ever pairs with placement_instanced.vert,
// which forwards (prototypeId, stableLow) at location 12).
//
// Pre-scaled by 1/exposure like the other flat debug readouts (the output
// travels through hdr * exposure -> ACES and a raw 0..1 color would crush
// to black under physical-units exposure). No fog, no lighting.

struct PSIn
{
    [[vk::location(12)]] nointerpolation uint2 placementId : TEXCOORD11;
};

struct PSOut
{
    float4 outColor : SV_Target;
};

PSOut mainPS(float4 clipPos : SV_Position, PSIn IN)
{
    PSOut OUT;

    // Fixed 8-entry palette, one distinct color per prototype/species
    // (kept visually separated so adjacent species read at a glance).
    static const float3 kEcotopePalette[8] = {
        float3(0.90f, 0.20f, 0.20f), // 0 red
        float3(0.20f, 0.85f, 0.25f), // 1 green
        float3(0.25f, 0.45f, 1.00f), // 2 blue
        float3(1.00f, 0.90f, 0.15f), // 3 yellow
        float3(1.00f, 0.50f, 0.10f), // 4 orange
        float3(0.70f, 0.25f, 0.90f), // 5 purple
        float3(0.10f, 0.85f, 0.85f), // 6 cyan
        float3(0.95f, 0.95f, 0.95f), // 7 white
    };

    float3 color = kEcotopePalette[IN.placementId.x & 7u];

    FrameUniforms frame = pc.frameUniforms.Get();
    color /= max(frame.exposure, 1e-6f);

    OUT.outColor = float4(SanitizeHdr(color), 1.0f);
    return OUT;
}
