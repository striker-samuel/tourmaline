// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Shared by GPU Scene (culling, raster and motion), terrain and placement.
// Mirror: Engine/Core/double_float.h.
// high/low encode an absolute double-precision world position as two
// float32 terms. 2x float4 guarantees a simple 32-byte CPU/GPU stride.
// Only xyz carry position. Raster origins reuse high.w for wind time.
// GPU_STRUCT_NAME(DoubleFloat3)
struct DoubleFloat3 {
    float4 high;
    float4 low;
};

// The origin MUST be split with the same CPU helper as the world position.
// Do not first add high+low in world space, or the low component disappears.
// Use the returned float3 for both instance/meshlet culling and rasterization.
// This is an accurate NEAR-VIEW conversion, not general-purpose FP64 math.
float3 DoubleFloatRelative(DoubleFloat3 world, DoubleFloat3 origin) {
    precise float3 hi = world.high.xyz - origin.high.xyz;
    precise float3 lo = world.low.xyz - origin.low.xyz;
    precise float3 relative = hi + lo;
    return relative;
}

// A float world anchor with a separate local offset. Subtract the split
// eye before adding the offset so the vertex never rounds to the world grid.
float3 CameraRelativePoint(float3 anchor, float3 local, float3 eyeHigh, float3 eyeLow) {
    precise float3 hi = anchor - eyeHigh;
    precise float3 lo = local - eyeLow;
    precise float3 relative = hi + lo;
    return relative;
}

// Affine local point -> render-relative position. The 3x3 basis contains
// rotation/scale ONLY; world translation is encoded separately above.
// Keep view/projection matrices in the same render-relative coordinate frame.
float3 DoubleFloatTransformPoint(
    float3 localPoint,
    float3x3 localBasis,
    DoubleFloat3 worldTranslation,
    DoubleFloat3 origin) {
    return mul(localBasis, localPoint)
         + DoubleFloatRelative(worldTranslation, origin);
}
