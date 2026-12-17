// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#include "common.hlsli"
#include "terrain_push.hlsli"
#include "terrain_surface.hlsli"
#include "gbuffer_output.hlsli"

GbufferOutput mainPS(VSOut IN)
{
    float2 uv = (IN.worldPos.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    TerrainSurface ground = TerrainGroundSurface(IN, uv);
    return EncodeGbuffer(ground.normal, ground.roughness, 0.0f, ground.albedo, 255u);
}
