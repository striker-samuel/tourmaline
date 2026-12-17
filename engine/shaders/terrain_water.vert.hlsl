// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#include "common.hlsli"
#include "environment.hlsli"
#include "terrain_push.hlsli"

struct WaterOut {
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] nointerpolation float3 skyScale : TEXCOORD1;
};

WaterOut mainVS(uint vertex : SV_VertexID, uint block : SV_InstanceID)
{
    // Adjacent blocks compute identical shared corners, even at 40 km.
    const uint2 corners[6] = {uint2(0,0), uint2(1,0), uint2(0,1),
                              uint2(0,1), uint2(1,0), uint2(1,1)};
    uint2 grid = uint2(block % pcT.blocksPerAxis, block / pcT.blocksPerAxis);
    float2 xz = float2(pcT.originX, pcT.originZ) + float2(grid + corners[vertex]) * pcT.blockSize;
    WaterOut o;
    float3 unusedFog;
    o.skyScale = EnvCameraSky(pcT.frameUniforms.Get(), unusedFog);
    o.worldPos = float3(xz.x, pcT.waterLevel, xz.y);
    float4x4 vp = pcT.frameUniforms.Get().viewProj;
    if (pcT.mainRenderView < MAX_RENDER_VIEWS)
        vp = pcT.renderViews.Get().views[pcT.mainRenderView].m_viewProjectionMatrix;
    o.pos = mul(vp, float4(o.worldPos, 1));
    return o;
}
