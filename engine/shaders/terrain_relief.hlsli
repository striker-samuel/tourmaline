// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Linear RGBA8: normal XY, height (white at the top), pigment.
// Signed UV axes match the positive U and V derivatives in terrain_relief.h.
float4 ReliefSample(uint slot, float2 uv, float lod)
{
    return textures[NonUniformResourceIndex(slot)].SampleLevel(samplers[0], uv, lod);
}

// Trace from the top of the relief to the first height crossing. A texture
// footprint computed before clipping keeps the mip fixed along a ray.
float4 ReliefTrace(uint slot, float2 uv, float lod, float2 ray, float amount)
{
    [branch] if (amount <= 0.0f)
        return ReliefSample(slot, uv, lod);

    // Centre the height interval about the ground plane. Fade ray length
    // instead of dissolving between two shifted copies of the texture.
    ray *= amount;
    uv += 0.5f * ray;
    float4 hit = ReliefSample(slot, uv, lod);
    float gap = 1.0f - hit.b;
    [loop] for (int i = 1; i <= 8; ++i)
    {
        float depth = i * 0.125f;
        float4 next = ReliefSample(slot, uv - depth * ray, lod);
        float remaining = 1.0f - depth - next.b;
        if (remaining <= 0.0f)
        {
            float t = saturate(gap / max(gap - remaining, 1e-5f));
            return ReliefSample(slot, uv - (depth + (t - 1.0f) * 0.125f) * ray, lod);
        }
        gap = remaining;
    }
    return ReliefSample(slot, uv - ray, lod);
}

void ReliefLayer(inout float4 detail, float weight, uint material, float3 axisU, float3 axisV,
                 float3 world, float footprint, float3 slope, float parallax)
{
    [branch] if (weight > 0.001f)
    {
        // Repeat width and relief range in metres, mirrored by terrain_relief.h.
        const float4 period = float4(2.8f, 3.2f, 2.4f, 5.6f);
        const float4 height = float4(0.036f, 0.075f, 0.047f, 0.16f);
        float scale = rcp(period[material]);
        float lod = max(0.0f, log2(max(footprint * 512.0f * scale, 1e-5f)));
        float2 uv = frac(float2(dot(world, axisU), dot(world, axisV)) * scale);
        float2 ray = float2(dot(slope, axisU), dot(slope, axisV)) * (height[material] * scale);
        float4 t = ReliefTrace(pcT.reliefSlots[material], uv, lod, ray,
                               parallax * (1.0f - smoothstep(0.5f, 2.8f, lod)));
        float2 xy = t.rg * 2.0f - 1.0f;
        // Blend surface gradients so all projections conserve the base normal.
        float3 gradient = (axisU * xy.x + axisV * xy.y) * rsqrt(max(0.12f, 1.0f - dot(xy, xy)));
        detail += weight * float4(gradient, t.a - 0.5f);
    }
}

void ApplyTerrainRelief(inout TerrainSurface surface, float3 world, float2 paint, float footprint,
                        float elevation)
{
    float3 eye = pcT.frameUniforms.Get().cameraPos.xyz - world;
    float distance2 = dot(eye, eye);
    [branch] if (pcT.reliefSettings.x == 0u || distance2 >= 120.0f * 120.0f || footprint >= 0.35f)
        return;

    float dist = sqrt(max(distance2, 1e-6f));
    float3 N = surface.normal;
    float3 V = eye / dist;
    float facing = dot(N, V);
    float fade = (1.0f - smoothstep(48.0f, 120.0f, dist)) *
                 (1.0f - smoothstep(0.08f, 0.35f, footprint));
    float parallax = pcT.reliefSettings.x >= 2u ?
        (1.0f - smoothstep(6.0f, 18.0f, dist)) * smoothstep(0.08f, 0.32f, facing) : 0.0f;
    float3 slope = (V - facing * N) / max(0.26f, facing);
    float rock = pcT.ecotopes == 2u ? TerrainVolcanicRock(N.y, elevation)
                                     : saturate((1.0f - N.y) * 3.2f);
    float2 mask = pcT.ecotopes != 0u ? saturate(paint) : float2(saturate(paint.x), 0);
    float3 soil = PaletteWeights(mask) * (1.0f - rock);
    const float3 X = float3(1,0,0), Y = float3(0,1,0), Z = float3(0,0,1);
    float4 detail = 0;
    [unroll] for (uint i = 0; i < 3; ++i)
        ReliefLayer(detail, soil[i], i, X, Z, world, footprint, slope, parallax);
    // Triplanar basalt avoids vertical streaks on steep caldera walls.
    float3 w = N * N;
    w *= w;
    w *= rock / (w.x + w.y + w.z);
    ReliefLayer(detail, w.y, 3u, X, Z, world, footprint, slope, parallax);
    ReliefLayer(detail, w.x, 3u, Z, Y, world, footprint, slope, parallax);
    ReliefLayer(detail, w.z, 3u, X, Y, world, footprint, slope, parallax);
    // Keep green wetland paint visible through an earthy layer of silt.
    // The effect fades with the relief to retain the authored distant colour.
    float silt = soil.z * fade;
    surface.albedo *= lerp(1.0f.xxx, float3(1.07f, 0.59f, 0.77f), silt);
    detail.xyz *= lerp(0.74f, 0.46f, soil.z);
    detail *= fade;
    surface.normal = normalize(N + detail.xyz - N * dot(detail.xyz, N));
    surface.albedo *= 1.0f + 1.28f * detail.a;
    surface.roughness = clamp(surface.roughness - 0.18f * detail.a, 0.04f, 1.0f);
}
