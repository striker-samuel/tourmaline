// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// One workgroup per material and view. Stable compaction preserves tile
// and prototype order, including both sides of each LOD transition.
#define PLACEMENT_INSTANCED_PASS
#include "common.hlsli"
#include "placement_cull.hlsli"
#include "placement_batch.hlsli"

struct PackPush {
    uint64_t tiles, outputBase;
    uint rows, bins, viewStride, capacity;
    uint64_t geometry;
    uint solidBins, reserved;
};
GPU_PUSH(PackPush, pc);
struct DrawCounts { uint count[2]; };
struct DrawStream { PlacementIndirectCmd cmds[16 * PLACEMENT_BATCH_ROWS]; };
groupshared uint offsets[PLACEMENT_BATCH_ROWS];

[numthreads(PLACEMENT_BATCH_ROWS, 1, 1)]
void mainCS(uint3 group : SV_GroupID, uint lane : SV_GroupIndex)
{
    uint solid = pc.solidBins;
    uint start = group.x ? solid : 0u;
    uint end = group.x ? pc.bins : solid;
    uint64_t base = pc.outputBase + group.y * pc.viewStride;
    uint64_t src = 0;
    uint mask = 0;
    // A CPU-rejected view never rewrote its old commands. Never inspect
    // them, even if another view of this same row survived.
    uint64_t tail = pc.tiles + pc.rows * PLACEMENT_TILE_BYTES;
    if (lane < pc.rows && (vk::RawBufferLoad<uint>(tail + lane * 4u) & (1u << group.y))) {
        src = GPU_PTR_READ(ShadowTile)(pc.tiles + uint64_t(lane) * PLACEMENT_TILE_BYTES).Get().indirect;
        for (uint i = start; i < end; ++i) {
            PlacementIndirectCmd cmd = GPU_PTR_READ(BatchCommands)(src).Get().c[group.y * PLACEMENT_BATCH_BINS + i];
            if (cmd.indexCount && cmd.instanceCount)
                mask |= 1u << i;
        }
    }
    offsets[lane] = countbits(mask);
    GroupMemoryBarrierWithGroupSync();
    if (lane == 0) {
        uint total = 0;
        for (uint i = 0; i < pc.rows; ++i) {
            uint n = offsets[i];
            offsets[i] = total;
            total += n;
        }
        GPU_PTR_WRITE(DrawCounts)(base).Get().count[group.x] = total;
        // A static layer issues just one group. Clear the unused count
        // too so the packed header is fully defined on every flight.
        if (solid == pc.bins)
            GPU_PTR_WRITE(DrawCounts)(base).Get().count[1] = 0u;
    }
    GroupMemoryBarrierWithGroupSync();
    uint cursor = offsets[lane];
    uint64_t dst = base + 16u + start * pc.capacity * 20u;
    while (mask) {
        uint bin = firstbitlow(mask);
        PlacementIndirectCmd draw = GPU_PTR_READ(BatchCommands)(src).Get().c[group.y * PLACEMENT_BATCH_BINS + bin];
        GPU_PTR_WRITE(DrawStream)(dst).Get().cmds[cursor] = draw;
        // The extra stream shares the compact count and DrawIndex with
        // the corresponding indexed commands in each material group.
        if (pc.geometry && !group.x) {
            PlacementMeshRange r = GPU_PTR_READ(PlacementMeshTable)(pc.geometry).Get().ranges[bin];
            uint tier = draw.indexCount <= r.permanent ? 0u :
                        draw.indexCount <= r.sheltered ? 1u :
                        draw.indexCount <= r.winter ? 2u : 3u;
            uint clusters = !r.bareEnd || tier == 3u ? r.count :
                            tier == 0u ? r.bareEnd : tier == 1u ? r.shelteredEnd : r.winterEnd;
            PlacementTaskCommand dispatch = { (clusters + 31u) / 32u, draw.instanceCount, 1u,
                draw.firstInstance, r.first, clusters, tier | (r.bareEnd << 2u), group.y };
            uint64_t stream = base + 16u + PLACEMENT_BATCH_BINS * pc.capacity * 20u;
            GPU_PTR_WRITE(PlacementTaskCommand)(stream + 32u * cursor).Get() = dispatch;
        } else if (pc.geometry && group.x) {
            PlacementMeshTable table = GPU_PTR_READ(PlacementMeshTable)(pc.geometry).Get();
            if (bin - solid < table.cardCount) {
                // In the card group x counts blocks of instances, not meshlets.
                PlacementTaskCommand dispatch = { (draw.instanceCount + 31u) / 32u, 1u, 1u,
                    draw.firstInstance, table.cardClusters[bin - solid], draw.instanceCount, 0u, group.y };
                uint64_t stream = base + 16u + PLACEMENT_BATCH_BINS * pc.capacity * 20u
                                + 16u * pc.capacity * 32u;
                GPU_PTR_WRITE(PlacementTaskCommand)(stream + 32u * cursor).Get() = dispatch;
            }
        }
        ++cursor;
        mask &= mask - 1u;
    }
}
