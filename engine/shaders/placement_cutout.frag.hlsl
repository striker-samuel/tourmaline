// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "common.hlsli"
#include "placement_canopy.hlsli"

void mainPS(float4 pos : SV_Position, [[vk::location(0)]] float3 color : COLOR0,
            [[vk::location(1)]] float2 uv : TEXCOORD0,
            [[vk::location(5)]] float3 cardOffset : TEXCOORD3,
            [[vk::location(9)]] float2 alternateB : TEXCOORD8,
            [[vk::location(10)]] float2 alternateC : TEXCOORD9,
            [[vk::location(11)]] nointerpolation float4 split : TEXCOORD10) {
    MaterialValues mat = pc.bMats.Get().mats[pc.materialId];
    if (mat.tex.x >= 0) {
        CrownSampling sampling;
        uv = CrownSelect(uv, alternateB, alternateC, split, pos.xy, mat.tex.x, sampling.gradients);
        sampling.bias = CrownMipBias(uv, color, cardOffset);
        float a = SampleCrown(textures[NonUniformResourceIndex(uint(mat.tex.x))], uv, sampling).a;
        if (!PlacementCrownCovered(mat, a, uv, color, pos, cardOffset))
            discard;
    }
}
