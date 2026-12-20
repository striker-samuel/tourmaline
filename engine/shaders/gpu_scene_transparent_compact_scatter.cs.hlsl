// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md: pass 3/3 of the
// source-list compaction. Stable scatter of surviving source indices into a
// dense list in source-index order, independent of wave scheduling.
#include "gpu_platform.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u
#define GPU_SCENE_GROUP 256u
#define GPU_SCENE_MAX_BLOCKS (GPU_SCENE_MAX_ROW_SLOTS / GPU_SCENE_GROUP)
#define GPU_SCENE_INVALID 0xFFFFFFFFu

struct Buckets { uint buckets[GPU_SCENE_MAX_ROW_SLOTS]; };
struct BlockBases { uint values[GPU_SCENE_MAX_BLOCKS + 1u]; };
struct Dense { uint values[GPU_SCENE_MAX_ROW_SLOTS]; };

struct Push {
    GPU_PTR_READ(Buckets) buckets;
    GPU_PTR_READ(BlockBases) blockBases;
    GPU_PTR_WRITE(Dense) dense;
    uint sourceCount;
};
GPU_PUSH(Push, pc);

#define GPU_SIMD_GROUP_SIZE GPU_SCENE_GROUP
#define GPU_SIMD_BIN_COUNT 1u
#include "gpu_simd_bins.hlsli"

[numthreads(GPU_SCENE_GROUP, 1, 1)]
void mainCS(uint3 gid : SV_GroupID, uint3 lane : SV_GroupThreadID) {
    const uint block = gid.x;
    if (block >= GPU_SCENE_MAX_BLOCKS)
        return;
    const uint i = block * GPU_SCENE_GROUP + lane.x;
    bool valid = false;
    if (i < pc.sourceCount && i < GPU_SCENE_MAX_ROW_SLOTS)
        valid = pc.buckets.Get().buckets[i] != GPU_SCENE_INVALID;
    gpu::BuildBins(lane.x, valid ? 0u : 1u);
    if (!valid)
        return;
    const uint localRank = gpu::BinRank(lane.x, 0u);
    const uint blockBase = pc.blockBases.Get().values[block];
    pc.dense.Get().values[blockBase + localRank] = i;
}
