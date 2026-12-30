// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "terrain_snow.hlsli"
#include "terrain_grain.hlsli"
#include "foliage_atlas.hlsli"

// Low-frequency blue bounce on the overhang, whiter exposed shoulders.
// The local offset stays attached to the load as the tree sways.
float3 PlacementSnowPigment(inout float3 n, float3 offset, bool footing)
{
    // Irregular crust breaks up the vertical return under the smooth
    // top. Attenuate the short ridges before they approach pixel size.
    float2 uv = offset.xz + float2(.51f,-.79f)*offset.y;
    float footprint = max(length(ddx(uv)),length(ddy(uv)));
    float3 rim = TerrainGrain(uv,footprint,.093f,float2(.8f,.6f));
    float3 frost = TerrainGrain(uv,footprint,.021f,float2(.28f,-.96f));
    // A few millimetres of loose powder settle on the upward-facing
    // shoulders of the compact load. Use one profile for both colour
    // and slope, fading back to the old surface as the crust minifies.
    float settle = footing ? 0.f : saturate(.66f + .62f*n.y) * (1.f-smoothstep(.004f,.015f,footprint));
    float layer = saturate(.48f + 1.53f*rim.x + .43f*frost.x);
    float cover = settle*layer*layer*(3.f-2.f*layer);
    // Differentiate the smoothstep at fixed slope and footprint.
    // TerrainGrain gradients are expressed per lattice interval.
    float rise = .0055f*settle*6.f*layer*(1.f-layer);
    float2 grain = (.052f+.095f*(1.f-saturate(n.y)) + rise*(1.53f/.093f))*rim.yz
                 + (.076f + rise*(.43f/.021f))*frost.yz;
    float3 slope = float3(grain.x,dot(grain,float2(.51f,-.79f)),grain.y);
    n = normalize(n - (slope-n*dot(n,slope)));
    float edge = smoothstep(-.73f,.64f,n.y+.29f*rim.x);
    float3 ice = lerp(float3(.24f,.32f,.48f), float3(.53f,.61f,.71f), edge);
    if (footing) {
        // Dirt settles against the trunk and into the trough. Keep the
        // windward crest clean where it meets the exposed snowpack.
        float radius = length(offset.xz) + .09f*rim.x;
        float clean = smoothstep(.44f, 1.16f, radius + .82f*offset.y);
        ice *= lerp(float3(.34f,.39f,.48f), float3(.76f,.81f,.86f), clean);
        // The last few centimetres merge into the wind crust below.
        // Fall back to the same powder colour at the contact line.
        float edgeHeight = offset.y + .023f*rim.x + .012f*frost.x;
        float bed = 1.f-smoothstep(.008f,.104f,edgeHeight);
        return lerp(ice*(.99f+.18f*rim.x+.21f*frost.x),
                    TerrainPowder*(.82f+.061f*rim.x+.05f*frost.x), bed);
    }
    return lerp(ice * (.99f + .18f*rim.x + .21f*frost.x), TerrainPowder, .58f*cover);
}

// Apply after resolving the atlas normals. For the octahedral LOD these
// are the captured normals in the tree's frame, not the facing billboard.
// Snow follows the branch as it sways. The packed AO keeps the underside
// of overlapping sprays dark without tracing another ray through the tree.
float PlacementCrownSnow(float snowLine, float elevation, float leaf,
                         float shelterAO, float attachment, inout float3 n, inout float3 albedo)
{
    float alpine = AlpineWeight(snowLine, elevation);
    [branch] if (alpine <= 0.f)
        return 0.f;
    float spray = saturate(leaf * 1.65f);
    float tips = saturate(leaf * 1.33f + albedo.g * 2.4f);
    float snow = CrownSnowCover(alpine, n.y, spray, tips, saturate(shelterAO));
    // The clumps provide the bulk of the snow. Leave thin rime on
    // exposed needles, with breaks where they protrude below the lip.
    if (attachment < -.5f) {
        // Freshly shed cones and broken twigs retain russet scales.
        // Leave just a dusting on the upper facets.
        albedo = lerp(albedo * float3(.78f,.51f,.32f),float3(.43f,.52f,.67f),.055f*snow);
        return .055f*snow;
    }
    if (attachment > .5f)
        snow *= .12f + .39f*smoothstep(.42f,.92f,tips*n.y);
    // Mute the live moss on sheltered flares through the winter.
    float moss = smoothstep(.08f, .27f, albedo.g - albedo.b) * (1.f - spray);
    float3 winter = lerp(albedo * float3(.72f,.66f,.82f), albedo.r * float3(.71f,.64f,.58f), moss);
    albedo = lerp(lerp(albedo, winter, alpine), float3(.43f,.52f,.67f), snow);
    n = normalize(n + float3(0.f, .66f * snow, 0.f));
    return snow;
}


// The solid task/mesh variant needs no alternate atlas coordinates.
// Indexed draws and the optional card mesh variant can select captures.
[[vk::constant_id(35)]] const uint placementSolidMesh = 0u;

