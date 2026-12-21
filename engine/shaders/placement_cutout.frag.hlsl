// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "common.hlsli"

// Keep leaf silhouettes identical in the prepass and directional cascades.
void mainPS([[vk::location(1)]] float2 uv : TEXCOORD0) {
    MaterialValues mat = pc.bMats.Get().mats[pc.materialId];
    if (mat.tex.x >= 0) {
        float a = textures[NonUniformResourceIndex(uint(mat.tex.x))].Sample(samplers[0], uv).a;
        if (a * mat.diffuse.a < mat.params.x)
            discard;
    }
}
