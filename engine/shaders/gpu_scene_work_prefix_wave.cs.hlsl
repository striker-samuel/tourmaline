// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Same buffers and 256-row block as the portable work prefix.
#include "gpu_scene_work_prefix_shared.hlsli"
#include "gpu_wave_prefix.hlsli"

struct BlockSource {
    uint base;
    uint Load(uint lane) {
        uint i = base + lane;
        if (i < pc.candidateCount) return pc.counts.Get().values[i];
        return 0u;
    }
};

[numthreads(256,1,1)]
void mainCS(uint3 groupId : SV_GroupID, uint local : SV_GroupIndex) {
    const uint g = groupId.x;
    if (g >= pc.groupCount || pc.groupCount > GS_MAX_GROUPS) return;
    BlockSource src;
    src.base = g * GS_WORK_SCAN_GROUP;
    PrefixScratch data;
    const gpu::WavePrefix scan = gpu::OrderedWaveScan(local, src, data);
    const uint i = src.base + scan.index;
    if (i < pc.candidateCount)
        pc.offsets.Get().values[i] = scan.exclusive;
    if (scan.index == GS_WORK_SCAN_GROUP - 1u)
        pc.sums.Get().values[g] = scan.inclusive;
}
