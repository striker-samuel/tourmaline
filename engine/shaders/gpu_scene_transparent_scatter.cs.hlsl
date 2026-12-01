// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md, pass 3/3 of the
// depth-bucket ordering chain (bin -> count -> scan -> scatter). Stable scatter
// of source indices into per-bucket ordered ranges: bucket 0 (farthest) first,
// and within a bucket the source index order is preserved (block-major, then
// wave-major, then lane-major). No global counter atomics.
//
// Bucket matching uses six subgroup ballots (a 64-bucket id fits in 6 bits)
// instead of iterating all 64 buckets: ~7 wave ops per thread instead of ~128.
#include "gpu_platform.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u
#define GPU_SCENE_MAX_BUCKETS 128u
#define GPU_SCENE_GROUP 256u
#define GPU_SCENE_MAX_BLOCKS (GPU_SCENE_MAX_ROW_SLOTS / GPU_SCENE_GROUP)
#define GPU_SCENE_MAX_WAVES (GPU_SCENE_GROUP / 32u) // 32-lane wave bound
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

groupshared uint g_waveCounts[GPU_SCENE_MAX_BUCKETS * GPU_SCENE_MAX_WAVES];

[numthreads(GPU_SCENE_GROUP, 1, 1)]
void mainCS(uint3 gid : SV_GroupID, uint3 lane : SV_GroupThreadID) {
    const uint block = gid.x;
    if (block >= pc.blockCount || block >= GPU_SCENE_MAX_BLOCKS)
        return;
    // Zero the per-wave bucket totals so buckets absent from a wave read 0.
    for (uint t = lane.x; t < GPU_SCENE_MAX_BUCKETS * GPU_SCENE_MAX_WAVES;
         t += GPU_SCENE_GROUP)
        g_waveCounts[t] = 0u;
    GroupMemoryBarrierWithGroupSync();

    const uint k = block * GPU_SCENE_GROUP + lane.x;
    uint b = GPU_SCENE_BUCKET_INVALID;
    uint i = GPU_SCENE_BUCKET_INVALID;
    if (k < pc.sourceCount && k < GPU_SCENE_MAX_ROW_SLOTS) {
        i = pc.dense.Get().values[k];
        const uint x = pc.buckets.Get().values[i];
        if (x < pc.bucketCount)
            b = x;
    }

    // Six-ballot bucket match: narrow `peers` to valid lanes with my bucket.
    uint4 peers = WaveActiveBallot(b < pc.bucketCount);
    [unroll]
    for (uint bit = 0u; bit < 6u; ++bit) {
        const bool set = ((b >> bit) & 1u) != 0u;
        const uint4 mask = WaveActiveBallot(set);
        peers = set ? (peers & mask) : (peers & ~mask);
    }
    const uint countInWave = countbits(peers);
    const uint laneIndex = WaveGetLaneIndex();
    uint4 preceding;
    if (laneIndex < 32u)
        preceding = uint4((1u << laneIndex) - 1u, 0u, 0u, 0u);
    else if (laneIndex < 64u)
        preceding = uint4(0xFFFFFFFFu, (1u << (laneIndex - 32u)) - 1u, 0u, 0u);
    else if (laneIndex < 96u)
        preceding = uint4(0xFFFFFFFFu, 0xFFFFFFFFu, (1u << (laneIndex - 64u)) - 1u, 0u);
    else
        preceding = uint4(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, (1u << (laneIndex - 96u)) - 1u);
    const uint rankInWave = countbits(peers & preceding);
    const uint wave = lane.x / WaveGetLaneCount();

    // Every valid lane writes the SAME per-wave bucket total (benign same-value
    // race); invalid lanes contribute nothing.
    if (b != GPU_SCENE_BUCKET_INVALID)
        g_waveCounts[b * GPU_SCENE_MAX_WAVES + wave] = countInWave;
    GroupMemoryBarrierWithGroupSync();
    if (b == GPU_SCENE_BUCKET_INVALID)
        return; // barrier is behind us; no further workgroup barriers follow

    uint localRank = rankInWave;
    for (uint w = 0u; w < wave; ++w)
        localRank += g_waveCounts[b * GPU_SCENE_MAX_WAVES + w];
    const uint blockBase = pc.blockBases.Get().values[block * GPU_SCENE_MAX_BUCKETS + b];
    pc.ordered.Get().values[blockBase + localRank] = i;
}
