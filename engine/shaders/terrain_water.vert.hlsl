// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#define TERRAIN_NOPC
#define TERRAIN_WATER
#include "common.hlsli"
#include "environment.hlsli"
#include "terrain_push.hlsli"
#include "terrain_water_palette.hlsli"

#include "terrain_swash.hlsli"
#include "procedural_surface.hlsli"

struct WaterOut {
    float4 pos : SV_Position;
    [[vk::location(0)]] float4 worldInlet : TEXCOORD0; // world position, incoming aeration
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
    const uint cells = pcT.waterCells & 65535u;
    const uint side = max(1u, cells);
    const float2 origin = float2(pcT.originX, pcT.originZ);
    const float pitch = pcT.blockSize / float(side);
    float y = pcT.waterLevel;
    float inlet = 0.f;
    float2 xz;
    uint2 sampleCoord;
    // The entire swash grid reuses one pair of GPU contour endpoints.
    [branch] if (pcT.waterModel == WATER_SWASH)
    {
        float3 camera = pcT.frameUniforms.Get().cameraPos.xyz;
        uint along = (pcT.waterCells >> 16u) & 255u;
        uint across = pcT.waterCells >> 24u;
        uint2 corner = uint2(vertex % (along + 1u), vertex / (along + 1u));
        float band = float(corner.y) / float(across);
        uint i = 8u + 4u * block;
        float2 a = asfloat(uint2(pcT.draws.Get().words[i], pcT.draws.Get().words[i + 1u]));
        float2 b = asfloat(uint2(pcT.draws.Get().words[i+2u], pcT.draws.Get().words[i+3u]));
        float2 crossing = corner.x == along ? b : lerp(a,b,float(corner.x) / float(along));
        float2 uv = (crossing - origin) * pcT.invWorldSize;
        SurfaceLayer layer = vk::RawBufferLoad<SurfaceLayer>(pcT.surfaceAddress);
        float weight = SurfaceWeight(layer,ShorePaint(uv),float3(crossing.x,y,crossing.y));
        SwashProfile profile = SwashAt(crossing, uv, camera, y, pcT.invWorldSize,
            pcT.baseY, pcT.range, pcT.atlasSlot, layer.shape.xyz, pcT.frameUniforms.Get().time);
        SwashPoint wavePoint = SwashSample(profile, y, band);
        float radius = (.5f * side - 2.f) * SwashSpacing;
        float opacity = (1.f-smoothstep(.72f*radius, radius, profile.eyeDistance)) * weight * layer.shape.w;
        o.river = float4(profile.outward, band, opacity);
        o.flow = float4(layer.tint.rgb,layer.shape.z);
        o.worldInlet = float4(wavePoint.position, 0.f);
        o.deep = float4(wavePoint.crest,profile.breakage,profile.strength,profile.runup);
        o.shallows = float4(wavePoint.wave,wavePoint.rise,wavePoint.phaseCos,profile.width);
        o.skyScale = 0;
        o.pos = TerrainClipPosition(o.worldInlet.xyz, 0);
        return o;
    }
    [branch]
    if (pcT.waterModel == WATER_RIVER)
    {
        RiverSegment segment = pcT.rivers.Get().items[block];
        bool fine = vertex >= 6u;
        uint across = (pcT.waterCells >> 16) & 255u;
        uint along = pcT.waterCells >> 24;
        float2 st;
        if (fine)
        {
            uint index = vertex - 6u;
            st = float2(index % (across+1u), index / (across+1u)) / float2(across,along);
        }
        else
            st = float2(corners[vertex]);
        float3 water = RiverSurface(segment, st, o.flow, o.river);
        inlet = RiverInletWeight(segment, st.y);
        xz = water.xz;
        y = water.y;
        sampleCoord = 0;
        if (fine)
        {
            FrameUniforms frame = pcT.frameUniforms.Get();
            float d = distance(frame.cameraPos, float3(xz.x,y,xz.y));
            float strength = RiverStrength(o.flow.z, d);
            // Long, broken transverse ridges, with identical positions
            // and time in depth and colour. At the ends of the run the
            // shared cross section has zero displacement on both sides.
            y += strength * RiverBore(o.river.xy,0.f,frame.time*o.river.z).x;
        }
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
    if (cells != 0u && pcT.waterModel != WATER_RIVER)
    {
        uint2 root = min(sampleCoord / side, n - 1u);
        uint2 ij = sampleCoord - root * side;
        uint index = ij.y * (side + 1u) + ij.x;
        uint mask = pcT.patches.Get().items[root.y * n + root.x].samples.Get().data[index].y;
        weights = PaletteWeights(float2(mask & 255u, (mask >> 16u) & 255u) / 255.0f);
    }
    WaterPalette(weights, y, o.deep, o.shallows);
    float3 unusedFog;
    o.skyScale = EnvCameraSky(pcT.frameUniforms.Get(), unusedFog);
    o.worldInlet = float4(xz.x, y, xz.y, inlet);
    o.pos = TerrainClipPosition(o.worldInlet.xyz, 0);
    return o;
}
