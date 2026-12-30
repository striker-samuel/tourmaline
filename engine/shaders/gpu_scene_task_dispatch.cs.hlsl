// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Build stable raster-class ranges and the four 12-byte indirect commands.
// The optional append producer supplies one unsorted range for all classes.
#include "gpu_platform.hlsli"
#include "gpu_scene_task_ranges.hlsli"
#include "gpu_scene_task_scan.hlsli"
#define GS_MAX_TASK_GROUPS 16777216u
struct Args { uint words[12]; };
struct Push {
    GPU_PTR(GsTaskOffsets) taskOffsets;
    GPU_PTR_WRITE(Args) arguments;
    uint blocks;
    uint taskGroupCapacity;
    uint maxX;
    uint maxY;
};
GPU_PUSH(Push, pc);

[numthreads(256,1,1)]
void mainCS(uint lane : SV_GroupIndex)
{
    uint4 base = 0u, counts = 0u;
    if (pc.blocks > 0u && pc.blocks <= 4096u) {
        // Each lane owns up to 16 consecutive blocks. No other lane reads
        // its block totals while this group replaces them with bases.
        uint stride = (pc.blocks + 255u) / 256u;
        uint first = lane * stride;
        uint end = min(first + stride, pc.blocks);
        uint4 sum = 0u;
        for (uint j = first; j < end; ++j)
            sum += pc.taskOffsets.Get().blocks[j];
        gpu::Prefix<uint4> scan = TaskClassScan(lane, sum);
        counts = scan.total;
        base = uint4(0u, counts.x, counts.x + counts.y, counts.x + counts.y + counts.z);
        uint4 dst = base + scan.exclusive;
        for (uint j = first; j < end; ++j) {
            uint4 size = pc.taskOffsets.Get().blocks[j];
            pc.taskOffsets.Get().blocks[j] = dst;
            dst += size;
        }
    } else if (pc.blocks == 0u && lane == 0u) {
        counts = pc.taskOffsets.Get().ranges[0].y;
    }
    if (lane != 0u) return;

    uint total = base.w + counts.w;
    bool valid = pc.blocks <= 4096u && total <= min(pc.taskGroupCapacity, GS_MAX_TASK_GROUPS)
              && pc.maxX != 0u && pc.maxY != 0u;
    uint width = max(pc.maxX, 1u);
    uint4 rows = counts / width + uint4(counts % width != 0u);
    valid = valid && all(rows <= pc.maxY);
    [unroll] for (uint cls = 0u; cls < 4u; ++cls) {
        uint n = valid ? counts[cls] : 0u;
        pc.taskOffsets.Get().ranges[cls] = uint2(valid ? base[cls] : 0u, n);
        pc.arguments.Get().words[cls * 3u] = min(n, pc.maxX);
        pc.arguments.Get().words[cls * 3u+1u] = valid ? rows[cls] : 0u;
        pc.arguments.Get().words[cls * 3u+2u] = 1u;
    }
}
