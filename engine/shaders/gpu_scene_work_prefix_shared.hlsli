// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include "gpu_platform.hlsli"
#define GS_MAX_CANDIDATES 1048576u
#define GS_WORK_SCAN_GROUP 256u
#define GS_MAX_GROUPS 4096u
struct Counts { uint values[GS_MAX_CANDIDATES]; };
struct Offsets { uint values[GS_MAX_CANDIDATES+1u]; };
struct Groups { uint values[GS_MAX_GROUPS]; };
struct Push {
    GPU_PTR_READ(Counts) counts;
    GPU_PTR_WRITE(Offsets) offsets;
    GPU_PTR_WRITE(Groups) sums;
    uint candidateCount;
    uint groupCount;
};
GPU_PUSH(Push, pc);
groupshared uint scratch[GS_WORK_SCAN_GROUP];
struct PrefixScratch {
    uint Load(uint i) { return scratch[i]; }
    void Store(uint i, uint value) { scratch[i] = value; }
};
