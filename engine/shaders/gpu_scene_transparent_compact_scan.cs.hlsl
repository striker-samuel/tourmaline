// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md: pass 2/3 of the
// source-list compaction. One thread computes the exclusive block prefix
// (stable dense bases) and publishes the grand total (validCount) plus the two
// indirect-dispatch group counts for the compacted passes (64-thread select/
// drawbuild, 256-thread count/scatter).
#include "gpu_platform.hlsli"

#define GPU_SCENE_MAX_BLOCKS 16384u

struct BlockCounts { uint values[GPU_SCENE_MAX_BLOCKS]; };
struct BlockBases { uint values[GPU_SCENE_MAX_BLOCKS + 1u]; };
struct DispatchIndirect { uint xyz[2][3]; }; // select(64) + count(256)

struct Push {
    GPU_PTR_READ(BlockCounts) blockCounts;
    GPU_PTR_WRITE(BlockBases) blockBases;
    GPU_PTR_WRITE(DispatchIndirect) dispatch;
    uint blockCount;
};
GPU_PUSH(Push, pc);

[numthreads(1, 1, 1)]
void mainCS() {
    uint total = 0u;
    if (pc.blockCount <= GPU_SCENE_MAX_BLOCKS) {
        for (uint block = 0u; block < pc.blockCount; ++block) {
            pc.blockBases.Get().values[block] = total;
            total += pc.blockCounts.Get().values[block];
        }
    }
    pc.blockBases.Get().values[pc.blockCount] = total; // grand total = validCount
    const uint selectGroups = (total + 63u) / 64u;
    const uint countGroups = (total + 255u) / 256u;
    pc.dispatch.Get().xyz[0][0] = selectGroups;
    pc.dispatch.Get().xyz[0][1] = 1u;
    pc.dispatch.Get().xyz[0][2] = 1u;
    pc.dispatch.Get().xyz[1][0] = countGroups;
    pc.dispatch.Get().xyz[1][1] = 1u;
    pc.dispatch.Get().xyz[1][2] = 1u;
}
