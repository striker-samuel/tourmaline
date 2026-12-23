// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define DOF_PASS
#include "common.hlsli"
#include "dof.hlsli"
#include "gpu_platform.hlsli"

struct PSIn
{
    float4 pos : SV_Position; // full-res pixel coords (depth .Load)
    float2 uv : TEXCOORD0;
};

struct PSOut
{
    float4 outColor : SV_Target0; // R8: only .r survives
};

// Must match Engine/Rendergraph/dof.h DofCocPush (48 bytes).
struct DofCocPush
{
    GPU_PTR_READ(FrameUniforms) frameUniforms;
    uint depthTextureIndex;
    uint pad0;
    float focusDistance;
    float focusRange;
    float maxRadiusPx; // normalization radius for a physical lens
    float invDepthW;
    float invDepthH;
    float cocRadiusAtInfinity;
    uint pad2;
    uint pad3;
};

GPU_PUSH(DofCocPush, cp);

PSOut mainPS(PSIn IN)
{
    PSOut OUT;
    FrameUniforms frame = cp.frameUniforms.Get();
    Texture2D depthTex = textures[NonUniformResourceIndex(cp.depthTextureIndex)];

    int2 px = int2(IN.pos.xy);
    float d = depthTex.Load(int3(px, 0)).r;
    float2 ndcXY = float2((float(px.x) + 0.5f) * cp.invDepthW * 2.0f - 1.0f,
                          (float(px.y) + 0.5f) * cp.invDepthH * 2.0f - 1.0f);
    float dist = DofLensDistance(d, ndcXY, frame.invProj);
    float packed = DofPackCoc(dist, cp.focusDistance, cp.focusRange, cp.cocRadiusAtInfinity, cp.maxRadiusPx);
    OUT.outColor = float4(packed, packed, packed, 1.0f);
    return OUT;
}
