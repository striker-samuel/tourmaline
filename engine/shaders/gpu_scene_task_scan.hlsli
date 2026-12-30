// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "gpu_algorithms.hlsli"
groupshared uint4 scratch[256];
struct ClassScratch {
    uint4 Load(uint i) { return scratch[i]; }
    void Store(uint i, uint4 v) { scratch[i] = v; }
};

gpu::Prefix<uint4> TaskClassScan(uint lane, uint4 counts)
{
    ClassScratch data;
    gpu::Plus<uint4> add;
    return gpu::GroupScan(lane, 256u, 256u, counts, uint4(0,0,0,0), data, add);
}
