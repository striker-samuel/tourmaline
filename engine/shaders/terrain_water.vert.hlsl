// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#define TERRAIN_WATER
#include "common.hlsli"
#include "environment.hlsli"
#include "terrain_push.hlsli"
#include "world_palette.hlsli"

#include "terrain_grain.hlsli"
#include "procedural_surface.hlsli"

// Sample the same resident paint grid as the water material. Adjacent
// segments evaluate identical weights at a shared crossing.
float4 ShorePaint(float2 uv)
{
    uint n = pcT.blocksPerAxis;
    float2 grid = saturate(uv) * n;
    uint2 cell = min(uint2(grid),n-1u);
    TerrainPatch patch = pcT.patches.Get().items[cell.y*n+cell.x];
    uint row = patch.grid & 255u;
    float2 coord = (grid-cell)*(row-1u);
    uint2 ij = min(uint2(coord),row-2u);
    uint i = ij.y*row+ij.x;
    float2 t = coord-ij;
    uint4 shift = uint4(0,8,16,24);
    float4 a = (patch.samples.Get().data[i].y >> shift) & 255u;
    float4 b = (patch.samples.Get().data[i+1u].y >> shift) & 255u;
    float4 c = (patch.samples.Get().data[i+row].y >> shift) & 255u;
    float4 d = (patch.samples.Get().data[i+row+1u].y >> shift) & 255u;
    return lerp(lerp(a,b,t.x),lerp(c,d,t.x),t.y)/255.f;
}

struct WaterOut {
    float4 pos : SV_Position;
    [[vk::location(0)]] float3 worldPos : TEXCOORD0;
    [[vk::location(1)]] nointerpolation float3 skyScale : TEXCOORD1;
    [[vk::location(2)]] float4 deep : TEXCOORD2;
    [[vk::location(3)]] float4 shallows : TEXCOORD3;
    [[vk::location(4)]] float4 river : TEXCOORD4;
    [[vk::location(5)]] float4 flow : TEXCOORD5;
};

