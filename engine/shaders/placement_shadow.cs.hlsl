// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// One workgroup per tile and camera, sun cascade or reflected view.
// The visibility mask and prototype counters stay in workgroup memory.
#define PLACEMENT_INSTANCED_PASS
#include "common.hlsli"
#ifdef PLACEMENT_BATCH
#include "gfxfilter.hlsli"
#endif
#include "placement_cull.hlsli"
#include "vegetation_bounds.hlsli"
#include "placement_batch.hlsli"
#ifdef PLACEMENT_BATCH
#include "placement_hiz.hlsli"
#define BIN_COUNT PLACEMENT_BATCH_BINS
#define SHADOW_THREADS 256
#else
#define BIN_COUNT PLACEMENT_MAX_PROTOS
#define SHADOW_THREADS 128
#endif
struct ShadowCommands { PlacementIndirectCmd c[5 * PLACEMENT_MAX_PROTOS]; };

// Mirrors PlacementWorldRuntime::ShadowTile and ShadowPush.
struct ShadowPush {
    uint64_t tiles;
    GPU_PTR_READ(RenderViewBuffer) renderViews;
    GPU_PTR_READ(PlacementProtoTableBuffer) protoTable;
    float3 camPos;
    uint protoCount;
    uint viewBase, cascadeCount, mirrorView, flags;
    float snowLine, contactReach;
    float2 contactEye;
#ifdef PLACEMENT_BATCH
    GPU_PTR_READ(HzbBuffer) hiz;
    uint hizInfo;
    float padding;
    uint64_t verdicts;
    float4 prototypeY[4]; // two min/max pairs per vector
    float minHeightPixels;
    uint rows;
    float2 mirrorXZ;
    float mirrorY;
    uint receiverOffset; // byte offset from the tile-table tail, zero when inactive
#endif
};
GPU_PUSH(ShadowPush, pc);

groupshared uint mask[PLACEMENT_MAX_TILE_INSTANCES / PLACEMENT_MASK_BITS];
groupshared uint bins[BIN_COUNT];
groupshared uint crownTier[PLACEMENT_CROWN_BINS];

// Intersect the expanded tile column with this view's half-spaces.
// Trees can move vertically when the terrain LOD changes. Leave Y unbounded
// and reject only if no common height satisfies all six planes.
bool ShadowColumnVisible(uint view, float4 canopyBounds)
{
    float lo = -3.e38, hi = 3.e38;
    [unroll] for (uint p = 0; p < 6; ++p) {
        float4 plane = pc.renderViews.Get().views[view].m_viewPlanes[p];
        float support = dot(plane.xz, canopyBounds.xy) + plane.w
                      + dot(abs(plane.xz), canopyBounds.zw) + .05;
        if (plane.y > 0.)
            lo = max(lo, -support / plane.y);
        else if (plane.y < 0.)
            hi = min(hi, -support / plane.y);
        else if (support < 0.)
            return false;
    }
    return lo <= hi;
}

#ifdef PLACEMENT_BATCH
// Histogram each camera draw independently. Pad the row so adjacent
// prototype lanes can scan the same column without sharing one LDS bank.
static const uint DepthBuckets = 32u;
groupshared uint depthOffsets[BIN_COUNT][DepthBuckets + 1u];

uint CameraBucket(float3 position)
{
    // One exponent and the high mantissa bit give four intervals per
    // doubling of distance. Start at 2 m (16 eighth-metres), saturate
    // the tails. Use the same uncorrected pivot as PlacementDrawBins.
    uint d2 = PlacementDistanceSquared(position, pc.camPos);
    const uint start = asuint(256.f) >> 22u;
    uint key = asuint(float(d2)) >> 22u;
    return min(max(key, start) - start, DepthBuckets - 1u);
}

groupshared uint tileVerdict;
groupshared uint tileInside;
groupshared uint tileFar;
groupshared uint receiverCount;
groupshared float4 receiverPlanes[12];

