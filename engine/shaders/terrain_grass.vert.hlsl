// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_GRASS
#include "terrain_grid.hlsli"
#include "world_palette.hlsli"
#include "terrain_material.hlsli"
#include "world_wind.hlsli"
#include "wind_volumes.hlsli"

uint GrassHash(uint v)
{
    v ^= v >> 16;
    v *= 0x7feb352du;
    v ^= v >> 15;
    v *= 0x846ca68bu;
    return v ^ (v >> 16);
}

float Random01(uint v)
{
    return float(GrassHash(v) >> 8u) * (1.0f / 16777216.0f);
}

// One draw, 64 stable tufts per batch. Scatter directly on the selected
// triangle, including stitched edges and the current parent morph. No
// separate collision or height texture lookup can lift roots off the mesh.
VSOut mainVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    uint4 batch = pcT.grass.Get().batches[instance >> 6u];
    TerrainPatch leaf = pcT.patches.Get().items[batch.x];
    uint2 cell = uint2(batch.y & 15u, batch.y >> 4u);
    uint ordinal = batch.z + (instance & 63u);
    uint seed = GrassHash(batch.w + ordinal);
    // A jittered progressive sequence keeps lower densities well spaced.
    float2 jitter = float2(Random01(batch.w), Random01(batch.w + 1u));
    float2 uv = frac(jitter + float(ordinal) * float2(0.754877666f, 0.569840296f)
                     + 0.013f * float2(Random01(seed), Random01(seed + 1u)));
    bool refined = (leaf.grid & TERRAIN_REFINED) != 0u;
    uint2 sub = 0;
    if (refined)
    {
        sub = min(uint2(uv * 16.0f), 15u);
        uv = uv * 16.0f - sub;
    }
    bool upper = uv.x + uv.y > 1.0f;
    if (upper)
        uv = 1.0f - uv;
    TerrainPoint a, b, c;
    [branch] if (refined)
    {
        float2 unused;
        a = SubcellPoint(leaf, cell, sub + (upper ? 1u : 0u), unused);
        b = SubcellPoint(leaf, cell, sub + uint2(!upper, upper), unused);
        c = SubcellPoint(leaf, cell, sub + uint2(upper, !upper), unused);
    }
    else
    {
        a = PatchPoint(leaf, cell + (upper ? 1u : 0u));
        b = PatchPoint(leaf, cell + uint2(!upper, upper));
        c = PatchPoint(leaf, cell + uint2(upper, !upper));
    }
    float3 ab = b.world - a.world;
    float3 ac = c.world - a.world;
    float3 root = a.world + ab * uv.x + ac * uv.y;
    float4 paint = a.paint + (b.paint - a.paint) * uv.x + (c.paint - a.paint) * uv.y;
    float3 normal = cross(ac, ab);
    normal *= rsqrt(max(dot(normal, normal), 1e-10f));
    float heath = saturate(paint.r);
    float marsh = saturate(paint.b);
    float meadow = saturate(1.0f - heath - marsh);
    float3 eye = pcT.frameUniforms.Get().cameraPos.xyz;
    float dist = length(root - eye);
    bool descent = pcT.deformationAddress != 0 && pcT.reliefSettings.y != 0;
    float tuftDist = dist;
    [branch] if (descent)
        tuftDist = length(root.xz - vk::RawBufferLoad<float4>(pcT.deformationAddress).xz);
    float fade = descent ? 1.f - smoothstep(64.f, 118.f, tuftDist)
                         : 1.f - smoothstep(25.f, 44.f, tuftDist);
    float cover = smoothstep(0.70f, 0.92f, normal.y)
                * smoothstep(0.04f, 0.45f, root.y - pcT.waterLevel)
                * (1.0f - smoothstep(640.0f, 930.0f, root.y));
    // Bare streaks break up dry heath. Keep the tuft fixed to the world
    // as the camera moves. Motion reconstruction tracks the root. The
    // sub-blade wind sway shares the terrain motion vector.
    float variation = sin(dot(root.xz, float2(0.51f, 0.37f)))
                    * sin(dot(root.xz, float2(-1.41f, 0.9f)));
    cover *= saturate(0.91f - 0.25f * heath + 0.22f * variation);
    if (descent)
    {
        // Share broad, wind-combed patches with the ground material. Keep
        // individual blades of the same clump close in colour and height.
        variation = MeadowGrowth(root.xz);
        cover = TerrainRunCover(paint.rgb,root.y).x * smoothstep(.60f,.89f,normal.y)
              * smoothstep(.04f,.6f,root.y - pcT.waterLevel) * (.72f + .28f * variation);
    }
    VSOut o = (VSOut)0;
    o.pos = float4(0, 0, -1, 1);
    if (paint.a < 0.5f || fade <= 0.0f || Random01(seed + 4u) >= cover)
        return o;

    uint blade = vertex / 3u;
    uint corner = vertex % 3u;
    uint k = seed + 13u * blade;
    float azimuth = Random01(seed + 2u) * 6.2831853f + blade * 2.399963f;
    float2 lateral = float2(cos(azimuth), sin(azimuth));
    float2 tangent = float2(-lateral.y, lateral.x);
    float3 defaultTint = meadow * float3(0.24f, 0.48f, 0.061f)
                       + heath * float3(0.69f, 0.315f, 0.064f)
                       + marsh * float3(0.053f, 0.285f, 0.121f);
    float4 grass = WorldPaletteSample(pcT.frameUniforms, PALETTE_GRASS, PaletteWeights(paint.rb),
        float4(defaultTint,0.36f * meadow + 0.245f * heath + 0.57f * marsh));
    float height = grass.a * (0.56f + 0.83f * Random01(k + 3u) + 0.17f * variation) * fade;
    if (descent)
        height = grass.a * (.86f + .34f * Random01(k + 3u) + .38f * variation) * fade;
    float width = (0.012f + 0.011f * Random01(k + 7u))
                * (1.0f + 2.7f * smoothstep(4.0f, 32.0f, dist)) * fade;
    if (descent)
        width = height * (.075f + .06f * smoothstep(8.f, 85.f, dist));
    float2 lean = lateral * (0.16f + 0.49f * Random01(k + 8u)) + float2(0.13f, -0.035f);
    bool tip = corner == 2;
    WindFrame wind = pcT.frameUniforms.Get().wind;
    [branch] if (tip && wind.uvScale > 0.f)
    {
        float2 flow = WorldWindVelocity(wind, root.xz);
        flow = WorldWindGust(flow, root.xz, pcT.frameUniforms.Get().time, wind.gust);
        // Keep roots fixed and bound deflection in storms.
        lean += flow * (.054f / (1.f + .055f * length(flow))) - float2(.13f,-.035f);
    }
    [branch] if (tip && pcT.windVolumes != 0)
    {
        float2 wake = LocalWind(pcT.windVolumes, root).xz;
        float bend = vk::RawBufferLoad<float>(pcT.windVolumes + 16u);
        float2 push = wake * bend;
        float flatten = saturate(length(push));
        lean += push / max(1.f, length(push));
        height *= 1.f - .42f * flatten;
    }
    float2 offset = tip ? lean * height : tangent * (corner == 0 ? -width : width);
    offset += lateral * (descent ? .18f : .025f + .051f * Random01(k + 9u)) * fade;
    o.worldPos = root + float3(offset.x, tip ? height : -0.045f, offset.y);
    float4x4 vp = pcT.frameUniforms.Get().viewProj;
    if (pcT.mainRenderView < MAX_RENDER_VIEWS)
        vp = pcT.renderViews.Get().views[pcT.mainRenderView].m_viewProjectionMatrix;
    o.pos = mul(vp, float4(o.worldPos, 1));
    float3 tint = grass.rgb;
    tint *= descent ? .88f + .16f * Random01(seed + 5u) + .25f * variation
                    : .75f + .39f * Random01(k + 5u) + .12f * variation;
    o.color = float4(tint * (tip ? 1.32f : (descent ? .47f : .31f)), 1.0f);
    o.normal = normalize(normal + float3(lateral.x, 0, lateral.y) * (descent ? .24f : .52f));
    o.reliefSlope = 0;
    return o;
}