WaterOut mainVS(uint vertex : SV_VertexID, uint block : SV_InstanceID)
{
    // Adjacent blocks compute identical shared corners, even at 40 km.
    const uint2 corners[6] = {uint2(0,0), uint2(1,0), uint2(0,1),
                              uint2(0,1), uint2(1,0), uint2(1,1)};
    WaterOut o;
    o.river = 0;
    o.flow = 0;
    const uint n = pcT.blocksPerAxis;
    const uint cells = pcT.waterCells;
    const uint side = max(1u, cells);
    const float2 origin = float2(pcT.originX, pcT.originZ);
    const float pitch = pcT.blockSize / float(side);
    float y = pcT.waterLevel;
    float2 xz;
    uint2 sampleCoord;
    // TerrainShoreline emits only sea-level crossings. Four indexed
    // corners reuse the same pair of endpoints without a CPU contour walk.
    [branch] if (pcT.waterModel == WATER_SWASH)
    {
        float3 camera = pcT.frameUniforms.Get().cameraPos.xyz;
        float2 eye = camera.xz;
        const uint span = side;
        const float spacing = 8.f;
        uint2 corner = uint2(vertex & 1u, vertex >> 1u);
        uint i = 8u + 4u * block + 2u * corner.x;
        float2 crossing = asfloat(uint2(pcT.draws.Get().words[i], pcT.draws.Get().words[i + 1u]));
        // Shared gradient at the contour keeps the seaward edge connected.
        float2 uv = (crossing - origin) * pcT.invWorldSize;
        // Smooth over the width of a breaker to limit ribbon folds in coves.
        float2 dp = float2(2.f * spacing * pcT.invWorldSize, 0);
        float2 slope = float2(
            TerrainHeight01(pcT.atlasSlot, saturate(uv+dp)) - TerrainHeight01(pcT.atlasSlot, saturate(uv-dp)),
            TerrainHeight01(pcT.atlasSlot, saturate(uv+dp.yx)) - TerrainHeight01(pcT.atlasSlot, saturate(uv-dp.yx)));
        float2 outward = -slope * rsqrt(max(dot(slope,slope),1e-14f));
        // Shared crossings have identical width and direction. Keep the
        // waterline at 1/9 of each strip even as its width changes.
        SurfaceLayer layer = vk::RawBufferLoad<SurfaceLayer>(pcT.surfaceAddress);
        float4 shape = layer.shape;
        float weight = SurfaceWeight(layer,ShorePaint(uv),float3(crossing.x,y,crossing.y));
        float reach = 1.f + shape.y * TerrainGrain(crossing, 0, 38.f, float2(.8f,.6f)).x;
        xz = crossing + outward * (reach * shape.x * (float(corner.y) - 1.f/9.f));
        float distance = length(float3(crossing - eye, y - camera.y));
        float radius = (.5f * span - 2.f) * spacing;
        o.river = float4(crossing, corner.y, 1.f - smoothstep(.72f * radius, radius, distance));
        o.river.w *= weight * shape.w;
        o.flow = float4(layer.tint.rgb,shape.z);
        o.worldPos = float3(xz.x, y + .025f, xz.y);
        o.deep = o.shallows = 0;
        o.skyScale = 0;
        float4x4 vp = pcT.frameUniforms.Get().viewProj;
        if (pcT.mainRenderView < MAX_RENDER_VIEWS)
            vp = pcT.renderViews.Get().views[pcT.mainRenderView].m_viewProjectionMatrix;
        o.pos = mul(vp, float4(o.worldPos,1));
        return o;
    }
    [branch]
    if (pcT.waterModel == WATER_RIVER)
    {
        RiverSegment segment = pcT.rivers.Get().items[block];
        uint2 corner = corners[vertex];
        RiverSection section = segment.a;
        if (corner.y != 0u)
            section = segment.b;
        float2 across = section.acrossGradeParam.xy;
        float bank = float(corner.x) * 2.0f - 1.0f;
        xz = section.centerDistance.xz + bank * across;
        y = section.centerDistance.y;
        sampleCoord = uint2(round(clamp((xz - origin) / pitch, 0.0f, float(n * side))));
        // The UV distance is continuous around bends. Authoring order
        // defines the downstream direction even on level stretches.
        o.river = float4(bank * length(across), section.centerDistance.w,
                         segment.a.acrossGradeParam.w, segment.b.acrossGradeParam.w);
        o.flow = float4(normalize(float2(across.y, -across.x)), section.acrossGradeParam.z, bank);
    }
    else if (block < n * n)
    {
        uint2 grid = uint2(block % n, block / n);
        uint2 coord = cells == 0u ? corners[vertex % 6u]
                                  : uint2(vertex % (side + 1u), vertex / (side + 1u));
        sampleCoord = grid * side + coord;
        xz = origin + float2(sampleCoord) * pitch;
    }
    else
    {
        // Extrude the perimeter past the camera frustum. Keep its sample
        // coordinates on the last row of the painted palette.
        const uint id = block - n * n;
        uint2 corner = corners[vertex % 6u];
        float2 extent;
        if (id < 4u * n)
        {
            uint edge = id / n;
            uint along = (id % n) * side + vertex / 6u + corner.x;
            uint at = (edge & 1u) * n * side;
            float outward = (edge & 1u) ? 1.0f : -1.0f;
            sampleCoord = edge < 2u ? uint2(at, along) : uint2(along, at);
            extent = (edge < 2u ? float2(outward, 0) : float2(0, outward)) * float(corner.y);
        }
        else
        {
            uint index = id - 4u * n;
            uint2 high = uint2(index & 1u, index >> 1u);
            sampleCoord = high * n * side;
            extent = (float2(high) * 2.0f - 1.0f) * float2(corner);
        }
        xz = origin + float2(sampleCoord) * pitch + extent * 200000.0f;
    }
    float3 weights = float3(1,0,0);
    [branch]
    if (cells != 0u)
    {
        uint2 root = min(sampleCoord / side, n - 1u);
        uint2 ij = sampleCoord - root * side;
        uint index = ij.y * (side + 1u) + ij.x;
        uint mask = pcT.patches.Get().items[root.y * n + root.x].samples.Get().data[index].y;
        weights = PaletteWeights(float2(mask & 255u, (mask >> 16u) & 255u) / 255.0f);
    }
    o.deep = WorldPaletteSample(pcT.frameUniforms, PALETTE_WATER, weights, float4(0.013,0.093,0.115,1));
    o.shallows = WorldPaletteSample(pcT.frameUniforms, PALETTE_SHALLOWS, weights, float4(0.23,0.22,0.14,1));
    float3 unusedFog;
    o.skyScale = EnvCameraSky(pcT.frameUniforms.Get(), unusedFog);
    o.worldPos = float3(xz.x, y, xz.y);
    float4x4 vp = pcT.frameUniforms.Get().viewProj;
    if (pcT.mainRenderView < MAX_RENDER_VIEWS)
        vp = pcT.renderViews.Get().views[pcT.mainRenderView].m_viewProjectionMatrix;
    o.pos = mul(vp, float4(o.worldPos, 1));
    return o;
}