// PCF receivers swept toward the sun. Never cull against the unswept
// camera frustum: a tree behind the camera can still shadow a visible bank.
// The bare near and reduced meshes share a prototype sphere. Allow the
// root bend (1.5) and maximum wind offset (.25) in local units. Cards,
// seasonal geometry and ground contacts retain the full pivot bound.
bool CanReachReceiver(PlacementRenderInstance inst, float4 bounds, uint3 draws)
{
    if (!receiverCount || !(pc.padding > 0.f) || !(bounds.w > 0.f) || !(inst.scale.x > 0.f))
        return true;
    const uint solid = pc.protoCount / 3u * 2u;
    const bool card = draws.x >= solid || (draws.z && draws.y >= solid);
    const bool contact = pc.contactReach > 0.f &&
                         all(abs(inst.position.xz - pc.contactEye) <= pc.contactReach + 5.66f * inst.scale.x);
    float3 relative = inst.position - pc.camPos;
    float radius = pc.padding + VegetationWindLimit * inst.scale.x;
    if ((pc.flags & PLACEMENT_CULL_CANOPY_LODS) == 0u) {
        // Static prototypes have no wind or contact displacement.
        relative += mul(PlacementQuatMatrix(inst.rotation), bounds.xyz) * inst.scale.x;
        radius = bounds.w * inst.scale.x;
    } else if (!card && !contact &&
               PlacementCrownTier(inst, pc.snowLine, pc.contactReach, pc.contactEye) == 0u) {
        relative += mul(PlacementQuatMatrix(inst.rotation), bounds.xyz) * inst.scale.x;
        radius = (bounds.w + (CanopyRootDrop + VegetationWindLimit)) * inst.scale.x;
    }
    for (uint j = 0; j < receiverCount; ++j) {
        float4 p = receiverPlanes[j];
        float d = dot(p.xyz, relative) + p.w;
        float slack = .02f + 2.e-6f * (abs(d) + radius + 1.f);
        if (d < -(radius + slack))
            return false;
    }
    return true;
}
groupshared uint tiny;
struct TileVerdict { uint code, live, tinyCount, pad; };
struct RootRange { uint low, high; };

// Project the unpadded authored height after scale and grounding. Canopy
// rotations are yaw only. Shadows have their own texel and caster policy.
bool BelowHeightThreshold(uint view, PlacementRenderInstance inst)
{
    if (pc.minHeightPixels <= 0.f || inst.prototypeId >= 8u)
        return false;
    RenderView v = pc.renderViews.Get().views[view];
    if ((v.m_renderViewFlags & RENDERVIEW_FLAG_SHADOW_CASCADE) || any(v.m_renderTargetSize.xy <= 0.f))
        return false;
    float4 pair = pc.prototypeY[inst.prototypeId >> 1u];
    float2 y = ((inst.prototypeId & 1u) ? pair.zw : pair.xy) * inst.scale.x;
    if (!(y.y > y.x))
        return false;
    float4 a = mul(v.m_viewProjectionMatrix, float4(inst.position + float3(0, y.x, 0), 1));
    float4 b = mul(v.m_viewProjectionMatrix, float4(inst.position + float3(0, y.y, 0), 1));
    if (!(min(a.w, b.w) > 1.e-6f) || a.z >= a.w || b.z >= b.w)
        return false;
    float2 pixels = (b.xy / b.w - a.xy / a.w) * (.5f * v.m_renderTargetSize.xy);
    return dot(pixels, pixels) < pc.minHeightPixels * pc.minHeightPixels;
}

float RootHeight(uint key)
{
    return asfloat(key ^ ((key & 0x80000000u) ? 0x80000000u : 0xffffffffu));
}

// Only the camera or mirror can consume their respective depth pyramid.
bool HasDepth(uint view)
{
    return pc.hizInfo && (pc.mirrorView == 0xffffffffu || view == pc.mirrorView);
}

float3 DepthEye(uint view)
{
    return view == pc.mirrorView ? float3(pc.mirrorXZ.x, pc.mirrorY, pc.mirrorXZ.y) : pc.camPos;
}

