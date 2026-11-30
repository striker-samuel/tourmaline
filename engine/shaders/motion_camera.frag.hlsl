// SPDX-License-Identifier: MIT
// Prototype: camera-only motion from the current 1x reversed-Z depth.
// No production caller yet. Only valid for depth receivers with unchanged
// geometry and valid temporal history; dynamic/unknown receivers must
// subsequently be overwritten by their authoritative geometry velocity.
#define SSR_PASS
#include "common.hlsli"
#include "gpu_platform.hlsli"

// Host ABI (80 bytes, verify with SPIR-V reflection before wiring):
// clipToPrevClip = previousRelativeVP * translate(currentOrigin-previousOrigin)
//                  * inverse(currentRelativeVP).
// Both VP matrices contain their respective frame's jitter and Y flip.
// Form the product on CPU in double, cast only the final matrix to float.
struct MotionCameraPush {
    float4x4 clipToPrevClip;
    uint depthTextureIndex;
    uint width;
    uint height;
    uint historyValid;
};
GPU_PUSH(MotionCameraPush, mc);

float2 mainPS(float4 pos : SV_Position) : SV_Target0 {
    if (mc.historyValid == 0u || mc.width == 0u || mc.height == 0u)
        return float2(0.0f, 0.0f);
    const uint2 px = uint2(pos.xy);
    if (px.x >= mc.width || px.y >= mc.height)
        return float2(0.0f, 0.0f);
    Texture2D depthTex = textures[NonUniformResourceIndex(mc.depthTextureIndex)];
    const float depth = depthTex.Load(int3(int2(px), 0)).r;
    // Clear/background depth is zero in the existing reversed-Z prepass.
    if (!isfinite(depth) || depth <= 0.0f || depth > 1.0f)
        return float2(0.0f, 0.0f);
    const float2 currUV = (float2(px) + 0.5f) / float2(mc.width, mc.height);
    const float4 currClip = float4(currUV * 2.0f - 1.0f, depth, 1.0f);
    const float4 prevClip = mul(mc.clipToPrevClip, currClip);
    if (!all(isfinite(prevClip)) || prevClip.w <= 0.0f)
        return float2(0.0f, 0.0f);
    const float2 motion = prevClip.xy / prevClip.w * 0.5f + 0.5f - currUV;
    // Preserve the geometry motion pass's UV magnitude guard.
    if (!all(isfinite(motion)) || dot(motion, motion) > 1.0f)
        return float2(0.0f, 0.0f);
    return motion;
}
