// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// The layered cards carry an outward crown normal, independent of which
// side of a quad is visible. Both placement passes use that same frame.
float3 PlacementCrownNormal(MaterialValues mat, float3 n, float4 tangent, float2 uv)
{
    if (mat.tex.z < 0)
        return n;
    float3 t = tangent.xyz - dot(tangent.xyz, n) * n;
    float len2 = dot(t, t);
    if (len2 < 1.e-8f)
        return n;
    t *= rsqrt(len2);
    float3 b = cross(n, t) * (tangent.w < 0 ? -1.f : 1.f);
    float2 xy = textures[NonUniformResourceIndex(uint(mat.tex.z))].Sample(samplers[0], uv).xy;
    xy = (xy * 2.f - 1.f) * mat.params2.y;
    float z = sqrt(saturate(1.f - dot(xy, xy)));
    return normalize(t * xy.x + b * xy.y + n * z);
}

// Packed vegetation surface channels are AO, roughness, transmission and
// tint mask. A missing map leaves the branch colour classifier in charge.
float3 PlacementCrownTint(float3 albedo, float habitat, float mask)
{
    float3 copper = float3(1.55f * albedo.g, .57f * albedo.g, .25f * albedo.g);
    float3 cedar = albedo * float3(.46f, .74f, 1.28f) + float3(.02f,.06f,.21f) * albedo.g;
    float3 frost = lerp(cedar, albedo.g * float3(1.1f, 1.42f, 1.55f),
                        smoothstep(.65f, .98f, habitat));
    return lerp(albedo, habitat < 0 ? copper : frost, saturate(abs(habitat) * 2.4f) * mask);
}

float PlacementLeafMask(float3 albedo)
{
    return saturate((albedo.g - albedo.r * .78f) / max(albedo.g, .012f) * 3);
}
