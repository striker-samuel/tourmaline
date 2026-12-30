// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#ifndef TOUR_VEGETATION_WIND
#define TOUR_VEGETATION_WIND
#include "vegetation_bounds.hlsli"

// RGB8 metadata shares the static vertex stream. R is sqrt(height / 48 m),
// G the branch weight and B the ecotope ramp. Alpha remains coverage.
// Use the same positions for indexed and mesh raster, cascades and motion.
// Wind runs in world space with the origin of the corresponding view.
// The two virtual joints rotate about the horizontal axis across the breeze.
float3 WindJoint(float3 arm, float3 axis, float angle) {
    float s, c;
    sincos(angle, s, c);
    return cross(axis, arm) * s + (arm - axis * dot(arm, axis)) * (c - 1.0f);
}

float3 VegetationWind(float3 relative, float3 origin, float time, float2 weights, float scale) {
    const float range2 = dot(relative, relative);
    if (range2 >= 180.0f * 180.0f || weights.x <= 0.0f)
        return relative;

    const float3 world = relative + origin;
    const float height = weights.x * weights.x * 48.0f * scale;
    const float3 breeze = float3(0.8f, 0.0f, 0.6f);
    const float3 axis = float3(0.6f, 0.0f, -0.8f);
    const float phase = time * 1.55f - dot(world.xz, float2(0.119f, 0.071f));
    const float gust = sin(phase) + 0.42f * sin(phase * 2.13f + world.y * 0.14f);
    const float lean = gust * (0.008f / (1.0f + height * 0.027f));
    // Distant vertex path. No joint transforms or independent leaf oscillation.
    float3 offset = breeze * (height * lean);
    if (range2 < 48.0f * 48.0f) {
        const float3 trunk = WindJoint(float3(0, height, 0), axis, lean);
        // Child joint at the bough. Parent motion is inherited before skinning.
        const float arm = min(0.68f, height * 0.42f);
        const float branchAngle = 0.068f * sin(phase * 2.8f + world.y * 1.8f)
                                + 0.029f * sin(time * 9.0f + dot(world, float3(3.2f,2.4f,1.3f)));
        const float3 branch = trunk + WindJoint(float3(0, arm, 0), axis, lean + branchAngle)
                                     - WindJoint(float3(0, arm, 0), axis, lean);
        const float3 skinned = lerp(trunk, branch, weights.y);
        offset = lerp(skinned, offset, smoothstep(25.0f * 25.0f, 48.0f * 48.0f, range2));
    }
    const float limit = VegetationWindLimit * scale;
    offset *= min(1.0f, limit * rsqrt(max(dot(offset, offset), 1e-10f)));
    return relative + offset * (1.0f - smoothstep(115.0f * 115.0f, 180.0f * 180.0f, range2));
}

float2 WindWeights(uint color) {
    return float2(color & 255u, (color >> 8u) & 255u) * (1.0f / 255.0f);
}

float3 WindVertex(float3 relative, DoubleFloat3 origin, float2 weights, float3 up) {
    return VegetationWind(relative, origin.high.xyz + origin.low.xyz,
                          origin.high.w, weights, length(up));
}
#endif
