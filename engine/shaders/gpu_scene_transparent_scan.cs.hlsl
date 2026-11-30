// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md, pass 2/3 of the
// depth-bucket ordering chain (bin -> count -> scan -> scatter). One thread per
// bucket computes the exclusive block prefix (per-block bases for the stable
// scatter) and the per-bucket totals (the future indirect-count source).
#include "gpu_platform.hlsli"

#define GPU_SCENE_MAX_BUCKETS 128u
#define GPU_SCENE_MAX_BLOCKS 16384u

struct BlockCounts { uint values[GPU_SCENE_MAX_BLOCKS * GPU_SCENE_MAX_BUCKETS]; };
struct BucketTotals { uint values[GPU_SCENE_MAX_BUCKETS]; };

struct Push {
    GPU_PTR_READ(BlockCounts) blockCounts;
    GPU_PTR_WRITE(BlockCounts) blockBases;
    GPU_PTR_WRITE(BucketTotals) bucketTotals;
    uint blockCount;
    uint bucketCount;
};
GPU_PUSH(Push, pc);

// The final block base for a bucket is the global bucket offset (exclusive
// prefix of per-bucket totals) PLUS the bucket's exclusive prefix over blocks.
// The workgroup computes the totals first, barrier, then folds the global
// offset in — so the scatter only needs blockBase + localRank.
groupshared uint g_totals[GPU_SCENE_MAX_BUCKETS];

[numthreads(GPU_SCENE_MAX_BUCKETS, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint b = tid.x;
    const bool active = b < pc.bucketCount;
    uint total = 0u;
    if (active && pc.blockCount <= GPU_SCENE_MAX_BLOCKS) {
        for (uint block = 0u; block < pc.blockCount; ++block) {
            const uint index = block * GPU_SCENE_MAX_BUCKETS + b;
            pc.blockBases.Get().values[index] = total;
            total += pc.blockCounts.Get().values[index];
        }
        pc.bucketTotals.Get().values[b] = total;
    }
    g_totals[b] = total; // 0 for inactive lanes; every lane reaches the barrier
    GroupMemoryBarrierWithGroupSync();
    if (!active)
        return;
    uint offset = 0u;
    for (uint k = 0u; k < b; ++k)
        offset += g_totals[k];
    for (uint block = 0u; block < pc.blockCount; ++block)
        pc.blockBases.Get().values[block * GPU_SCENE_MAX_BUCKETS + b] += offset;
    // The last active bucket publishes the grand total (valid source count) at
    // bucketTotals[bucketCount] for the drawbuild's dispatch bound.
    if (b + 1u == pc.bucketCount)
        pc.bucketTotals.Get().values[pc.bucketCount] = offset + total;
}
