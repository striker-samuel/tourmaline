// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// placement_cull.hlsli — the shared structs for the PR03 visible-
// binning chain (cull -> prefix -> scatter -> drawbuild). The persistent
// 40-byte instances NEVER move per camera frame; only this per-view
// scratch does. DXC-2018 compatible; 32-bit math only.

#ifndef PLACEMENT_CULL_HLSLI
#define PLACEMENT_CULL_HLSLI

#include "placement_common.hlsli"
#include "placement_constraint.hlsli"
#include "renderview.hlsli"
#include "hzb.hlsli"
#include "gpu_platform.hlsli"
#include "terrain_snow.hlsli"

// Must match C++ kPlacementMaxProtos.
#define PLACEMENT_MAX_PROTOS 1024

// Cull flag bits (PlacementCullPush.cullFlags + the VS debug tail).
#define PLACEMENT_CULL_FRUSTUM  1
#define PLACEMENT_CULL_ALIVE    2
#define PLACEMENT_CULL_DISTANCE 4
#define PLACEMENT_CULL_DIAGNOSTIC 8
#define PLACEMENT_CULL_CANOPY_LODS 16
#define PLACEMENT_CULL_DISTANCE_FADE 32
#define PLACEMENT_CULL_NEAR_FIRST 64

// Identical integer decisions in count and scatter, before any render-only
// ground correction. Quantize to 1/8 m, clamp before squaring to avoid overflow.
uint PlacementDistanceSquared(float3 position, float3 eye)
{
    int3 q = int3(clamp((position - eye) * 8.f, -16000.f, 16000.f));
    return uint(q.x * q.x + q.y * q.y + q.z * q.z);
}

// The stable seed spreads transitions within a stand without per-frame noise.
// x = first draw, y = adjacent draw, z = coverage of the adjacent draw.
// A zero weight consumes just one index. The visible buffers for this
// permutation have room for two per source even if the whole tile blends.
uint3 PlacementDrawBins(PlacementRenderInstance inst, uint count, uint flags, float3 eye)
{
    uint id = min(inst.prototypeId, count-1);
    if ((flags & PLACEMENT_CULL_CANOPY_LODS) == 0 || count < 3)
        return uint3(id, id, 0);
    uint species = count / 3;
    id = min(id, species - 1);
    uint d2 = PlacementDistanceSquared(inst.position, eye);
    uint size = uint(clamp(inst.scale.x * 256.f, 64.f, 512.f));
    bool farBand = d2 > 4u * size * 4u * size;
    uint start = farBand ? 1536u + ((inst.stableLow >> 6) & 255u) : 360u + (inst.stableLow & 63u);
    uint lo = (start * size) >> 8u;
    uint hi = ((start + (farBand ? 288u : 80u)) * size) >> 8u;
    uint first = id + (farBand ? species : 0u);
    if (d2 >= hi*hi)
        return uint3(first+species, 0, 0);
    if (d2 <= lo*lo)
        return uint3(first, 0, 0);
    return uint3(first, first+species, max(1u, ((d2-lo*lo)*255u)/(hi*hi-lo*lo)));
}

// Slots are bounded to 65536. Bits 16..23 hold coverage, bit 24 marks
// the incoming tier. A non-fading draw retains the ordinary source index.
uint PlacementVisibleSlot(uint slot, uint fade, uint incoming)
{
    return slot | (fade << 16u) | (incoming << 24u);
}

// Both cull paths and the vertex shader address the persistent source
// slot, before a crossfade duplicates the draw or binning changes order.
float PlacementRootY(uint64_t roots, uint slot, float sourceY)
{
    if (!roots)
        return sourceY;
    return vk::RawBufferLoad<float>(roots + 4u * slot);
}

// The bitpacked cull verdict: one bit per instance slot. Cull sets bits
// with InterlockedOr; scatter reads whole words.
#define PLACEMENT_MASK_BITS 32
struct PlacementMaskBuffer {
    uint w[PLACEMENT_MAX_TILE_INSTANCES / PLACEMENT_MASK_BITS];
};

