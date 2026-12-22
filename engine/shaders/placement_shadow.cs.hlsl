// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// One workgroup per tile and sun cascade or reflected view. The verdict mask
// and prototype counters live only inside the group (12 KiB at maximum
// tile size). Only visible indices and complete indirect commands survive.
#define PLACEMENT_INSTANCED_PASS
#include "common.hlsli"
#include "placement_cull.hlsli"

#define PLACEMENT_AUX_VIEWS 5
#define SHADOW_THREADS 128
struct ShadowIndices { uint v[2 * PLACEMENT_AUX_VIEWS * PLACEMENT_MAX_TILE_INSTANCES]; };
struct ShadowCommands { PlacementIndirectCmd c[PLACEMENT_AUX_VIEWS * PLACEMENT_MAX_PROTOS]; };

// Mirrors PlacementWorldRuntime::ShadowTile and ShadowPush.
struct ShadowTile {
    uint64_t instances, count, visible, indirect, alive, roots;
    float4 canopyBounds;
};
struct ShadowPush {
    uint64_t tiles;
    GPU_PTR_READ(RenderViewBuffer) renderViews;
    GPU_PTR_READ(PlacementProtoTableBuffer) protoTable;
    float3 camPos;
    uint protoCount;
    uint viewBase, cascadeCount, mirrorView, flags;
    float snowLine, contactReach;
    float2 contactEye;
};
GPU_PUSH(ShadowPush, pc);

groupshared uint mask[PLACEMENT_MAX_TILE_INSTANCES / PLACEMENT_MASK_BITS];
groupshared uint bins[PLACEMENT_MAX_PROTOS];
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

[numthreads(SHADOW_THREADS, 1, 1)]
void mainCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    ShadowTile tile = GPU_PTR_READ(ShadowTile)(pc.tiles + uint64_t(group.x) * 64u).Get();
    const float4 canopyBounds = tile.canopyBounds;
    const uint capacity = GPU_PTR_READ(PlacementCountBuffer)(tile.count).Get().capacity;
    uint live = min(GPU_PTR_READ(PlacementCountBuffer)(tile.count).Get().count, capacity);
    const uint slice = group.y;
    const uint view = slice < pc.cascadeCount ? pc.viewBase + slice : pc.mirrorView;
    // A rejected slice must still clear all its indirect commands.
    if (live && canopyBounds.z > 0. && (pc.flags & PLACEMENT_CULL_FRUSTUM)
        && !ShadowColumnVisible(view, canopyBounds))
        live = 0;
    for (uint word = lane; word < (live + 31) / 32; word += SHADOW_THREADS)
        mask[word] = 0;
    if (lane < PLACEMENT_CROWN_BINS)
        crownTier[lane] = 0;
    for (uint p = lane; p < pc.protoCount; p += SHADOW_THREADS)
        bins[p] = 0;
    GroupMemoryBarrierWithGroupSync();

    for (uint slot = lane; slot < live; slot += SHADOW_THREADS) {
        [branch] if (tile.alive != 0) {
            if (GPU_PTR_READ(PlacementFlag2Buffer)(tile.alive).Get().v[slot].y == 0)
                continue;
        }
        PlacementRenderInstance inst = GPU_PTR_READ(PlacementInstanceBuffer)(tile.instances).Get().items[slot];
        const uint3 draws = PlacementDrawBins(inst, pc.protoCount, pc.flags, pc.camPos);
        inst.position.y = PlacementRootY(tile.roots, slot, inst.position.y);
        const PlacementProtoRow row = pc.protoTable.Get().rows[draws.x];
        if (PlacementInstanceVisible(pc.renderViews, view, pc.flags,
                                     row, pc.camPos, inst)) {
            InterlockedOr(mask[slot / 32], 1u << (slot % 32));
            if (draws.x < PLACEMENT_CROWN_BINS && (row.seasonal.x || draws.z)) {
                uint tier = PlacementCrownTier(inst, pc.snowLine, pc.contactReach, pc.contactEye);
                InterlockedMax(crownTier[draws.x], tier);
                if (draws.z && draws.y < PLACEMENT_CROWN_BINS)
                    InterlockedMax(crownTier[draws.y], tier);
            }
            InterlockedAdd(bins[draws.x], 1u);
            if (draws.z) InterlockedAdd(bins[draws.y], 1u);
        }
    }
    GroupMemoryBarrierWithGroupSync();

    // Convert counts to append cursors. Rewrite zero-count commands too,
    // so a newly empty cascade cannot replay last frame's residents.
    if (lane == 0) {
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
            GPU_PTR_WRITE(ShadowCommands)(tile.indirect).Get().c[slice * PLACEMENT_MAX_PROTOS + proto] = cmd;
            bins[proto] = offset;
            offset += cmd.instanceCount;
        }
    }
    GroupMemoryBarrierWithGroupSync();

    for (uint slot = lane; slot < live; slot += SHADOW_THREADS) {
        if ((mask[slot / 32] & (1u << (slot % 32))) == 0)
            continue;
        const uint3 draws = PlacementDrawBins(
            GPU_PTR_READ(PlacementInstanceBuffer)(tile.instances).Get().items[slot],
            pc.protoCount, pc.flags, pc.camPos);
        uint stride = capacity * ((pc.flags & PLACEMENT_CULL_CANOPY_LODS) != 0u ? 2u : 1u);
        [unroll] for (uint j = 0; j < 2; ++j) {
            if (j == 0 || draws.z) {
                uint index;
                InterlockedAdd(bins[draws[j]], 1u, index);
                GPU_PTR_WRITE(ShadowIndices)(tile.visible).Get().v[slice * stride + index]
                    = PlacementVisibleSlot(slot, draws.z, j);
            }
        }
    }
}
