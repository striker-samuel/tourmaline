// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#include "common.hlsli"
#include "terrain_push.hlsli"
#include "terrain_surface.hlsli"
#include "terrain_receiver.hlsli"
#include "gbuffer_output.hlsli"

GbufferOutput mainPS(VSOut IN)
{
    float2 uv = (IN.worldPos.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    // Take derivatives before any divergent receiver LOD or coverage test.
    float3 dx = ddx(IN.worldPos), dy = ddy(IN.worldPos);
    float weight = 0.f;
    float3 overview = 0.f;
    [branch] if (pcT.reliefSettings.z != 0xffffffffu)
    {
        FrameUniforms frame = pcT.frameUniforms.Get();
        float h = IN.worldPos.y;
        weight = TerrainOverviewWeight(length(IN.worldPos - frame.cameraPos.xyz), h,
                                       pcT.waterLevel, frame.snowLine, frame.clouds.rain);
        [branch] if (weight > 0.f)
        {
            weight *= TerrainRiverWeight(RiverClearance(uv, h));
            overview = textures[NonUniformResourceIndex(pcT.reliefSettings.z & 65535u)]
                .SampleGrad(samplers[2], uv, dx.xz * pcT.invWorldSize, dy.xz * pcT.invWorldSize).rgb;
        }
    }

    // Skip the second full evaluation on distant dry ground. Blend normals
    // before oct encoding and use the same hole mask on both paths.
    float3 n = normalize(IN.normal);
    const float dryRoughness = .8f;
    [branch] if (weight >= 1.f)
    {
        ClipTerrain(IN.color);
        return EncodeGbuffer(n, dryRoughness, 0.f, overview, 255u);
    }
    TerrainSurface ground = TerrainGroundSurface(IN, uv, dx, dy);
    if (weight > 0.f)
    {
        ground.normal = normalize(lerp(ground.normal, n, weight));
        ground.roughness = lerp(ground.roughness, dryRoughness, weight);
        ground.albedo = lerp(ground.albedo, overview, weight);
    }
    return EncodeGbuffer(ground.normal, ground.roughness, 0.0f, ground.albedo, 255u);
}
