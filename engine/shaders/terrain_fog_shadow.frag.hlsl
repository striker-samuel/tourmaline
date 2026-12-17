// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#define VOLUMETRIC_PASS
#include "common.hlsli"
#include "gpu_platform.hlsli"

// Mirrors tour::TerrainFogPush. Heights are normalized to the terrain range.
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
    return ceiling;
}
