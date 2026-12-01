// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md, pass 1/3 of the
// depth-bucket ordering chain (bin -> count -> scan -> scatter). Counts the
// valid (non-invalid) depth buckets per 256-source block into a block
// histogram. No global atomics; the scan pass reduces these into stable
// per-block bases.
#include "gpu_platform.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u
#define GPU_SCENE_MAX_BUCKETS 128u
#define GPU_SCENE_GROUP 256u
#define GPU_SCENE_MAX_BLOCKS (GPU_SCENE_MAX_ROW_SLOTS / GPU_SCENE_GROUP)

struct Buckets { uint values[GPU_SCENE_MAX_ROW_SLOTS]; };
struct Dense { uint values[GPU_SCENE_MAX_ROW_SLOTS]; };
struct BlockCounts { uint values[GPU_SCENE_MAX_BLOCKS * GPU_SCENE_MAX_BUCKETS]; };

struct Push {
    GPU_PTR_READ(Buckets) buckets;
    GPU_PTR_READ(Dense) dense;
    GPU_PTR_WRITE(BlockCounts) blockCounts;
    uint sourceCount;
    uint bucketCount;
};
GPU_PUSH(Push, pc);

groupshared uint g_local[GPU_SCENE_MAX_BUCKETS];

[numthreads(GPU_SCENE_GROUP, 1, 1)]
void mainCS(uint3 gid : SV_GroupID, uint3 lane : SV_GroupThreadID) {
    const uint block = gid.x;
    if (block >= GPU_SCENE_MAX_BLOCKS)
        return;
    if (lane.x < GPU_SCENE_MAX_BUCKETS)
        g_local[lane.x] = 0u;
    GroupMemoryBarrierWithGroupSync();
    const uint k = block * GPU_SCENE_GROUP + lane.x;
    if (k < pc.sourceCount && k < GPU_SCENE_MAX_ROW_SLOTS) {
        const uint i = pc.dense.Get().values[k];
        const uint b = pc.buckets.Get().values[i];
        if (b < pc.bucketCount)
            InterlockedAdd(g_local[b], 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane.x < pc.bucketCount)
        pc.blockCounts.Get().values[block * GPU_SCENE_MAX_BUCKETS + lane.x] = g_local[lane.x];
}
