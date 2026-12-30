// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "terrain_grain.hlsli"

// Linear RGBA8: normal XY, height (white at the top), pigment.
// Signed UV axes match the positive U and V derivatives in terrain_relief.h.
float4 ReliefSample(uint slot, float2 uv, float lod)
{
    return textures[NonUniformResourceIndex(slot)].SampleLevel(samplers[0], uv, lod);
}

// Trace from the top of the relief to the first height crossing. A texture
// footprint computed before clipping keeps the mip fixed along a ray.
float4 ReliefTrace(uint slot, inout float2 uv, float lod, float2 ray, float amount)
{
    [branch] if (amount <= 0.0f)
        return ReliefSample(slot, uv, lod);

    // Centre the height interval about the ground plane. Fade ray length
    // instead of dissolving between two shifted copies of the texture.
    ray *= amount;
    uv += 0.5f * ray;
    // Every probe lies on the original ray. Issue the texture reads
    // independently and select the first crossing, including overhangs
    // in the height profile. Only the final filtered tap depends on it.
    float gaps[9];
    [unroll] for (int i = 0; i <= 8; ++i)
    {
        float depth = i * .125f;
        gaps[i] = 1.f - depth - ReliefSample(slot, uv - depth * ray, lod).b;
    }
    // The last gap is non-positive for UNORM heights. Walk backwards
    // using selects so an earlier hit always replaces a later one.
    float2 bracket = float2(gaps[7], gaps[8]);
    float depth = 1.f;
    [unroll] for (int j = 7; j >= 1; --j)
    {
        bool hit = gaps[j] <= 0.f;
        bracket = hit ? float2(gaps[j-1], gaps[j]) : bracket;
        depth = hit ? j * .125f : depth;
    }
    float t = saturate(bracket.x / max(bracket.x - bracket.y, 1.e-5f));
    uv -= (depth + (t - 1.f) * .125f) * ray;
    return ReliefSample(slot, uv, lod);
}

// Ground hit packs the pasture height in X and the sand UV and height in YZW.
static const float4 ReliefPeriod = float4(2.8f, 3.2f, 2.4f, 5.6f);
static const float4 ReliefDepth = float4(0.036f, 0.075f, 0.047f, 0.16f);

void ReliefLayer(inout float4 detail, inout float4 color, inout float4 groundHit,
                 float weight, uint material, float3 axisU, float3 axisV,
                 float3 world, float footprint, float3 slope, float parallax, float stretch)
{
    [branch] if (weight > 0.001f)
    {
        bool alpine = pcT.reliefSettings.y != 0xffffffffu;
        float scale = rcp(alpine ? AlpinePeriod[material] : ReliefPeriod[material]);
        float depth = alpine ? AlpineDepth[material] : ReliefDepth[material];
        bool authored = pcT.reliefSettings.z != 0xffffffffu;
        uint pair = pcT.reliefSlots[material];
        float footprintLod = log2(max(footprint * (authored ? 1024.0f : 512.0f) * scale, 1e-5f));
        float lod = max(0.f, footprintLod + TerrainLayerBias(material));
        float2 uv = frac(float2(dot(world, axisU), dot(world, axisV)) * scale);
        if (material < 3u && alpine)
            uv = AlpineGroundUV(world.xz, material);
        float2 ray = float2(dot(slope, axisU), dot(slope, axisV)) * (depth * scale);
        float4 t = ReliefTrace(authored ? (pair & 65535u) : pair, uv, lod, ray,
                               parallax * (1.0f - smoothstep(0.5f, 2.8f, footprintLod)));
        [branch] if (authored)
        {
            // Keep the conservative POM trace and normal. At grazing views
            // split just the final colour footprint along the ground ray.
            // Two half-width taps preserve cross-slope litter and fibres.
            [branch] if (stretch > .001f && lod > .001f)
            {
                float sharpen = min(stretch, lod);
                float2 axis = slope.xz * rsqrt(max(dot(slope.xz,slope.xz), 1.e-6f));
                float2 tap = axis * (.235f * footprint * scale * sharpen);
                color += (.5f * weight) * (ReliefSample(pair >> 16, uv-tap, lod-sharpen)
                                         + ReliefSample(pair >> 16, uv+tap, lod-sharpen));
            }
            else
                color += weight * ReliefSample(pair >> 16, uv, lod);
        }
        // Keep the parallax hit for the ground cover blend. The grass
        // material is layer zero. No additional relief trace is required.
        if (material == 0u)
            groundHit.x = t.b - .54f;
        else if (material == 1u)
            groundHit.yzw = float3(uv, t.b);
        float2 xy = t.rg * 2.0f - 1.0f;
        // Blend surface gradients so all projections conserve the base normal.
        float3 gradient = (axisU * xy.x + axisV * xy.y) * rsqrt(max(0.12f, 1.0f - dot(xy, xy)));
        detail += weight * float4(gradient, t.a - 0.5f);
    }
}

