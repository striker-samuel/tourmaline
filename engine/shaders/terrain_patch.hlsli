// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "gpu_platform.hlsli"

struct TerrainSamples { uint2 data[129*129]; };
struct TerrainPatch {
    float4 region;
    GPU_PTR_READ(TerrainSamples) samples;
    uint first;
    uint grid;
    float4 sphere;
};
// 512^2 roots, 64 pages of 64 leaves, and up to four refined 16x16 leaves.
struct TerrainPatches { TerrainPatch items[267264]; };

// Five indirect words and 64 compacted instance indices per workgroup.
struct TerrainDraws { uint words[4176*69]; };
