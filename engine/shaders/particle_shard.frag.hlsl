// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TONEMAP_PASS
#include "common.hlsli"
#include "gpu_platform.hlsli"

struct FracturePush {
    uint2 mesh;
    uint imageIndex;
    float seconds;
    float2 extent;
    float impulse;
    float opacity;
};
GPU_PUSH(FracturePush, pc);
float4 mainPS(float2 uv : TEXCOORD0) : SV_Target0 {
    // At rest every destination pixel maps to its own texel. The capture
    // and destination have matching encodings, including for sRGB.
    int2 pixel = int2(clamp(uv * pc.extent, 0, pc.extent - 1));
    float3 rgb = textures[NonUniformResourceIndex(pc.imageIndex)].Load(int3(pixel, 0)).rgb;
    return float4(rgb * pc.opacity, pc.opacity);
}
