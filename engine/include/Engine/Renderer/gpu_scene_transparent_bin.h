// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md: the push ABI and
// CPU oracle for gpu_scene_transparent_bin.cs.hlsl (global depth bucketing of
// admitted transparent sources). Mirrors the shader byte-for-byte.

#include <cmath>
#include <cstddef>
#include <cstdint>

#include <glm/glm.hpp>

namespace tour::gpu_scene {

inline constexpr uint32_t MaxTransparentBuckets = 128; // HLSL GPU_SCENE_MAX_BUCKETS
inline constexpr uint32_t TransparentBucketCount = 64; // depth buckets in use (stage B)
inline constexpr uint32_t TransparentBucketInvalid = 0xFFFFFFFFu;

// HLSL: GpuSceneTransparentBinPush. Five BDA pointers, then the camera origin
// (DoubleFloat3 = 2 x float4), forward/near, far/1-range, the 6 inward frustum
// planes (normal.xyz, d; relative to origin), and the uint4 counts. The push
// constant uses SCALAR (4/8-byte) packing, so mirror it with raw arrays instead
// of alignas(16) vec4/DoubleFloat3 (those would pad origin to 32 and break the
// byte-for-byte ABI).
struct TransparentBinPush {
    uint64_t sources = 0;
    uint64_t instances = 0;
    uint64_t leafMask = 0; // per-leaf-slot visible flag (broad-phase cull)
    uint64_t buckets = 0;
    uint64_t validBlockCounts = 0; // per-block surviving-source count (compaction)
    float originHigh[4] = {};      // @40  camera world position (high split)
    float originLow[4] = {};       // @56  camera world position (low split)
    float camFwdNear[4] = {};      // @72  xyz forward, w = near
    float farInvRange[4] = {};     // @88  x = far, y = 1/(far - near)
    float inwardPlanes[6][4] = {}; // @104 6 x (normal.xyz, d), relative to origin
    uint32_t counts[4] = {};       // @200 x = sourceCount, y = bucketCount
};
static_assert(sizeof(TransparentBinPush) == 216);
static_assert(offsetof(TransparentBinPush, sources) == 0);
static_assert(offsetof(TransparentBinPush, instances) == 8);
static_assert(offsetof(TransparentBinPush, leafMask) == 16);
static_assert(offsetof(TransparentBinPush, buckets) == 24);
static_assert(offsetof(TransparentBinPush, validBlockCounts) == 32);
static_assert(offsetof(TransparentBinPush, originHigh) == 40);
static_assert(offsetof(TransparentBinPush, originLow) == 56);
static_assert(offsetof(TransparentBinPush, camFwdNear) == 72);
static_assert(offsetof(TransparentBinPush, farInvRange) == 88);
static_assert(offsetof(TransparentBinPush, inwardPlanes) == 104);
static_assert(offsetof(TransparentBinPush, counts) == 200);

// CPU oracle for the shader's bucket assignment. Returns TransparentBucketInvalid
// for behind-near / beyond-far / non-finite depth (the shader's fail-open case).
[[nodiscard]] inline uint32_t TransparentDepthBucket(double depth,
                                                     double nearPlane,
                                                     double farPlane,
                                                     uint32_t bucketCount) {
    if (bucketCount == 0 || !std::isfinite(depth) || depth <= nearPlane || depth >= farPlane)
        return TransparentBucketInvalid;
    const double t = (farPlane - depth) / (farPlane - nearPlane); // 0 = far, 1 = near
    return uint32_t(glm::clamp(t * double(bucketCount), 0.0, double(bucketCount - 1)));
}

} // namespace tour::gpu_scene