struct CrownSampling
{
    float4 gradients;
    float bias;
};

// Different captures have different roll. Take derivatives separately
// before choosing one per pixel. Differentiating the selected coordinates
// instead would read across the atlas or force 2 x 2 blocks of identical noise.
float2 CrownSelect(float2 uv, float2 b, float2 c, float4 split, float2 pixel, int albedo,
                   out float4 gradients)
{
    gradients = 0.f;
    if (placementSolidMesh != 0u || split.z == 0.f)
        return uv;
    gradients = float4(ddx(uv), ddy(uv));
    if (split.y > 0.f)
    {
        float4 db = float4(ddx(b), ddy(b));
        float4 dc = float4(ddx(c), ddy(c));
        float noise = frac(52.982f * frac(dot(floor(pixel), float2(.00583715f, -.06711056f))));
        gradients = noise < split.x ? dc : noise < split.y ? db : gradients;
        uv = noise < split.x ? c : noise < split.y ? b : uv;
    }
    // The importer accepts non-power-of-two capture sizes. The default
    // 96 px cell has a corrected 6 px level, followed by uncorrected 3 px.
    // Stop earlier if halving would merge cells (cutout_mips.cpp).
    uint cell = 4u;
    if (albedo >= 0)
    {
        uint width, height;
        textures[NonUniformResourceIndex(uint(albedo))].GetDimensions(width, height);
        cell = max(4u, uint(round(float(width) / split.z)));
    }
    uint last = min(uint(firstbitlow(cell)), uint(firstbithigh(cell)) - 2u);
    float maxSpan = float(1u << last) / float(cell);
    BoundFoliageAtlas(split.zw, float(cell), maxSpan, uv, gradients);
    return uv;
}

// Draw flags overlay prevModel at byte 220. Only the two solid
// canopy LODs can carry needles. Impostors have their own atlas.
bool CrownSolidDraw()
{
    return (asuint(pc.prevModel[1].w) & 0xc0000000u) == 0x80000000u;
}

// The Sprays atlas (tools/island_trees.py) stores each needle fan in
// one cell of a 4 x 2 atlas. Below 4 x 4 texels per cell the mip tail
// contains averages rather than coverage-corrected masks. At grazing
// angles these turn entire boughs solid or erase all the loose needles.
// Retain at least 8 x 8 so trilinear filtering stays in the corrected
// levels. Bound the same footprint for all maps before any discard.
float CrownMipBias(float2 uv, float3 color, float3 cardOffset)
{
    if (!CrownSolidDraw())
        return 0.f;
    float4 gradients = float4(ddx(uv), ddy(uv));
    const float2 grid = float2(4.f, 2.f);
    float4 cells = gradients * grid.xyxy;
    float footprint2 = max(dot(cells.xy, cells.xy), dot(cells.zw, cells.zw));
    // At a fractional LOD the next coarser bilinear tap reaches up
    // to one footprint away. Never pull opaque bark across the gutter.
    float2 margin = .5f - abs(frac(uv * grid) - .5f);
    float limit = min(.125f, min(margin.x, margin.y));
    bool needles = color.g < 2.f && cardOffset.x > .5f;
    float scale = min(1.f, limit * rsqrt(max(1.e-12f, footprint2)));
    // Scaling both derivatives equally is a scalar LOD bias. Use the
    // hardware gradient path for the heavily overdrawn alpha test.
    return needles ? log2(max(scale, 1.f / 65536.f)) : 0.f;
}

float4 SampleCrown(Texture2D tex, float2 uv, CrownSampling sampling)
{
    [branch] if (CrownSolidDraw())
        return tex.SampleBias(samplers[0], uv, sampling.bias);
    [branch] if (placementSolidMesh == 0u && (asuint(pc.prevModel[1].w) & 0x40000000u) != 0u)
        return tex.SampleGrad(samplers[0], uv, sampling.gradients.xy, sampling.gradients.zw);
    return tex.Sample(samplers[0], uv);
}

// Shared geometric and LOD mask, independent of the sampled material.
bool PlacementCrownMask(float3 color, float2 pixel, float3 cardOffset)
{
    // Only the inscribed circle belongs to this view under arbitrary roll.
    if (color.g < 0.f && dot(cardOffset, cardOffset) > color.g * color.g)
        return false;
    // Both draw ranges see the same pixel threshold. Keep the masked
    // prepass, G-buffer, sun cascades and colour pass exactly in sync.
    uint code = uint(round(-1.f-color.r));
    if (code != 0u) {
        float noise = frac(52.982f * frac(dot(floor(pixel.xy), float2(.06711056f, .00583715f))));
        bool useIncoming = noise * 255.f < float(code & 255u);
        if (useIncoming != ((code & 256u) != 0u))
            return false;
    }
    return true;
}

