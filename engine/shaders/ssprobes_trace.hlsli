// SPDX-License-Identifier: MIT
#pragma once
#include "ddgi_trace_shared.hlsli"
#include "dof.hlsli"

float3 SsUnproject(float4x4 invVP, int2 pixel, float2 invExtent, float depth) {
    const float2 ndc = (float2(pixel) + 0.5f) * invExtent * 2.0f - 1.0f;
    const float4 p = mul(invVP, float4(ndc, depth, 1.0f));
    return p.xyz / max(p.w, 1e-9f);
}

// Use the closer depth on either side of the centre pixel. A fixed NDC
// threshold on reversed Z would happily cross a wall several metres away.
float3 SsDerivative(Texture2D depthTex, int2 p, int2 axis, float d, float3 centre,
                    float2 invExtent, float4x4 invVP) {
    // Off-centre samples can touch the image boundary in a small view.
    // Clamp the actual fetches and exclude the missing side from the fit.
    const int2 last = int2(round(rcp(invExtent))) - 1;
    const float lo = depthTex.Load(int3(max(p - axis, 0), 0)).r;
    const float hi = depthTex.Load(int3(min(p + axis, last), 0)).r;
    const float a = any(p - axis < 0) ? 0.0f : lo;
    const float b = any(p + axis > last) ? 0.0f : hi;
    const bool left = abs(a - d) < abs(b - d);
    const float tap = left ? a : b;
    if (DofIsBackgroundOrGarbage(tap) || abs(tap - d) > 0.05f * d)
        return 0.0f;
    const int side = left ? -1 : 1;
    return side * (SsUnproject(invVP, p + side * axis, invExtent, tap) - centre);
}

// Stratify the outward hemisphere in solid angle. Hash the update
// number too, so a four-frame cadence cannot lock onto a single rotation.
float3 SsDirection(float3 n, float2 phase, uint ray, uint count) {
    const float u = (float(ray) + phase.x) / float(count);
    const float phi = 2.0f * DDGI_PI * frac(float(ray) * 0.61803398875f + phase.y);
    const float3 t = normalize(cross(abs(n.y) < 0.99f ? float3(0,1,0) : float3(1,0,0), n));
    return n * u + sqrt(max(0.0f, 1.0f - u * u)) * (t * cos(phi) + cross(n, t) * sin(phi));
}
