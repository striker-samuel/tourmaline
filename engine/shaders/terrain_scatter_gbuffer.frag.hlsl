// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#include "common.hlsli"
#include "terrain_push.hlsli"
#include "terrain_surface.hlsli"
#include "gbuffer_output.hlsli"

GbufferOutput mainPS(VSOut IN)
{
    TerrainSurface ground = TerrainScatterSurface(IN);
    return EncodeGbuffer(ground.normal, ground.roughness, 0.0f, ground.albedo, 255u);
}
