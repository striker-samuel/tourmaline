// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#include "common.hlsli"
#include "environment.hlsli"
#include "terrain_push.hlsli"
#include "world_palette.hlsli"

struct WaterOut {
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] nointerpolation float3 skyScale : TEXCOORD1;
    [[vk::location(2)]] float4 deep : TEXCOORD2;
    [[vk::location(3)]] float4 shallows : TEXCOORD3;
};

WaterOut mainVS(uint vertex : SV_VertexID, uint block : SV_InstanceID)
{
    // Adjacent blocks compute identical shared corners, even at 40 km.
    const uint2 corners[6] = {uint2(0,0), uint2(1,0), uint2(0,1),
                              uint2(0,1), uint2(1,0), uint2(1,1)};
    uint2 grid = uint2(block % pcT.blocksPerAxis, block / pcT.blocksPerAxis);
    uint cells = pcT.firstVisible;
    float3 weights = float3(1,0,0);
    float2 xz;
    [branch]
    if (cells != 0u)
    {
        uint row = cells + 1u;
        uint2 coord = uint2(vertex % row, vertex / row);
        xz = float2(pcT.originX, pcT.originZ)
            + float2(grid * cells + coord) * (pcT.blockSize / float(cells));
        uint mask = pcT.patches.Get().items[block].samples.Get().data[vertex].y;
        weights = PaletteWeights(float2(mask & 255u, (mask >> 16u) & 255u) / 255.0f);
    }
    else
        xz = float2(pcT.originX, pcT.originZ) + float2(grid + corners[vertex]) * pcT.blockSize;
    WaterOut o;
    o.deep = WorldPaletteSample(pcT.frameUniforms, PALETTE_WATER, weights, float4(0.013,0.093,0.115,1));
    o.shallows = WorldPaletteSample(pcT.frameUniforms, PALETTE_SHALLOWS, weights, float4(0.23,0.22,0.14,1));
    float3 unusedFog;
    o.skyScale = EnvCameraSky(pcT.frameUniforms.Get(), unusedFog);
    o.worldPos = float3(xz.x, pcT.waterLevel, xz.y);
    float4x4 vp = pcT.frameUniforms.Get().viewProj;
    if (pcT.mainRenderView < MAX_RENDER_VIEWS)
        vp = pcT.renderViews.Get().views[pcT.mainRenderView].m_viewProjectionMatrix;
    o.pos = mul(vp, float4(o.worldPos, 1));
    return o;
}
