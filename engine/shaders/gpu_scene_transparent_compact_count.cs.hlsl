// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md: pass 1/3 of the
// source-list compaction (after the depth-bin frustum cull). Counts the valid
// (non-invalid) sources per 256-source block, so the scan can build stable
// dense bases and the scatter can produce a dense list of surviving source
// indices. This lets select/count/scatter/drawbuild dispatch over validCount
// instead of sourceCount.
#include "gpu_platform.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u
#define GPU_SCENE_GROUP 256u
#define GPU_SCENE_MAX_BLOCKS (GPU_SCENE_MAX_ROW_SLOTS / GPU_SCENE_GROUP)
#define GPU_SCENE_INVALID 0xFFFFFFFFu

struct Buckets { uint buckets[GPU_SCENE_MAX_ROW_SLOTS]; };
struct BlockCounts { uint values[GPU_SCENE_MAX_BLOCKS]; };

struct Push {
    GPU_PTR_READ(Buckets) buckets;
    GPU_PTR_WRITE(BlockCounts) blockCounts;
    uint sourceCount;
};
GPU_PUSH(Push, pc);

groupshared uint g_valid;

[numthreads(GPU_SCENE_GROUP, 1, 1)]
void mainCS(uint3 gid : SV_GroupID, uint3 lane : SV_GroupThreadID) {
    const uint block = gid.x;
    if (block >= GPU_SCENE_MAX_BLOCKS)
        return;
    if (lane.x == 0u)
        g_valid = 0u;
    GroupMemoryBarrierWithGroupSync();
    const uint i = block * GPU_SCENE_GROUP + lane.x;
    if (i < pc.sourceCount && i < GPU_SCENE_MAX_ROW_SLOTS) {
        if (pc.buckets.Get().buckets[i] != GPU_SCENE_INVALID)
            InterlockedAdd(g_valid, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane.x == 0u)
        pc.blockCounts.Get().values[block] = g_valid;
}
