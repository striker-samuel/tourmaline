// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#define VOLUMETRIC_PASS
#include "common.hlsli"
#include "gpu_platform.hlsli"

// Mirrors tour::TerrainFogPush. Heights are normalized to the terrain range.
struct CrownAtlas { float heights[255 * 192 * 192]; };
struct TerrainFogPush
{
    uint heightSlot;
    uint samplerIndex;
    uint steps;
    float invWorldSize;
    float2 origin;
    float2 start;
    float cellSize;
    float pitch;
    float2 dir;
    float risePerMetre;
    float reach;
    GPU_PTR_READ(CrownAtlas) crowns;
    float invTileSize;
    float baseY;
    float invRange;
    int2 firstTile;
    uint pad;
    uint slots[32];
};
GPU_PUSH(TerrainFogPush, terrainFog);

float mainPS(float4 position : SV_Position) : SV_Target0
{
    float2 uv = (terrainFog.start - terrainFog.origin + position.xy * terrainFog.cellSize)
                * terrainFog.invWorldSize;
    if (any(uv < 0.0) || any(uv > 1.0))
        return -1.0;

    // Blocking at distance d requires h(uv + d * dir) - slope * d > receiver.y.
    // Bias the finite sample budget toward nearby ridges. Distances depend only
    // on the sun and atlas, so neighbouring cells fetch coherent texels.
    float ceiling = -1.0;
    float2 dir = terrainFog.dir * terrainFog.invWorldSize;
    float stride = min(terrainFog.pitch, terrainFog.reach / terrainFog.steps);
    float extra = terrainFog.reach - stride * terrainFog.steps;
    [loop]
    for (uint i = 1; i <= terrainFog.steps; ++i)
    {
        float u = float(i) / terrainFog.steps;
        float d = stride * i + extra * u * u * u;
        float2 tap = uv + dir * d;
        if (any(tap < 0.0) || any(tap > 1.0))
            break;
        float height = textures[terrainFog.heightSlot].SampleLevel(
            samplers[terrainFog.samplerIndex], tap, 0).r;
        ceiling = max(ceiling, height - d * terrainFog.risePerMetre);
    }
    // A finer near march keeps light gaps between trees. The persistent
    // placement grid stamps one height per jittered cell. Far ridges still
    // use every original heightfield tap. No extra reads in fog integration.
    [branch] if (terrainFog.invTileSize > 0.0f && terrainFog.invRange > 0.0f)
    {
        float2 start = (terrainFog.start + position.xy * terrainFog.cellSize)
                       * terrainFog.invTileSize;
        float strideTrees = rcp(192.0f * terrainFog.invTileSize);
        float2 stepTrees = terrainFog.dir / 192.0f;
        [loop] for (uint j = 0; j < 16; ++j)
        {
            float2 p = start + stepTrees * j;
            int2 tile = int2(floor(p)) - terrainFog.firstTile;
            if (any(uint2(tile) >= 8u))
                break;
            uint cell = uint(tile.y * 8 + tile.x);
            uint slot = (terrainFog.slots[cell >> 1] >> ((cell & 1u) * 16u)) & 65535u;
            if (!slot)
                continue;
            uint2 xy = min(uint2(frac(p) * 192.0f), 191u);
            uint index = (slot - 1u) * (192u * 192u) + xy.y * 192u + xy.x;
            float top = terrainFog.crowns.Get().heights[index];
            ceiling = max(ceiling, (top - terrainFog.baseY) * terrainFog.invRange
                                   - float(j) * strideTrees * terrainFog.risePerMetre);
        }
    }
    return ceiling;
}