// Must match C++ PlacementBinsGpu. DXC cannot emit atomics on
// STRUCT-ARRAY members through vk::BufferPointer (ICE: "Trying to
// generate a type that we cannot generate"), so the HLSL side is a FLAT
// word view with named word offsets — layout-identical to the C++ struct
// (counts, offsets, appendNext, total, hizRejected, pad[6], crownTier[16]).
#define PLACEMENT_CROWN_BINS 16
#define PLACEMENT_BINS_CROWN_BASE (3 * PLACEMENT_MAX_PROTOS + 8)
#define PLACEMENT_BINS_WORDS (PLACEMENT_BINS_CROWN_BASE + PLACEMENT_CROWN_BINS)
#define PLACEMENT_BINS_COUNT_BASE 0                     // counts[]
#define PLACEMENT_BINS_OFFSET_BASE PLACEMENT_MAX_PROTOS // offsets[]
#define PLACEMENT_BINS_APPEND_BASE (2 * PLACEMENT_MAX_PROTOS) // appendNext[]
#define PLACEMENT_BINS_TOTAL (3 * PLACEMENT_MAX_PROTOS) // total
#define PLACEMENT_BINS_HIZ_REJECTED (PLACEMENT_BINS_TOTAL + 1)
struct PlacementBinsBuffer { uint v[PLACEMENT_BINS_WORDS]; };

// The per-(slot, view) visible-index list: source instance slots,
// grouped per proto bin (offsets[proto]..offsets[proto]+counts[proto]).
struct PlacementVisibleBuffer { uint v[2 * PLACEMENT_MAX_TILE_INSTANCES]; };

// Must match C++ PlacementIndirectCmd (VkDrawIndexedIndirectCommand —
// the gfxfilter GfxIndirectCmd precedent). The CPU seeds the immutable
// halves (indexCount/firstIndex/vertexOffset) per prototype table;
// drawbuild writes the dynamic halves (instanceCount/firstInstance)
// per frame.
struct PlacementIndirectCmd
{
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};
struct PlacementIndirectBuffer { PlacementIndirectCmd c[PLACEMENT_MAX_PROTOS]; };

// Must match C++ PlacementProtoRow (48 bytes): the cull's conservative
// sphere + species distance and the drawbuild's mesh addressing.
struct PlacementProtoRow
{
    float4 bounds;      // 0  center.xyz, radius.w
    float drawDistance; // 16 (0 = unlimited)
    uint indexCount;    // 20
    uint firstIndex;    // 24
    int vertexOffset;   // 28
    uint4 seasonal;     // 32  optional cumulative index counts
};
struct PlacementProtoTableBuffer { PlacementProtoRow rows[PLACEMENT_MAX_PROTOS]; };

// Must match C++ PlacementCullPush (120 bytes, dx-layout).
struct PlacementCullPush
{
    GPU_PTR_READ(PlacementInstanceBuffer) instances; // 0
    GPU_PTR(PlacementCountBuffer) count;        // 8
    GPU_PTR_WRITE(PlacementMaskBuffer) mask;          // 16
    GPU_PTR_WRITE(PlacementBinsBuffer) bins;          // 24 (flat word view)
    GPU_PTR_READ(PlacementFlag2Buffer) alive;       // 32 (0 = skip)
    GPU_PTR_READ(RenderViewBuffer) renderViews;      // 40
    GPU_PTR_READ(PlacementProtoTableBuffer) protoTable; // 48
    uint renderViewIndex;  // 56
    uint cullFlags;         // 60
    uint protoCount;        // 64
    uint hizInfo;           // 68 width:14, height:14, mip count:4, zero disables
    GPU_PTR_READ(HzbBuffer) hiz; // 72 current camera, reversed-Z MIN
    float3 camPos;          // 80 species-distance origin (per-view CPU data)
    float maxInstanceScale; // 92 radius scaling bound (config.maxScale)
    uint64_t ground;        // 96 per-slot resolved heights, zero keeps the source pose
    float snowLine;         // 104
    float contactReach;     // 108
    float2 contactEye;      // 112  shared by sun, reflection and camera
};

