// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md: pass 3/3 of the
// source-list compaction. Stable scatter of surviving source indices into a
// dense list (block-major, then wave/lane-major = source-index order). No
// global atomics; the single-key rank is a plain wave prefix.
#include "gpu_platform.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u
#define GPU_SCENE_GROUP 256u
#define GPU_SCENE_MAX_BLOCKS (GPU_SCENE_MAX_ROW_SLOTS / GPU_SCENE_GROUP)
#define GPU_SCENE_MAX_WAVES (GPU_SCENE_GROUP / 32u)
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

groupshared uint g_waveCounts[GPU_SCENE_MAX_WAVES];

[numthreads(GPU_SCENE_GROUP, 1, 1)]
void mainCS(uint3 gid : SV_GroupID, uint3 lane : SV_GroupThreadID) {
    const uint block = gid.x;
    if (block >= GPU_SCENE_MAX_BLOCKS)
        return;
    const uint i = block * GPU_SCENE_GROUP + lane.x;
    const bool valid = i < pc.sourceCount && i < GPU_SCENE_MAX_ROW_SLOTS &&
                       pc.buckets.Get().buckets[i] != GPU_SCENE_INVALID;
    const uint waveSize = WaveGetLaneCount();
    const uint wave = lane.x / waveSize;
    const uint countInWave = WaveActiveCountBits(valid);
    const uint rankInWave = WavePrefixCountBits(valid);
    if (WaveIsFirstLane())
        g_waveCounts[wave] = countInWave;
    GroupMemoryBarrierWithGroupSync();
    if (!valid)
        return;
    uint localRank = rankInWave;
    for (uint w = 0u; w < wave; ++w)
        localRank += g_waveCounts[w];
    const uint blockBase = pc.blockBases.Get().values[block];
    pc.dense.Get().values[blockBase + localRank] = i;
}
