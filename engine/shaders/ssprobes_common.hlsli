// SPDX-License-Identifier: MIT
#pragma once
#include "ddgi_common.hlsli"

// Irradiance alpha stores a finite, exactly representable octahedral code.
// Zero marks background. Only the filtered primary layer negates the code
// when a paired surface is published. Position alpha holds primary age or
// secondary reprojection confidence, and is -1 for either empty layer.
float SsPackNormal(float3 n) {
    const uint2 oct = uint2(round(saturate(DdgiOctEncode(n)) * 255.0f));
    return float(1u + oct.x + (oct.y << 8u));
}

float3 SsUnpackNormal(float code) {
    const uint oct = uint(max(1.0f, code)) - 1u;
    return DdgiOctDecode(float2(oct & 255u, oct >> 8u) / 255.0f);
}

// World size of one vertical grid step on a camera-facing plane.
float SsFootprint(float clipW, float projY, float rows) {
    return max(0.01f, 2.0f * clipW / max(abs(projY) * rows, 0.001f));
}

// Quadratic B-spline at the previous, current and next grid centres.
// Both the weight and its derivative vanish at the support boundary.
float3 SsSpline(float f) {
    return float3(0.5f * (1.0f - f) * (1.0f - f),
                  0.5f + f * (1.0f - f), 0.5f * f * f);
}
