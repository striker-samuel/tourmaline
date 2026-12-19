// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "common.hlsli"

float2 mainPS(float4 pos : SV_Position,
              [[vk::location(12)]] float4 prevClip : TEXCOORD11) : SV_Target0 {
    // Invalid history (including a cleared field) must overwrite any camera seed.
    if (prevClip.w <= 0.0f) return 0.0f;
    float2 motion = (prevClip.xy / prevClip.w) * 0.5f + 0.5f - pos.xy * pc.frameUniforms.Get().invViewportSize;
    return dot(motion, motion) <= 1.0f ? motion : 0.0f;
}
