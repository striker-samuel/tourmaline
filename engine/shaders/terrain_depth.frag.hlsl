// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#include "common.hlsli"
#include "terrain_push.hlsli"
#include "terrain_coverage.hlsli"

// The same VS and interpolated hole mask as Main, without any lighting.
void mainPS(float4 pos : SV_Position,
            [[vk::location(2)]] float2 detail : TEXCOORD2,
            [[vk::location(3)]] float4 color : COLOR1,
            [[vk::location(4)]] float2 crownArea : TEXCOORD3) {
    // Dither dissolve (matches TerrainGroundSurface): the depth pass must
    // discard the same pixels as the gbuffer/lit passes so a fading site's
    // depth and colour disappear together.
    if (pcT.surfaceMode == 1u && color.a < 1.5f)
        ClipGrass(detail, pos.xy, crownArea.x, true);
    else
    {
        if (pcT.surfaceMode == 1u)
            ClipScatter(pos.xy, crownArea.x);
        ClipTerrain(color);
    }
}
