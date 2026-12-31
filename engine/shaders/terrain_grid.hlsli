// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#define TERRAIN_NOPC
#include "common.hlsli"
#include "surface_debug.hlsli"
#include "environment.hlsli"
#include "terrain_push.hlsli"
#include "terrain_road.hlsli"
#include "terrain_grain.hlsli"
#include "terrain_snow.hlsli"
#include "canopy_lighting.hlsli"
#include "terrain_stitch.hlsli"
#include "terrain_tracks.hlsli"

struct VSOut
{
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] float3 normal : TEXCOORD1;
    [[vk::location(2)]] float2 reliefSlope : TEXCOORD2;
    [[vk::location(3)]] float4 color : COLOR1;
    [[vk::location(4)]] float2 crownArea : TEXCOORD3;
};

struct TerrainPoint
{
    float3 world;
    float4 paint;
};

float3 TerrainRootRGB(TerrainPatch leaf, uint row, uint2 xy)
{
    uint mask = leaf.samples.Get().data[xy.y * row + xy.x].y;
    return float3((mask >> uint3(0, 8, 16)) & 255u) * (1.0f / 255.0f);
}

// While the detail page streams, reproduce the coarse root triangles on
// the virtual 129-wide grid. Clamp the last vertex to the last valid cell.
float3 TerrainRootColor(TerrainPatch leaf, uint row, uint2 fine)
{
    uint2 origin = uint2(leaf.first % 129u, leaf.first / 129u);
    float2 pos = float2(origin + fine) * ((row - 1u) / 128.0f);
    uint2 cell = min(uint2(pos), row - 2u);
    float2 uv = pos - float2(cell);
    bool upper = uv.x + uv.y > 1.0f;
    if (upper)
        uv = 1.0f - uv;
    float3 a = TerrainRootRGB(leaf, row, cell + (upper ? 1u : 0u));
    float3 b = TerrainRootRGB(leaf, row, cell + uint2(!upper, upper));
    float3 c = TerrainRootRGB(leaf, row, cell + uint2(upper, !upper));
    return a * (1.0f - uv.x - uv.y) + b * uv.x + c * uv.y;
}

