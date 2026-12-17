// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "terrain_coverage.hlsli"

// The same VS and interpolated hole mask as Main, without any lighting.
void mainPS([[vk::location(3)]] float4 color : COLOR1) {
    ClipTerrain(color);
}