// One conservative hull per resident tile, including the paint halo's
// terrain samples, any displaced roots and all rotated, scaled prototypes.
// 0 keeps the tile, 1 rejects it by frustum, 2 by current terrain depth.
uint ClassifyTile(ShadowTile tile, uint view)
{
    if (tile.canopyBounds.z <= 0.f)
        return 0;
    float2 y = tile.heightRange;
    if (tile.resolvedRange) {
        RootRange range = GPU_PTR_READ(RootRange)(tile.resolvedRange).Get();
        y.x = min(y.x, RootHeight(range.low));
        y.y = max(y.y, RootHeight(range.high));
    }
    if (!all(isfinite(y)) || y.x > y.y)
        return 0;
    float3 center = float3(tile.canopyBounds.x, (y.x + y.y) * .5f, tile.canopyBounds.y);
    float3 halfSize = float3(tile.canopyBounds.z, (y.y - y.x) * .5f + pc.padding,
                             tile.canopyBounds.w) + .05f;
    if (pc.flags & PLACEMENT_CULL_FRUSTUM) {
        bool inside = true;
        [unroll] for (uint i = 0; i < 6; ++i) {
            float4 plane = pc.renderViews.Get().views[view].m_viewPlanes[i];
            float d = dot(plane.xyz, center) + plane.w;
            float radius = dot(abs(plane.xyz), halfSize);
            if (d + radius < 0.f)
                return 1;
            inside = inside && d > radius;
        }
        tileInside = inside ? 1u : 0u;
    }
    if (!HasDepth(view))
        return 0;
    GfxHzbCtx ctx;
    ctx.viewProj = pc.renderViews.Get().views[view].m_viewProjectionMatrix;
    ctx.eye = DepthEye(view);
    ctx.width = pc.hizInfo & 0x3fffu;
    ctx.height = (pc.hizInfo >> 14u) & 0x3fffu;
    ctx.mips = pc.hizInfo >> 28u;
    ctx.hzb = pc.hiz;

    // Perspective ratios on a convex box with positive w attain their
    // extrema at corners. Keep near-plane crossings and invalid projections.
    float2 lo = 1.f, hi = -1.f;
    float nearest = 0.f;
    [unroll] for (uint corner = 0; corner < 8; ++corner) {
        float3 side = float3(corner & 1u, (corner >> 1u) & 1u, corner >> 2u) * 2.f - 1.f;
        float4 clip = mul(ctx.viewProj, float4(center + side * halfSize, 1.f));
        if (!(clip.w > 1.e-6f) || clip.z >= clip.w || !all(isfinite(clip)))
            return 0;
        float3 ndc = clip.xyz / clip.w;
        lo = min(lo, ndc.xy);
        hi = max(hi, ndc.xy);
        nearest = max(nearest, ndc.z);
    }
    if (any(hi < lo) || nearest <= 0.f)
        return 0;
    float2 size = float2(ctx.width, ctx.height);
    BoundProjection projected;
    projected.testable = projected.onTarget = true;
    projected.rect.xy = max(0.f, (lo * .5f + .5f) * size - GFX_CULL_GUARD_PX);
    projected.rect.zw = min(size, (hi * .5f + .5f) * size + GFX_CULL_GUARD_PX);
    projected.dNear = nearest;
    return BoundHzbOccluded(projected, ctx) ? 2 : 0;
}
#endif

uint3 TileDrawBins(PlacementRenderInstance inst)
{
#ifdef PLACEMENT_BATCH
    [branch] if (tileFar) {
        uint species = pc.protoCount / 3u;
        return uint3(2u * species + min(inst.prototypeId, species - 1u), 0u, 0u);
    }
#endif
    return PlacementDrawBins(inst, pc.protoCount, pc.flags, pc.camPos);
}

[numthreads(SHADOW_THREADS, 1, 1)]
void mainCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
#ifdef PLACEMENT_BATCH
    uint64_t tail = pc.tiles + pc.rows * PLACEMENT_TILE_BYTES;
    uint task = vk::RawBufferLoad<uint>(tail + (PLACEMENT_BATCH_ROWS + group.x) * 4u);
    // Per-row indices are dense, but commands and view tests keep the
    // original cascade/mirror slot, including holes in that mask.
    const uint visibleSlice = (task >> 3u) & 7u;
    group.xy = uint2(task >> 6u, task & 7u);
#else
    const uint visibleSlice = group.y;
#endif
    ShadowTile tile = GPU_PTR_READ(ShadowTile)(pc.tiles + uint64_t(group.x) * PLACEMENT_TILE_BYTES).Get();
    const float4 canopyBounds = tile.canopyBounds;
    const uint capacity = GPU_PTR_READ(PlacementCountBuffer)(tile.count).Get().capacity;
    uint live = min(GPU_PTR_READ(PlacementCountBuffer)(tile.count).Get().count, capacity);
    const uint slice = group.y;
    const uint view = slice < pc.cascadeCount ? pc.viewBase + slice : pc.mirrorView;
    // A rejected slice must still clear all its indirect commands.