// Blend to a second, coarser rock projection before the close-range
// parallax fades. The overview alone has metre-scale texels and stretches
// vertically on steep walls. Only cliff pixels need these extra taps.
void DistantSurface(inout TerrainSurface surface, float3 world, float2 paint, float footprint, float distance2)
{
    float3 N = surface.normal;
    float fade = smoothstep(1600.0f, 11000.0f, distance2);
    [branch] if (fade <= 0.001f)
        return;

    bool alpine = pcT.reliefSettings.y != 0xffffffffu;
    float steep = 1.f - smoothstep(.60f, .84f, N.y);
    // Keep fine ground scans at their physical scale. Across a valley the
    // exposed rock still needs its vertical projection after the soil fades.
    float distanceM = sqrt(distance2);
    float wall = alpine ? steep * fade * (1.f - smoothstep(2300.f, 4400.f, distanceM))
                       * (1.f - smoothstep(2.f, 8.f, footprint)) : 0.f;
    if (alpine)
        fade *= 1.f - smoothstep(150.f, 570.f, distanceM);
    [branch] if (fade > .001f)
    {
        float3 soil = PaletteWeights(saturate(paint));
        float3 albedo = 0;
        [unroll] for (uint layer = 0; layer < 3; ++layer)
        {
            [branch] if (soil[layer] > 0.001f)
            {
                float period = alpine ? AlpinePeriod[layer] : 22.f;
                float2 sampleUV = alpine ? AlpineGroundUV(world.xz, layer) : frac(world.xz / period);
                float lod = TerrainLayerMip(footprint * (1024.f / period), layer);
                albedo += soil[layer] * ReliefSample(pcT.reliefSlots[layer] >> 16, sampleUV, lod).rgb;
            }
        }
        surface.albedo = lerp(surface.albedo, albedo, 0.66f * fade);
    }
    float weight = (1.f - smoothstep(.67f, .96f, N.y)) * fade;
    if (alpine)
        weight = max(max(weight, smoothstep(900.f, 1440.f, world.y)*fade), wall);
    [branch] if (weight <= 0.001f)
        return;

    float3 w = N * N;
    w *= w;
    w /= w.x + w.y + w.z;
    // Tilt both projections with the same fractures. Filter the shading
    // strength, never the offset, so a moving camera cannot slide the UVs.
    float3 joint = 0.f;
    float recess = 0.f;
    float3 p = world / 32.f;
    [branch] if (alpine)
    {
        const float2 tilt = float2(.23f, -.31f);
        float3 fold = TerrainGrain(world.xz + world.y * tilt, 0.f, 73.f, float2(.8f, -.6f));
        p += float3(1.05f,-.94f,.87f) * fold.x;
        p.y += .005f*world.z - .0032f*world.x;
        float zone = smoothstep(.015f, .58f, wall);
        joint = (.46f * zone) * float3(fold.y, dot(fold.yz, tilt), fold.z);
        recess = zone * (.73f*fold.x - .38f*exp2(-32.f*abs(fold.x)));
    }
    float mip = TerrainLayerMip(footprint * 32.f, 3u);
    uint tile = pcT.reliefSlots.w;
    float3 stone = ReliefSample(tile >> 16, frac(p.zy), mip).rgb * w.x
                 + ReliefSample(tile >> 16, frac(p.xy), mip).rgb * w.z
                 + ReliefSample(tile >> 16, frac(p.xz), mip).rgb * w.y;
    // Above a metre per pixel the material normals average out. Keep
    // the larger joint normals and avoid two more samples across a valley.
    float normalWeight = alpine ? 1.f - smoothstep(.43f, 1.15f, footprint) : 1.f;
    float3 gradient = joint;
    [branch] if (normalWeight > .001f)
    {
        float2 side = ReliefSample(tile & 65535u, frac(p.zy), mip).rg * 2.0f - 1.0f;
        float2 front = ReliefSample(tile & 65535u, frac(p.xy), mip).rg * 2.0f - 1.0f;
        gradient += normalWeight * (float3(0,side.y,side.x) * w.x + float3(front,0) * w.z);
    }
    surface.normal = normalize(N + (gradient - dot(N,gradient)*N) * weight);
    surface.albedo = lerp(surface.albedo, stone*(1.f+recess), 0.88f * weight);
}