TerrainPoint PatchPoint(TerrainPatch leaf, uint2 grid)
{
    uint row = leaf.grid & 255u;
    uint step = (leaf.grid >> 8u) & 255u;
    uint edges = leaf.grid >> 16u;
    grid = TerrainStitch(grid, edges);
    precise float2 xz = leaf.region.xy + float2(grid) * (leaf.region.z / 16.0f);
    uint2 coord = step ? grid * step : grid * (row - 1u) / 16u;
    bool rootPaint = (leaf.grid & TERRAIN_ROOT_PAINT) != 0u;
    if (rootPaint)
        coord = TerrainRootPaintCoord(leaf.first, coord, row);
    uint index = (rootPaint ? 0u : leaf.first) + coord.y * row + coord.x;
    uint2 data = leaf.samples.Get().data[index];
    float y = asfloat(data.x);
    float2 uv = (xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    // Large root grids economise on coarse samples. Both sides of a
    // root boundary must still use identical displacement.
    uint2 pageCoord = coord + uint2(leaf.first % row, leaf.first / row);
    if (rootPaint || row < 17u || (pcT.blocksPerAxis > 64u && (any(pageCoord == 0) || any(pageCoord == 128))))
        y = pcT.baseY + TerrainHeight01(pcT.atlasSlot, uv) * pcT.range;
#ifndef TERRAIN_FAR
    if (!rootPaint && leaf.region.w > 0 && all(grid > 0u) && all(grid < 16u) && any(grid & 1u))
    {
        // A cell is split along the (0,1)-(1,0) diagonal.
        int delta = (int(grid.x & 1u) - int(grid.y & 1u) * int(row)) * int(step);
        float a = asfloat(leaf.samples.Get().data[int(index) - delta].x);
        float b = asfloat(leaf.samples.Get().data[int(index) + delta].x);
        y = lerp(y, (a + b) * 0.5f, leaf.region.w);
    }
#endif
    TerrainPoint p;
    p.world = float3(xz.x, y, xz.y);
    p.paint = float4((data.y >> uint4(0, 8, 16, 24)) & 255u) * (1.0f / 255.0f);
    // Coverage stays categorical at the original nearest sample.
    if (rootPaint)
        p.paint.rgb = TerrainRootColor(leaf, row, grid * step);
    return p;
}

static const uint TERRAIN_REFINED = 1u << 28u;

// The same two bands used in the soil material provide centimetre-scale
// displacement. The gradient here is in metres per metre. Keep stitched
// edges pinned and let the scanned shore break up the low-water contour.
float3 TerrainDisplacement(TerrainPatch leaf, float3 world, float4 paint)
{
    // Only refined leaves reach this function. Fade before the CPU
    // subdivision cutoff, including when the artist reduces its radius.
    float radius = max(leaf.sphere.x, 1.e-5f);
    float dist = length(world - pcT.frameUniforms.Get().cameraPos.xyz);
    float fade = 1.0f - smoothstep(radius * 0.55f, radius, dist);
    float shore = world.y - pcT.waterLevel;
    float dry = smoothstep(.15f, 1.3f, shore);
    fade *= pcT.bankSlots != 0xffffffffu ? smoothstep(-.34f,-.08f,shore) : dry;
    uint edges = (leaf.grid >> 16u) | (leaf.grid >> 20u);
    float2 g = (world.xz - leaf.region.xy) * (16.0f / leaf.region.z);
    if (edges & 1u) fade *= saturate(g.x);
    if (edges & 2u) fade *= saturate(16.0f - g.x);
    if (edges & 4u) fade *= saturate(g.y);
    if (edges & 8u) fade *= saturate(16.0f - g.y);
    [branch] if (fade <= 0.0f)
        return 0;
    float3 a = TerrainGrain(world.xz, 0, 7.1f, float2(0.96f, -0.28f));
    float3 b = TerrainGrain(world.xz, 0, 2.3f, float2(0.28f, 0.96f));
    float3 bed = 0.17f * float3(a.x, a.yz / 7.1f) + 0.10f * float3(b.x, b.yz / 2.3f);
#ifdef TERRAIN_GRASS
    uint powder = pcT.grass.Get().snowSlots;
    uint4 slots = pcT.grass.Get().layers;
    uint64_t trackTable = pcT.grass.Get().tracks;
#else
    uint powder = pcT.reliefSettings.y;
    uint4 slots = pcT.reliefSlots;
    uint64_t trackTable = pcT.tracks;
#endif
    // Resolve only the low-frequency height on the actual subcell grid.
    // The pixel material handles smaller features through POM. Bound the
    // combined displacement by ReliefBound, including the morph apron.
    [branch] if (powder != 0xffffffffu)
    {
        float snowLine = 0.f;
        if (trackTable != 0)
            snowLine = vk::RawBufferLoad<float>(trackTable + 12u);
        float alpine = AlpineWeight(snowLine, world.y);
        float rock = smoothstep(900.f,1440.f,world.y);
        float2 soil = WoodlandSoil(paint.rgb, world.xz, world.y, world.y - pcT.waterLevel);
        float3 w = float3(saturate(1.f-soil.x-soil.y),soil) * (1.f-rock);
        float4 mix = float4(w,rock) * (1.f-alpine);
        const float4 depth = float4(.15f,.12f,.0525f,.21f);
        float spacing = leaf.region.z / 256.f;
        float shift = 0.f;
        [unroll] for (uint j=0u; j<4u; ++j)
        {
            [branch] if (mix[j] > .001f)
            {
                float mip = TerrainLayerMip(1024.f * spacing / AlpinePeriod[j], j);
                float2 uv = j < 3u ? AlpineGroundUV(world.xz, j)
                                    : frac(world.xz / AlpinePeriod[j]);
                float h = textures[NonUniformResourceIndex(slots[j] & 65535u)]
                    .SampleLevel(samplers[0], uv, mip).b;
                shift += mix[j] * depth[j] * (h-.5f);
            }
        }
        if (alpine > .001f)
        {
            float h = textures[NonUniformResourceIndex(powder & 65535u)]
                .SampleLevel(samplers[0], TerrainDriftUV(world.xz, .25f), TerrainLayerMip(256.f * spacing, 4u)).b;
            shift += alpine * .16f * (h-.5f);
        }
        // Preserve the pillow-like undulations in grass and litter.
        bed *= .32f + .44f * (mix.x + mix.z);
        // Raise the snow itself, including depth and motion. The fine
        // wind crust lives in the pixel material. Stop before a coarse
        // grid can alias the long crests and retain the common 14 cm pad.
        [branch] if (alpine > .001f && spacing < .94f)
        {
            float gain = alpine * (1.f-smoothstep(.48f,.94f,spacing));
            bed += gain*SnowRidge(world.xz,0.f);
        }
        // A low cushion carries the root bed between tufts. The same
        // displacement runs for terrain depth, shading and scatter. Fade
        // before the subcell spacing can alias the shape.
        [branch] if (mix.x > .05f && spacing < .78f)
        {
            float3 cushion = MeadowHummock(world.xz);
            float gain = .298f*mix.x*(1.f-smoothstep(.49f,.78f,spacing))
                       * smoothstep(3.f,10.f,shore);
            // Allow more vertical relief between tufts. Compress the
            // shoulders inside the existing cull pad so the crowns do
            // not clip flat. Apply the same derivative to the normal.
            float3 mound = bed + gain*float3(cushion.x-.46f,cushion.yz);
            float k = rsqrt(1.f + (36.f/.298f)*gain*mound.x*mound.x);
            bed = float3(k*mound.x, k*k*k*mound.yz);
        }
        // A windward ramp between the broad heightfield dunes and the
        // centimetre ripples. Use the same slope for the lighting normal.
        // The coarsest grid must never try to resolve a narrow ridge.
        [branch] if (mix.y > .05f && spacing < 1.f)
        {
            const float2 wind = float2(.52f,-.854f);
            float phase = dot(world.xz,wind) * 2.22f + 4.7f*a.x + 1.35f*b.x;
            float2 rate = 2.22f*wind + (4.7f/7.1f)*a.yz + (1.35f/2.3f)*b.yz;
            float s, c;
            sincos(phase,s,c);
            float gain = .097f * smoothstep(.05f,.89f,mix.y) * smoothstep(1.1f,4.2f,shore)
                       * (1.f-smoothstep(.5f,1.f,spacing));
            float3 drift = DuneHummock(a,b);
            float3 wave = float3(s*(1.f-.56f*c),rate*(c-.56f*(c*c-s*s)));
            bed += gain * (.89f*wave + .96f*float3(drift.x-.38f, drift.yz));
        }
        // Displace the gravel shelf with the same filtered heights used
        // for parallax. Grass and loose stones call this routine too.
        [branch] if (pcT.bankSlots != 0xffffffffu)
        {
            float2 riverUV = (world.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
            float river = RiverClearance(riverUV, world.y);
            float gravel = 0.f;
            [branch] if (river < 10.f)
                gravel = AlluvialGravel(river, a.x, b.x) * (1.f - alpine);
            else if (shore < 13.f && paint.r < .56f)
                gravel = CoastalGravel(world.xz, 0.f, paint.r, shore);
            [branch] if (gravel > .001f)
            {
                float h = textures[NonUniformResourceIndex(pcT.bankSlots & 65535u)]
                    .SampleLevel(samplers[0], GravelUV(world.xz), GravelMip(spacing)).b;
                shift = lerp(shift, .32f * (h - .5f), gravel);
                // Wash channels alternate with raised banks of loose stone.
                bed += gravel * .11f * float3(b.x, b.yz / 2.3f);
            }
        }
        bed.x += shift;
        if (abs(bed.x) >= .14f)
            bed.yz = 0.f;
        bed.x = clamp(bed.x,-.14f,.14f);
    }
    [branch] if (dry < 1.f && pcT.bankSlots != 0xffffffffu)
    {
        // Positive only at the water's edge. Never open a dry patch
        // below a culled water block. Keep within the 14 cm culling pad.
        float3 bar = TerrainGrain(world.xz, 0.f, 1.35f, float2(.8f, -.6f));
        float3 lip = .22f * float3(bar.x, bar.yz / 1.35f) + .62f * bed;
        lip.x += .065f;
        if (lip.x <= 0.f || lip.x >= .14f)
            lip.yz = 0.f;
        lip.x = clamp(lip.x, 0.f, .14f);
        bed = lerp(lip, bed, dry);
    }
    // Remove turf cushions on the graded bed. Preserve the same bump
    // field used by physics, independently of the visible soil relief.
#ifdef TERRAIN_GRASS
    uint roadAtlas = pcT.grass.Get().plantGrid >> 16u;
#else
    uint roadAtlas = pcT.reliefSettings.z >> 16u;
#endif
    [branch] if (roadAtlas != 65535u)
    {
        float2 roadUV = (world.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
        float2 road = TerrainRoad(roadAtlas, roadUV);
        [branch] if (road.x < .73f)
        {
            float3 soil = TerrainGrain(world.xz,0.f,.84f,float2(.6f,-.8f));
            float3 clod = TerrainGrain(world.xz,0.f,.31f,float2(.8f,.6f));
            float bend = .033f*soil.x + .019f*clod.x;
            float lane = 1.f-smoothstep(.32f,.53f,road.x + bend);
            float rut = 1.f-smoothstep(.045f,.137f,abs(road.x+bend-.19f));
            float crown = 1.f-smoothstep(.05f,.145f,road.x+.4f*bend);
            float3 loose = .043f*float3(soil.x,soil.yz/.84f) + .019f*float3(clod.x,clod.yz/.31f);
            loose.x += road.y*(.045f*crown-.068f*rut);
            bed = lerp(bed,loose+.16f*bed,lane);
            bed.x = clamp(bed.x,-.14f,.14f);
        }
    }
    return fade * bed;
}

// Subdivide the exact original triangle, including its stitched vertices,
// paint and morph. The shared diagonal is (0,1)-(1,0) at both scales.
// Apply the same track and bump displacement at the mesh vertices for
// both the bed and its attachments. A sample at the interpolated root
// can land above a crest that the coarse triangle never resolved.
float3 TerrainBedOffset(uint64_t tracks, float bumps, float3 world)
{
    float3 offset = TerrainBumps(world.xz, bumps) * smoothstep(.15f, 1.3f, world.y - pcT.waterLevel);
    offset.x -= TerrainTrackSample(tracks, world.xz).x;
    return offset;
}

TerrainPoint DisplacedCorner(TerrainPatch leaf, TerrainPoint a, TerrainPoint b, TerrainPoint c,
                             float2 uv, uint2 cell, bool upper, out float2 extraSlope)
{
    // At a refined-to-ordinary join the neighbour has only the parent
    // endpoints. Snap the extra boundary vertices before evaluating any
    // nonlinear height (bumps, tracks, relief). Interpolating height alone
    // leaves raster T-junctions. Grass uses these same triangle corners.
    uint boundary = (leaf.grid >> 20u) & 15u;
    uint side = upper ? 15u : 0u;
    if (uv.x == 0.f && cell.x == side && (boundary & (upper ? 2u : 1u)))
        uv.y = step(.5f, uv.y);
    if (uv.y == 0.f && cell.y == side && (boundary & (upper ? 8u : 4u)))
        uv.x = step(.5f, uv.x);
    TerrainPoint p;
    precise float3 world = a.world * (1.0f - uv.x - uv.y) + b.world * uv.x + c.world * uv.y;
    p.paint = a.paint * (1.0f - uv.x - uv.y) + b.paint * uv.x + c.paint * uv.y;
    float3 relief = TerrainDisplacement(leaf, world, p.paint);
    world.y += relief.x;
    extraSlope = relief.yz;
    p.world = world;
    return p;
}

TerrainPoint SubcellPoint(TerrainPatch leaf, uint2 cell, uint2 sub, out float2 extraSlope)
{
    bool upper = sub.x + sub.y > 16u;
    float2 uv = float2(upper ? 16u - sub : sub) * (1.0f / 16.0f);
    TerrainPoint a = PatchPoint(leaf, cell + (upper ? 1u : 0u));
    TerrainPoint b = PatchPoint(leaf, cell + uint2(!upper, upper));
    TerrainPoint c = PatchPoint(leaf, cell + uint2(upper, !upper));
    return DisplacedCorner(leaf, a, b, c, uv, cell, upper, extraSlope);
}

#ifndef TERRAIN_GRASS
VSOut mainVS(uint vertex : SV_VertexID, uint instance : SV_InstanceID)
{
    uint id = instance;
    if (pcT.firstVisible != 0u)
        id = pcT.draws.Get().words[pcT.firstVisible + instance];
    TerrainPatch leaf = pcT.patches.Get().items[TerrainParentIndex(id)];
    uint2 grid = uint2(vertex % 17u, vertex / 17u);
    float2 extraSlope = 0;
    TerrainPoint p;
    [branch] if (leaf.grid & TERRAIN_REFINED)
    {
        uint2 cell = uint2(id & 15u, (id >> 4u) & 15u);
        p = SubcellPoint(leaf, cell, grid, extraSlope);
    }
    else
        p = PatchPoint(leaf, grid);
    float2 uv = (p.world.xz - float2(pcT.originX, pcT.originZ)) * pcT.invWorldSize;
    float2 dx = float2(pcT.invAtlasRes, 0.0f);
    float2 slope = float2(
        TerrainHeight01(pcT.atlasSlot, uv + dx) - TerrainHeight01(pcT.atlasSlot, uv - dx),
        TerrainHeight01(pcT.atlasSlot, uv + dx.yx) - TerrainHeight01(pcT.atlasSlot, uv - dx.yx))
        * (0.5f * pcT.range * pcT.invWorldSize / pcT.invAtlasRes);
    float3 world = p.world;
    [branch] if (pcT.tracks != 0)
    {
        float amount = vk::RawBufferLoad<float>(pcT.tracks + 8u);
        float3 bumps = TerrainBedOffset(pcT.tracks, amount, world);
        world.y += bumps.x;
        // The fragment stage samples the full-resolution groove slope.
        extraSlope += bumps.yz;
    }
    VSOut OUT;
    OUT.pos = TerrainClipPosition(world, 0);
    OUT.worldPos = world;
    slope += extraSlope;
    OUT.normal = normalize(float3(-slope.x, 1.0f, -slope.y));
#ifndef TERRAIN_FAR
    // Keep the original half-precision normal used by the near material.
    OUT.normal = f16tof32(f32tof16(OUT.normal));
#endif
    OUT.reliefSlope = extraSlope;
    OUT.color = p.paint;
    // The species field changes over tens of metres. Sample it on the
    // terrain grid, leaving density and the shadow response per pixel.
    // Always include vertices on the unpainted side of a stand boundary.
    OUT.crownArea = 0.f;
    // F5 exits before canopy shading, so its patch-constant index can
    // share this varying. Refined leaves draw 16x16 children. Otherwise
    // the span is 1, 2, 4 or 8 cells. A zero span draws a whole root.
    [branch] if (((pcT.reliefSettings.x >> 8u) & 255u) == 6u ||
                 pcT.frameUniforms.Get().surfaceDebugView == VIEW_LODS)
    {
        uint span = (leaf.grid >> 8u) & 255u;
        OUT.crownArea.x = (leaf.grid & TERRAIN_REFINED) ? 0.f
                        : 1.f + float(firstbithigh(span ? span : 8u));
    }
    else if (pcT.surfaceMode > 1u)
    {
        float2 fallback = float2(pcT.surfaceMode & 65535u, pcT.surfaceMode >> 16u) / 256.f;
        OUT.crownArea = StandCrownArea(pcT.frameUniforms.Get().canopyGround, world.xz, fallback);
    }
    return OUT;
}
#endif
