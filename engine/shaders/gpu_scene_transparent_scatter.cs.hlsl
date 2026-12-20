// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md, pass 3/3 of the
// depth-bucket ordering chain (bin -> count -> scan -> scatter). Stable scatter
// of source indices into per-bucket ordered ranges: bucket 0 (farthest) first,
// with source-index order preserved inside each bucket.
#include "gpu_platform.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u
#define GPU_SCENE_MAX_BUCKETS 128u
#define GPU_SCENE_GROUP 256u
#define GPU_SCENE_MAX_BLOCKS (GPU_SCENE_MAX_ROW_SLOTS / GPU_SCENE_GROUP)
#define GPU_SCENE_BUCKET_INVALID 0xFFFFFFFFu

struct Buckets { uint values[GPU_SCENE_MAX_ROW_SLOTS]; };
struct Dense { uint values[GPU_SCENE_MAX_ROW_SLOTS]; };
struct BlockBases { uint values[GPU_SCENE_MAX_BLOCKS * GPU_SCENE_MAX_BUCKETS]; };
struct Ordered { uint values[GPU_SCENE_MAX_ROW_SLOTS]; };

struct Push {
    GPU_PTR_READ(Buckets) buckets;
    GPU_PTR_READ(Dense) dense;
    GPU_PTR_READ(BlockBases) blockBases;
    GPU_PTR_WRITE(Ordered) ordered;
    uint sourceCount;
    uint bucketCount;
    uint blockCount;
    uint reserved; // 8-byte BDA aggregate tail padding (see C++ TransparentScatterPush)
};
GPU_PUSH(Push, pc);

#define GPU_SIMD_GROUP_SIZE GPU_SCENE_GROUP
#define GPU_SIMD_BIN_COUNT GPU_SCENE_MAX_BUCKETS
#include "gpu_simd_bins.hlsli"

[numthreads(GPU_SCENE_GROUP, 1, 1)]
void mainCS(uint3 gid : SV_GroupID, uint3 lane : SV_GroupThreadID) {
    const uint block = gid.x;
    if (block >= pc.blockCount || block >= GPU_SCENE_MAX_BLOCKS)
        return;
    const uint k = block * GPU_SCENE_GROUP + lane.x;
    uint b = GPU_SCENE_BUCKET_INVALID;
    uint i = GPU_SCENE_BUCKET_INVALID;
    if (k < pc.sourceCount && k < GPU_SCENE_MAX_ROW_SLOTS) {
        i = pc.dense.Get().values[k];
        const uint x = pc.buckets.Get().values[i];
        if (x < min(pc.bucketCount, GPU_SCENE_MAX_BUCKETS))
            b = x;
    }

    gpu::BuildBins(lane.x, b);
    if (b == GPU_SCENE_BUCKET_INVALID)
        return;
    const uint localRank = gpu::BinRank(lane.x, b);
    const uint blockBase = pc.blockBases.Get().values[block * GPU_SCENE_MAX_BUCKETS + b];
    pc.ordered.Get().values[blockBase + localRank] = i;
}
