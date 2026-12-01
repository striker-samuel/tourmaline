// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md, pass 3/3 of the
// depth-bucket ordering chain (bin -> count -> scan -> scatter). Stable scatter
// of source indices into per-bucket ordered ranges: bucket 0 (farthest) first,
// and within a bucket the source index order is preserved (block-major, then
// wave-major, then lane-major). No global counter atomics.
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
    const uint k = block * GPU_SCENE_GROUP + lane.x;
    uint b = GPU_SCENE_BUCKET_INVALID;
    uint i = GPU_SCENE_BUCKET_INVALID;
    if (k < pc.sourceCount && k < GPU_SCENE_MAX_ROW_SLOTS) {
        i = pc.dense.Get().values[k];
        const uint x = pc.buckets.Get().values[i];
        if (x < pc.bucketCount)
            b = x;
    }
    const uint waveSize = WaveGetLaneCount();
    const uint wave = lane.x / waveSize;
    uint localRank = 0u;
    for (uint c = 0u; c < pc.bucketCount; ++c) {
        const bool selected = (b == c);
        const uint countInWave = WaveActiveCountBits(selected);
        const uint rankInWave = WavePrefixCountBits(selected);
        if (WaveIsFirstLane())
            g_waveCounts[c * GPU_SCENE_MAX_WAVES + wave] = countInWave;
        if (selected)
            localRank = rankInWave;
    }
    GroupMemoryBarrierWithGroupSync();
    if (b == GPU_SCENE_BUCKET_INVALID)
        return; // barrier is behind us; no further workgroup barriers follow
    for (uint w = 0u; w < wave; ++w)
        localRank += g_waveCounts[b * GPU_SCENE_MAX_WAVES + w];
    const uint blockBase = pc.blockBases.Get().values[block * GPU_SCENE_MAX_BUCKETS + b];
    pc.ordered.Get().values[blockBase + localRank] = i;
}
