// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Only the append producer needs a clear. The prefix producer overwrites
// all active blocks and every range, including the empty ones.
#include "gpu_platform.hlsli"
#include "gpu_scene_task_ranges.hlsli"
struct Push {
    GPU_PTR_WRITE(GsTaskOffsets) taskOffsets;
};
GPU_PUSH(Push, pc);
[numthreads(1, 1, 1)]
void mainCS(uint3 id : SV_DispatchThreadID) {
    if (id.x == 0u)
        pc.taskOffsets.Get().ranges[0].y = 0u;
}