// Cast a short ray from the actual parallax intersection along the sun,
// relative to the sloping sand bed. The height range covers centimetres,
// well below the resolution of the terrain shadow atlas. Use the same
// filtered heights for the view and light rays so tiny stones fade away.
float SandSunOcclusion(float3 hit, float3 N, float3 L, float lod)
{
    float rise = dot(N, L);
    float3 tangent = L - N * rise;
    float inv = rsqrt(max(.0025f, dot(tangent, tangent)));
    float2 ray = tangent.xz * (inv / ReliefPeriod.y);
    float slope = max(0.f, rise) * (inv / ReliefDepth.y);
    uint slot = pcT.reliefSlots.y & 65535u;
    float obstruction = 0.f;
    [unroll] for (uint j = 0u; j < 4u; ++j)
    {
        float stepM = .00625f * float(1u << j);
        float h = ReliefSample(slot, hit.xy + stepM * ray, lod).b;
        float gap = h - hit.z - slope * stepM;
        // Allow for quantization and soften the farther taps.
        obstruction = max(obstruction, smoothstep(.018f, .059f + 2.8f * stepM, gap));
    }
    return obstruction * smoothstep(.00f, .12f, rise);
}

float ApplyTerrainRelief(inout TerrainSurface surface, float3 world, float2 paint, float2 canopyWetland,
                        float footprint, float fadeWidth, float elevation, float2 highHeath)
{
    float3 eye = pcT.frameUniforms.Get().cameraPos.xyz - world;
    // Scale only the fade coordinates. Keep the physical distance for V.
    float scale = pcT.frameUniforms.Get().terrainReliefScale;
    float distance2 = dot(eye, eye);
    float fadeDistance2 = distance2 / (scale * scale);
    uint mode = pcT.reliefSettings.x & 255u;
    [branch] if (pcT.reliefSettings.z != 0xffffffffu && mode != 0u)
        DistantSurface(surface, world, paint, footprint, fadeDistance2);
    [branch] if (mode == 0u || fadeDistance2 >= 120.0f * 120.0f || fadeWidth >= 0.35f)
        return 0.f;

    float dist = sqrt(max(distance2, 1e-6f));
    float3 N = surface.normal;
    float3 V = eye / dist;
    float parallaxDist = dist / pcT.frameUniforms.Get().terrainParallaxScale;
    dist /= scale;
    float facing = dot(N, V);
    float fade = (1.0f - smoothstep(48.0f, 120.0f, dist)) *
                 (1.0f - smoothstep(0.08f, 0.35f, fadeWidth));
    float parallax = mode >= 2u ?
        (1.0f - smoothstep(6.0f, 18.0f, parallaxDist)) * smoothstep(0.08f, 0.32f, facing) : 0.0f;
    float3 slope = (V - facing * N) / max(0.26f, facing);
    // Alpine sets have their own painted lowlands. Keep the rock layer
    // on walls and above the tree line instead of burying the meadow.
    float rock = pcT.reliefSettings.y != 0xffffffffu
                   ? max(1.f-smoothstep(.57f,.86f,N.y),smoothstep(900.f,1440.f,elevation))
                   : TerrainPalette() == 2u ? TerrainVolcanicRock(N.y, elevation)
                                     : saturate((1.0f - N.y) * 3.2f);
    float2 mask = TerrainPalette() != 0u ? saturate(paint) : float2(saturate(paint.x), 0);
    float3 soil = PaletteWeights(mask) * (1.0f - rock);
    const float3 X = float3(1,0,0), Y = float3(0,1,0), Z = float3(0,0,1);
    float4 detail = 0, color = 0;
    float4 groundHit = 0.f;
    float dryBed = 0.f;
    float worn = 0.f;
    float stretch = 0.f;
    [branch] if (pcT.tracks != 0 && pcT.reliefSettings.y != 0xffffffffu &&
                  pcT.reliefSettings.z != 0xffffffffu && highHeath.x > .001f && soil.x > .001f)
    {
        dryBed = highHeath.x * (1.f-smoothstep(.014f,.073f,footprint))
               * (1.f-smoothstep(18.f,39.f,dist)) * (1.f-smoothstep(.07f,.18f,canopyWetland.x));
        stretch = dryBed * smoothstep(.05f,.4f,1.f - fadeWidth / max(footprint,1.e-6f))
                * (1.f - smoothstep(.012f,.036f,footprint)) * (1.f - smoothstep(8.f,18.f,dist));
    }
    ReliefLayer(detail, color, groundHit, soil.x, 0u, X, Z, world, footprint, slope, parallax, stretch);
    // The pasture scan includes wildflowers. In sheltered woods, let
    // litter gather over the blooms and reveal moss in irregular gaps.
    // Work on turf alone before blending in the pale and copper leaves.
    float shelter = smoothstep(.15f,.32f,canopyWetland.x) * (1.f-smoothstep(.12f,.25f,canopyWetland.y))
                  * smoothstep(25.f,70.f,world.y-pcT.waterLevel) * (1.f-smoothstep(900.f,1130.f,world.y))
                  * (1.f-smoothstep(.035f,.12f,fadeWidth));
    [branch] if (pcT.reliefSettings.y != 0xffffffffu && pcT.reliefSettings.z != 0xffffffffu &&
                  shelter > .001f && soil.x > .001f && soil.z > .003f)
    {
        float invTurf = rcp(soil.x);
        float3 turf = color.rgb * invTurf;
        float petal = smoothstep(.165f,.32f,turf.r) * smoothstep(.05f,.13f,max(turf.g,turf.b));
        float patch = TerrainGrain(world.xz,fadeWidth,.34f,float2(.96f,-.28f)).x;
        float drift = (.44f-smoothstep(-.23f,.23f,patch))*min(soil.x,soil.z);
        float bloom = petal * (1.f-.88f*smoothstep(.17f,.37f,patch));
        // Transfer weight between the two existing samples. Keep each
        // scan's roughness, normal and cavity aligned to its colour.
        float transfer = shelter * lerp(drift,soil.x,bloom);
        color *= 1.f-transfer*invTurf;
        detail *= 1.f-transfer*invTurf;
        soil.z += transfer;
    }
    // The dry shoulder has dark weathered soil in the hollows, olive
    // crowns and a thin edge of straw. Apply to the weighted pasture
    // sample before litter, sand or stone enter the material. The scan's
    // height breaks the edge only where a pixel can resolve its detail.
    [branch] if (pcT.tracks != 0 && pcT.reliefSettings.y != 0xffffffffu &&
                  pcT.reliefSettings.z != 0xffffffffu && highHeath.x > .001f && soil.x > .001f)
    {
        float grain = clamp(1.7f*groundHit.x,-.16f,.16f) * (1.f-smoothstep(.004f,.02f,footprint));
        float crown = smoothstep(-.34f,.31f,highHeath.y + grain);
        float fringe = 4.f*crown*(1.f-crown);
        float3 tint = lerp(float3(.29f,.26f,.49f),float3(.56f,.62f,.72f),crown)
                    + fringe*fringe*float3(.11f,.07f,.04f);
        float grey = dot(color.rgb,float3(.31f,.55f,.14f));
        color.rgb = lerp(color.rgb, lerp(color.rgb,grey.xxx,.15f)*tint, highHeath.x);
        detail.xyz *= 1.f + .18f*highHeath.x*(1.f-crown);

        // Dry fescue keeps a low cushion of bent straw between the tall
        // seed heads. Match the root field in terrain_grass.vert.hlsl so
        // adjacent stones, thin soil and bare pockets break up the bed.
        [branch] if (dryBed > .001f)
        {
            const float2 wind = float2(.28f,.96f), across = float2(.96f,-.28f);
            float raised = MeadowHummock(world.xz).x;
            float tuft = TerrainGrain(world.xz,0.f,2.1f,float2(.8f,.6f)).x;
            float stand = TerrainGrain(world.xz,0.f,4.7f,wind).x;
            float tussock = smoothstep(-.26f,.13f,.64f*tuft+.53f*stand
                                      +.41f*MeadowGrowth(world.xz)+.32f*(raised-.5f));
            float3 roots = TerrainGrain(world.xz,footprint,.23f,float2(.8f,-.6f));
            float fine = 1.f-smoothstep(.008f,.04f,footprint);
            float u = saturate((.245f+roots.x+.17f*highHeath.y+.18f*(raised-.5f)
                                +.46f*(groundHit.x-.055f)*fine)/.58f);
            float mat = u*u*(3.f-2.f*u);
            worn = saturate(.71f - .55f*tussock*mat - .66f*groundHit.x - .31f*highHeath.y);
            float amount = dryBed*tussock*(.28f+.72f*smoothstep(-.04f,.26f,mat));
            [branch] if (amount > .001f)
            {
                // Stretch the existing turf relief along the wind. Slide
                // only the fibres at grazing angles, never the root field.
                float2 p = world.xz + slope.xz*(.022f*parallax*mat);
                float2 uv = float2(.97f*dot(p,across)+.061f*roots.x+.034f*highHeath.y,.36f*dot(p,wind));
                float lod = TerrainLayerMip(footprint*1024.f,0u);
                float4 fibre = ReliefSample(pcT.reliefSlots.x & 65535u, frac(uv), lod);
                float2 strand = fibre.rg*2.f-1.f;
                float straw = smoothstep(-.185f,.14f,.72f*(fibre.b-.59f)+.50f*(fibre.a-.87f)
                                        +.47f*strand.x+.25f*(mat-.5f));
                float exposed = .54f*mat+.46f*straw;
                float base = clamp(.59f*grey+.027f*soil.x,.039f*soil.x,.135f*soil.x);
                float3 strawColor = float3(.52f,.38f,.31f)+exposed*float3(1.26f,.94f,.56f);
                color.rgb = lerp(color.rgb,base*(.67f+.33f*mat)*strawColor,amount);

                // Differentiate the rounded 34 mm mound. Keep the troughs
                // dark without dimming the rock and litter mixed in later.
                float tilt = (.034f*6.f/(.58f*.23f))*u*(1.f-u)*(.48f+.52f*fine);
                float2 comb = across*strand.x+.37f*wind*strand.y;
                detail.xz += amount*soil.x*(.74f*fine*comb-tilt*roots.yz);
                float lip = 4.f*mat*(1.f-mat);
                float cavity = .30f*lip+.19f*(1.f-mat)+.34f*(1.f-straw)*mat;
                detail.a -= (detail.a+.5f*soil.x)*amount*cavity;
            }
        }
    }
    [unroll] for (uint i = 1; i < 3; ++i)
        ReliefLayer(detail, color, groundHit, soil[i], i, X, Z, world, footprint, slope, parallax,
                    i == 2u ? stretch : 0.f);
    // Finer chips collect in the spaces between dry grass cushions.
    // Reuse the bank height and slope for the grain. The surrounding
    // soil supplies the mineral colour so wet cobbles stay on the bank.
    [branch] if (dryBed > .001f && pcT.bankSlots != 0xffffffffu)
    {
        const float period = 1.03f;
        float mip = GravelMip(footprint * (GravelPeriod/period));
        float4 grit = ReliefSample(pcT.bankSlots & 65535u, frac(world.xz/period), mip);
        float cap = clamp((grit.b-.5f)*6.f,-.71f,.93f);
        float chip = smoothstep(.26f,.75f,cap + .35f*worn - .24f);
        float edge = 4.f*chip*(1.f-chip);
        float mineral = chip * (.30f + .70f*worn);
        float grey = dot(color.rgb,float3(.31f,.55f,.14f));
        float3 loam = lerp(color.rgb, grey.xxx, .16f+.39f*worn) * float3(.81f,.835f,.95f);
        loam *= clamp(.96f+.47f*cap-.24f*edge-.27f*worn,.42f,1.3f);
        float3 pebble = grey * float3(1.f,1.f,1.02f) * (.91f+.40f*cap);
        color.rgb = lerp(color.rgb, lerp(loam,pebble,mineral), dryBed);
        float2 slopeXZ = (grit.rg * 2.f - 1.f) * (1.21f * (1.f-rock));
        detail.xyz = lerp(detail.xyz, float3(slopeXZ.x,0.f,slopeXZ.y), dryBed*mineral);
        detail.a = lerp(detail.a, (grit.a-.5f)*(1.f-rock), dryBed*mineral)
                 - .09f*dryBed*edge*(1.f-rock);
    }
    // Triplanar basalt avoids vertical streaks on steep caldera walls.
    float3 w = N * N;
    w *= w;
    w *= rock / (w.x + w.y + w.z);
    ReliefLayer(detail, color, groundHit, w.y, 3u, X, Z, world, footprint, slope, parallax, 0.f);
    ReliefLayer(detail, color, groundHit, w.x, 3u, Z, Y, world, footprint, slope, parallax, 0.f);
    ReliefLayer(detail, color, groundHit, w.z, 3u, X, Y, world, footprint, slope, parallax, 0.f);
    [branch] if (pcT.reliefSettings.z != 0xffffffffu)
    {
        float3 gradient = detail.xyz - N * dot(detail.xyz, N);
        surface.normal = normalize(N + gradient * fade);
        surface.albedo = lerp(surface.albedo, color.rgb, fade);
        surface.roughness = lerp(surface.roughness, color.a, fade);
        surface.ambientVisibility *= lerp(1.0f, saturate(detail.a + 0.5f), fade);
        // The visibility output is unused in the depth/material pass.
        [branch] if (soil.y > .025f && parallax > .001f && pcT.reliefSettings.y != 0xffffffffu)
        {
            float footprintLod = log2(max(footprint * (1024.f / ReliefPeriod.y), 1.e-5f));
            float lod = max(0.f, footprintLod + TerrainLayerBias(1u));
            float amount = parallax * (1.f - smoothstep(.5f, 2.8f, footprintLod));
            float3 L = normalize(pcT.frameUniforms.Get().env.sunDirection.xyz + 1.e-9f);
            [branch] if (amount > .001f && L.y > 0.f)
                surface.sandShadow = .87f * soil.y * amount * SandSunOcclusion(groundHit.yzw, N, L, lod);
        }
        return fade*groundHit.x;
    }
    // Keep green wetland paint visible through an earthy layer of silt.
    // The effect fades with the relief to retain the authored distant colour.
    float silt = soil.z * fade;
    surface.albedo *= lerp(1.0f.xxx, float3(1.07f, 0.59f, 0.77f), silt);
    detail.xyz *= lerp(0.74f, 0.46f, soil.z);
    detail *= fade;
    surface.normal = normalize(N + detail.xyz - N * dot(detail.xyz, N));
    surface.albedo *= 1.0f + 1.28f * detail.a;
    surface.roughness = clamp(surface.roughness - 0.18f * detail.a, 0.04f, 1.0f);
    return 0.f;
}

