// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#include "common.hlsli"
#include "terrain_push.hlsli"
#include "terrain_coverage.hlsli"

// The same VS and interpolated hole mask as Main, without any lighting.
void mainPS([[vk::location(2)]] float2 detail : TEXCOORD2, [[vk::location(3)]] float4 color : COLOR1) {
    if (pcT.surfaceMode == 1u && color.a < 1.5f)
        ClipGrass(detail, true);
    else
        ClipTerrain(color);
}