#ifdef PLACEMENT_BATCH
    const bool nearFirst = (pc.flags & PLACEMENT_CULL_NEAR_FIRST) != 0u;
    // HierarchyReceiverHull: 12 float4 planes, count and three padding words.
    // The existing group barrier publishes all planes before the instance loop.
    const bool receiver = slice < pc.cascadeCount && pc.receiverOffset != 0u;
    const uint64_t hull = tail + pc.receiverOffset + slice * 208u;
    if (receiver && lane < 12u)
        receiverPlanes[lane] = vk::RawBufferLoad<float4>(hull + lane * 16u);
    if (lane == 0) {
        receiverCount = 0u;
        if (receiver)
            receiverCount = min(12u, vk::RawBufferLoad<uint>(hull + 192u));
        tileInside = 0;
        // PlacementDrawBins caps scale at 512/256 and the last transition
        // ends by (1536 + 255 + 288) * 2 eighth-metres. A separating
        // horizontal axis suffices regardless of ground correction.
        tileFar = canopyBounds.z > 0.f &&
                  any(abs(canopyBounds.xy - pc.camPos.xz) > canopyBounds.zw + 521.f);
        tileVerdict = live ? ClassifyTile(tile, view) : 0;
        tiny = 0;
    }
    GroupMemoryBarrierWithGroupSync();
    const uint beforeTileTest = live;
    if (tileVerdict)
        live = 0;
#else
    if (live && canopyBounds.z > 0. && (pc.flags & PLACEMENT_CULL_FRUSTUM)
        && !ShadowColumnVisible(view, canopyBounds))
        live = 0;
#endif
    // Lane i owns the same strided sequence in both loops. Transpose the mask so all
    // writes to one word come from a single lane, with consecutive lanes
    // using consecutive banks. No per-tree atomic OR or subgroup assumption.
    for (uint base = 0; base < live; base += SHADOW_THREADS * 32u)
        mask[base / 32u + lane] = 0;
    if (lane < PLACEMENT_CROWN_BINS)
        crownTier[lane] = 0;
#ifdef PLACEMENT_BATCH
    if (nearFirst && live) {
        for (uint p = lane; p < pc.protoCount * DepthBuckets; p += SHADOW_THREADS)
            depthOffsets[p / DepthBuckets][p % DepthBuckets] = 0u;
    }