// Coverage for the depth prepass, G-buffer and lit draw. A large crossed
// crown slice can pass through the eye even with its trunk metres away.
// Thin out leaves in the last metre, never the trunk or the shadow caster.
// Anchor the dissolve to UVs so it stays on the leaf as the camera moves.
bool PlacementCrownCovered(MaterialValues mat, float alpha, float2 uv,
                           float3 color, float4 pixel, float3 cardOffset)
{
    if (!PlacementCrownMask(color, pixel.xy, cardOffset))
        return false;
    float reciprocalW = pixel.w;
    // Let the underlying terrain show through the thin return of the
    // bank. Offset Y is height above the bed before shear. Anchor both
    // the eroded edge and its coverage to the drift in every view.
    [branch] if (color.g > 3.5f && cardOffset.y < .14f) {
        float grain = TerrainGrain(cardOffset.xz, 0.f, .18f, float2(.8f, .6f)).x;
        float cover = smoothstep(.003f, .104f, cardOffset.y + grain * .06f);
        float2 cell = floor(cardOffset.xz * 312.f);
        float threshold = frac(52.982f * frac(dot(cell, float2(.06711056f, .00583715f))));
        return cover > threshold;
    }
    if (color.g >= 2.f)
        return true;
    if (alpha * mat.diffuse.a < mat.params.x)
        return false;
    [branch] if (color.g > .5f && reciprocalW > .8f && mat.tex.y >= 0 &&
                 (asuint(mat.emissiveFactor.w) & MATERIAL_VEGETATION) != 0u) {
        float leaf = textures[NonUniformResourceIndex(uint(mat.tex.y))].SampleLevel(samplers[0], uv, 0).a;
        float close = 1.f - smoothstep(.44f, 1.25f, rcp(reciprocalW));
        float2 cell = floor(uv * 65536.f);
        float threshold = frac(52.982f * frac(dot(cell, float2(.06711056f, .00583715f))));
        return close * smoothstep(.12f, .56f, leaf) <= threshold;
    }
    return true;
}

// The layered cards carry an outward crown normal, independent of which
// side of a quad is visible. Both placement passes use that same frame.
float3 PlacementCrownNormal(MaterialValues mat, float3 n, float4 tangent, float2 uv,
                            CrownSampling sampling, bool card)
{
    if (mat.tex.z < 0)
        return n;
    float3 texel = SampleCrown(textures[NonUniformResourceIndex(uint(mat.tex.z))], uv, sampling).xyz;
    if (card) {
        float3 local = texel * 2.f - 1.f;
        float3 axisX = tangent.xyz;
        float3 world = local.x * axisX + local.y * n + local.z * cross(axisX, n);
        return dot(world,world) > .001f ? normalize(world) : n;
    }
    float3 t = tangent.xyz - dot(tangent.xyz, n) * n;
    float len2 = dot(t, t);
    if (len2 < 1.e-8f)
        return n;
    t *= rsqrt(len2);
    float3 b = cross(n, t) * (tangent.w < 0 ? -1.f : 1.f);
    float2 xy = (texel.xy * 2.f - 1.f) * mat.params2.y;
    float z = sqrt(saturate(1.f - dot(xy, xy)));
    return normalize(t * xy.x + b * xy.y + n * z);
}

// Packed vegetation surface channels are AO, roughness, transmission and
// tint mask. A missing map leaves the branch colour classifier in charge.
float3 PlacementCrownTint(float3 albedo, float code, float mask, GPU_PTR_READ(FrameUniforms) frame,
                          out float accent)
{
    uint word = uint(round(code));
    float base = float(word & 255u);
    float habitat = base * (2.f / 255.f) - 1.f;
    accent = 0.f;
    float3 copper = float3(1.55f * albedo.g, .57f * albedo.g, .25f * albedo.g);
    float3 cedar = albedo * float3(.46f, .74f, 1.28f) + float3(.02f,.06f,.21f) * albedo.g;
    float3 frost = lerp(cedar, albedo.g * float3(1.1f, 1.42f, 1.55f),
                        smoothstep(.65f, .98f, habitat));
    float3 result = lerp(albedo, habitat < 0 ? copper : frost, saturate(abs(habitat) * 2.4f) * mask);
    if ((word & (1u << 16u)) == 0u || mask <= 0.f)
        return result;
    uint row = frame.Get().canopyPalette[(word >> 17u) & 7u];
    if (row == 0u)
        return result;
    float stand = float((word >> 8u) & 255u);
    float outside = max(float((row >> 16u) & 255u)-stand,stand-float(row >> 24u));
    accent = (1.f-smoothstep(0.f,16.f,outside)) * (.89f+.11f*clamp((base-stand)/22.f,-1.f,1.f));
    float3 gain = float3(row & 31u, (row >> 5u) & 63u, (row >> 11u) & 31u) * (4.f/float3(31,63,31));
    float3 target = min(.96f, gain * (albedo.g / (1.f + 1.13f * albedo.g)));
    return lerp(result,target,mask*accent);
}

float PlacementLeafMask(float3 albedo)
{
    return saturate((albedo.g - albedo.r * .78f) / max(albedo.g, .012f) * 3);
}