// Finer wind crust follows the ridges without changing the collision
// field. Reuse the drift direction in both the UV warp and the slope.
float3 PowderDrifts(float2 xz, float footprint)
{
    const float2 wind = float2(.8f, .6f);
    const float2 across = float2(-.6f, .8f);
    float3 ridge = SnowRidge(xz, footprint);
    float2 p = float2(dot(xz, wind) * .32f, dot(xz, across) + .98f*ridge.x);
    float3 broad = TerrainGrain(p, footprint, .52f, float2(1.f, 0.f));
    float3 fine = TerrainGrain(p, footprint, .16f, float2(.96f, .28f));
    float2 slope = .21f*broad.yz + .125f*fine.yz;
    float2 ripples = .32f*slope.x*wind + slope.y*(across + .98f*ridge.yz);
    return float3(4.5f*ridge.x + .33f*broad.x + .09f*fine.x, 1.04f*ridge.yz + ripples);
}

// Wind-scoured powder has its own albedo, roughness, normal, height and
// cavity. Project in XZ on the snow bed. On walls the rock ledges dominate.
void PowderRelief(inout TerrainSurface surface, float3 world, float footprint)
{
    uint pair = pcT.reliefSettings.y;
    uint mode = pcT.reliefSettings.x & 255u;
    if (pair == 0xffffffffu || mode == 0u || surface.snow <= .001f)
        return;
    float3 eye = pcT.frameUniforms.Get().cameraPos.xyz - world;
    float d = length(eye);
    float weight = surface.snow * (1.f - smoothstep(70.f, 185.f, d / pcT.frameUniforms.Get().terrainReliefScale))
                 * smoothstep(.23f, .62f, surface.normal.y);
    [branch] if (weight > .001f)
    {
        float3 N = surface.normal;
        float3 V = eye / max(.001f,d);
        float facing = dot(N,V);
        float3 ridge = PowderDrifts(world.xz, footprint);
        // The narrow lee slope can reverse texture coordinates if the
        // drift height offsets the scan. Use the same gently warped chart
        // as the displaced vertices, leaving crest shape to the normals.
        float2 uv = TerrainDriftUV(world.xz, .25f);
        float footprintLod = log2(max(footprint * 256.f, 1.e-5f));
        float lod = max(0.f, footprintLod + TerrainLayerBias(4u));
        float2 ray = (V - facing*N).xz * (.008f / max(.27f, facing));
        float amount = mode >= 2u ? (1.f - smoothstep(4.f, 13.f, d / pcT.frameUniforms.Get().terrainParallaxScale))
                     * (1.f - smoothstep(.5f, 2.8f, footprintLod)) * smoothstep(.08f,.32f,facing) : 0.f;
        float4 t = ReliefTrace(pair & 65535u, uv, lod, ray, amount);
        float4 snow = ReliefSample(pair >> 16u, uv, lod);
        float2 slope = (t.rg * 2.f - 1.f) * 1.24f - ridge.yz;
        float3 g = float3(slope.x, 0.f, slope.y);
        surface.normal = normalize(N + (g - dot(g,N)*N)*weight);
        float hollow = smoothstep(-.07f, .41f, -ridge.x) * weight;
        // Dark holes in the coarse rock layer and exposed minerals in
        // the scanned powder must not read as pits in a thick deposit.
        float3 grain = max(float3(.52f,.58f,.66f), snow.rgb);
        surface.albedo = lerp(surface.albedo, grain, .32f*weight)
                       * (1.f - hollow * float3(.46f, .27f, .024f));
        surface.roughness = lerp(surface.roughness, snow.a, weight);
        surface.ambientVisibility = lerp(surface.ambientVisibility, t.a, weight)
                                  * (1.f - .12f*hollow);
    }
}