#endif
    for (uint p = lane; p < pc.protoCount; p += SHADOW_THREADS)
        bins[p] = 0;
    GroupMemoryBarrierWithGroupSync();

    for (uint slot = lane; slot < live; slot += SHADOW_THREADS) {
        [branch] if (tile.alive != 0) {
            if (GPU_PTR_READ(PlacementFlag2Buffer)(tile.alive).Get().v[slot].y == 0)
                continue;
        }
        PlacementRenderInstance inst = GPU_PTR_READ(PlacementInstanceBuffer)(tile.instances).Get().items[slot];
        const uint3 draws = TileDrawBins(inst);
#ifdef PLACEMENT_BATCH
        const float3 pivot = inst.position;
#endif
        inst.position.y = PlacementRootY(tile.roots, slot, inst.position.y);
        const PlacementProtoRow row = pc.protoTable.Get().rows[draws.x];
        uint flags = pc.flags;
#ifdef PLACEMENT_BATCH
        if (tileInside)
            flags &= ~PLACEMENT_CULL_FRUSTUM;
#endif
        if (PlacementInstanceVisible(pc.renderViews, view, flags,
                                     row, pc.camPos, inst)) {
#ifdef PLACEMENT_BATCH
            if (!CanReachReceiver(inst, row.bounds, draws))
                continue;
            if (BelowHeightThreshold(view, inst)) {
                if (pc.verdicts)
                    InterlockedAdd(tiny, 1u);
                continue;
            }
            if (HasDepth(view) && row.bounds.w > 0.0f &&
                PlacementOccluded(pc.renderViews, view, DepthEye(view), pc.hizInfo, pc.hiz, row, inst))
                continue;
#endif
            mask[slot / (SHADOW_THREADS * 32u) * SHADOW_THREADS + lane] |=
                1u << ((slot / SHADOW_THREADS) & 31u);
            if (draws.x < PLACEMENT_CROWN_BINS && (row.seasonal.x || draws.z)) {
                uint tier = PlacementCrownTier(inst, pc.snowLine, pc.contactReach, pc.contactEye);
                InterlockedMax(crownTier[draws.x], tier);
                if (draws.z && draws.y < PLACEMENT_CROWN_BINS)
                    InterlockedMax(crownTier[draws.y], tier);
            }
#ifdef PLACEMENT_BATCH
            if (nearFirst) {
                uint key = CameraBucket(pivot);
                InterlockedAdd(depthOffsets[draws.x][key], 1u);
                if (draws.z) InterlockedAdd(depthOffsets[draws.y][key], 1u);
            }
#endif
            InterlockedAdd(bins[draws.x], 1u);
            if (draws.z) InterlockedAdd(bins[draws.y], 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // Convert counts to append cursors. Rewrite zero-count commands too,
    // so a newly empty cascade cannot replay last frame's residents.
    if (lane == 0) {
#ifdef PLACEMENT_BATCH
        if (pc.verdicts) {
            uint64_t dest = pc.verdicts + (group.y * PLACEMENT_BATCH_ROWS + group.x) * 16u;
            GPU_PTR_WRITE(TileVerdict)(dest).Get().code = tileVerdict;
            GPU_PTR_WRITE(TileVerdict)(dest).Get().live = beforeTileTest;
            GPU_PTR_WRITE(TileVerdict)(dest).Get().tinyCount = tiny;
            GPU_PTR_WRITE(TileVerdict)(dest).Get().pad = 0;
        }
#endif
        uint offset = 0;
        for (uint proto = 0; proto < pc.protoCount; ++proto) {
            const PlacementProtoRow row = pc.protoTable.Get().rows[proto];
            PlacementIndirectCmd cmd;
            cmd.indexCount = row.indexCount;
            if (proto < PLACEMENT_CROWN_BINS && row.seasonal.x)
                cmd.indexCount = row.seasonal[crownTier[proto]];
            cmd.firstIndex = row.firstIndex;
            cmd.vertexOffset = row.vertexOffset;
            cmd.firstInstance = offset;
            cmd.instanceCount = bins[proto];
#ifdef PLACEMENT_BATCH
            // A cross-fading canopy may emit two records per source.
            // Static placements have one, just like the scatter below.
            uint stride = capacity * ((pc.flags & PLACEMENT_CULL_CANOPY_LODS) != 0u ? 2u : 1u);
            cmd.firstInstance += (group.x << PLACEMENT_ROW_SHIFT) + visibleSlice * stride;
            GPU_PTR_WRITE(BatchCommands)(tile.indirect).Get().c[slice * BIN_COUNT + proto] = cmd;
#else
            GPU_PTR_WRITE(ShadowCommands)(tile.indirect).Get().c[slice * BIN_COUNT + proto] = cmd;
#endif
            bins[proto] = offset;
            offset += cmd.instanceCount;
        }
    }
    GroupMemoryBarrierWithGroupSync();
#ifdef PLACEMENT_BATCH
    // Both conditions are uniform across this tile and slice. All lanes
    // participate in the barrier before consuming the per-draw cursors.
    if (nearFirst && live) {
        if (lane < pc.protoCount) {
            uint cursor = bins[lane];
            [unroll] for (uint b = 0; b < DepthBuckets; ++b) {
                uint n = depthOffsets[lane][b];
                depthOffsets[lane][b] = cursor;
                cursor += n;
            }
        }
        GroupMemoryBarrierWithGroupSync();
    }
#endif

    for (uint slot = lane; slot < live; slot += SHADOW_THREADS) {
        if ((mask[slot / (SHADOW_THREADS * 32u) * SHADOW_THREADS + lane] &
             (1u << ((slot / SHADOW_THREADS) & 31u))) == 0)
            continue;
        PlacementRenderInstance inst = GPU_PTR_READ(PlacementInstanceBuffer)(tile.instances).Get().items[slot];
        const uint3 draws = TileDrawBins(inst);
#ifdef PLACEMENT_BATCH
        uint key = nearFirst ? CameraBucket(inst.position) : 0u;
#endif
        uint stride = capacity * ((pc.flags & PLACEMENT_CULL_CANOPY_LODS) != 0u ? 2u : 1u);
        [unroll] for (uint j = 0; j < 2; ++j) {
            if (j == 0 || draws.z) {
                uint index;
#ifdef PLACEMENT_BATCH
                if (nearFirst)
                    InterlockedAdd(depthOffsets[draws[j]][key], 1u, index);
                else
#endif
                    InterlockedAdd(bins[draws[j]], 1u, index);
                GPU_PTR_WRITE(BatchIndices)(tile.visible).Get().v[visibleSlice * stride + index]
                    = PlacementVisibleSlot(slot, draws.z, j);
            }
        }
    }
}
