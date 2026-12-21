// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Production work scan 1/3: 256-thread exclusive prefix per block.
// Only blocks, not individual instances, require a later serial scan.
#include "gpu_scene_work_prefix_shared.hlsli"
#include "gpu_algorithms.hlsli"

[numthreads(256,1,1)]
void mainCS(uint3 groupId: SV_GroupID, uint3 localId: SV_GroupThreadID) {
    const uint g=groupId.x, t=localId.x;
    if (g >= pc.groupCount || pc.groupCount > GS_MAX_GROUPS)
        return;
    const uint i = g*GS_WORK_SCAN_GROUP+t;
    uint value = 0u;
    if (i < pc.candidateCount) value = pc.counts.Get().values[i];
    PrefixScratch data;
    gpu::Plus<uint> add;
    const gpu::Prefix<uint> scan = gpu::GroupScan(t, GS_WORK_SCAN_GROUP,
        GS_WORK_SCAN_GROUP, value, 0u, data, add);
    if (i < pc.candidateCount)
        pc.offsets.Get().values[i] = scan.exclusive;
    if (t == GS_WORK_SCAN_GROUP-1u)
        pc.sums.Get().values[g] = scan.total;
}