// A bin draws the longest prefix needed by ANY of its visible trees.
// The pivot is decoded from one UNORM byte and therefore never exceeds
// 48 m. Bound both the pivot and a rotated [-4,4] m litter anchor, with
// a margin at each threshold. Exact partial melt stays in the vertex shader.
uint PlacementCrownTier(PlacementRenderInstance inst, float snowLine, float reach, float2 eye)
{
    if (snowLine < 0.f)
        return 3u;
    float s = abs(inst.scale.x);
    float upper = AlpineWeight(snowLine, inst.position.y + 48.f * s);
    if (CrownSnowLoad(upper + .0001f, 1.f) == 0.f)
        return 0u;
    if (CrownSnowLoad(upper + .0001f, .5f) == 0.f)
        return 1u;
    bool nearBed = reach > 0.f && all(abs(inst.position.xz - eye) <= reach + 5.66f * s);
    return nearBed && AlpineWeight(snowLine, inst.position.y) > .1699f ? 3u : 2u;
}

// ---------------------------------------------------------------------------
// The conservative visibility test (the cull kernel): the per-PROTO
// cooked-mesh sphere (center + radius), scaled by the instance's
// uniform scale, transformed by position — never a made-up guard
// factor. Masked grass is treated conservatively (the sphere is the
// bound; alpha-tested cutout stays inside it). camPos comes from the
// push (per-view CPU data — no matrix-column extraction guesswork).
// NOTE: takes the pieces, NOT the push struct by value — DXC ICEs
// ("Trying to generate a type that we cannot generate") on big push
// structs with BufferPointer members as value parameters.
// ---------------------------------------------------------------------------
bool PlacementSphereVisible(
    GPU_PTR(RenderViewBuffer) renderViews, uint view,
    uint cullFlags, float4 protoBound, float protoMaxDist, float3 camPos,
    float3 pos, float3 scale)
{
    const float s = max(scale.x, max(scale.y, scale.z));
    const float r = protoBound.w * s;
    const float3 center = pos + protoBound.xyz * s;
    // Species distance (0 = unlimited): measured to the sphere's NEAR
    // edge (conservative — the bound may keep, never wrongly culls).
    if ((cullFlags & PLACEMENT_CULL_DISTANCE) != 0 && protoMaxDist > 0.0f)
    {
        float d = length(center - camPos) - r;
        if (d > protoMaxDist)
            return false;
    }
    if ((cullFlags & PLACEMENT_CULL_FRUSTUM) != 0)
    {
        [unroll]
        for (uint p = 0; p < 6; ++p)
        {
            float4 plane = renderViews.Get().views[view].m_viewPlanes[p];
            if (dot(plane.xyz, center) + plane.w < -r)
                return false;
        }
    }
    return true;
}

// Match the vertex shader's rotation around the authored prototype pivot.
bool PlacementInstanceVisible(GPU_PTR(RenderViewBuffer) views, uint view, uint flags,
                              PlacementProtoRow row, float3 eye, PlacementRenderInstance inst)
{
    float4 bounds = float4(mul(PlacementQuatMatrix(inst.rotation), row.bounds.xyz), row.bounds.w);
    // Dither thin procedural stands by stable site, before compaction.
    // Camera, depth, reflection and shadow draws use the same threshold.
    // Preserve the near edge of the rotated sphere as the distance metric.
    float limit = row.drawDistance;
    // The view can shorten but never extend the species reach. Shadow and
    // mirror passes use the same camera and stable fade as the main pass.
    const float viewLimit = float(flags >> 16u);
    if (viewLimit > 0.f && (limit <= 0.f || viewLimit < limit)) {
        limit = viewLimit;
        flags |= PLACEMENT_CULL_DISTANCE | PLACEMENT_CULL_DISTANCE_FADE;
    }
    if ((flags & PLACEMENT_CULL_DISTANCE_FADE) && limit > 0.f) {
        float ticket = float(PlacementSplitMix32(inst.stableLow) >> 8u) * (1.f / 16777216.f);
        limit *= .8f + .2f * ticket;
    }
    return PlacementSphereVisible(views, view, flags, bounds, limit,
                                  eye, inst.position, inst.scale);
}

#endif
