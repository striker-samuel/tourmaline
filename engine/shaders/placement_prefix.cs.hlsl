// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// placement_prefix.cs.hlsl — PR03 chain 2/4: the bin prefix sums.
// One thread computes the exclusive offsets and total. Even a full
// three-tier canopy palette only needs 24 bins.

#include "placement_common.hlsli"
#include "placement_cull.hlsli"
#include "gpu_platform.hlsli"

GPU_PUSH(PlacementCullPush, pc);

[numthreads(1, 1, 1)]
void mainCS()
{
    uint acc = 0;
    for (uint p = 0; p < pc.protoCount; ++p)
    {
        pc.bins.Get().v[PLACEMENT_BINS_OFFSET_BASE + p] = acc;
        acc += pc.bins.Get().v[PLACEMENT_BINS_COUNT_BASE + p];
    }
    pc.bins.Get().v[PLACEMENT_BINS_TOTAL] = acc;
}
