// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#include "common.hlsli"
#include "terrain_push.hlsli"
#include "terrain_coverage.hlsli"

// Match the coverage used by TerrainGroundSurface in Main and the G-buffer.
void mainPS(float4 pos : SV_Position, [[vk::location(3)]] float4 color : COLOR1) {
    if (pcT.surfaceMode == 1u)
        ClipGrass(color, pos.xy);
    else
        ClipTerrain(color);
}
