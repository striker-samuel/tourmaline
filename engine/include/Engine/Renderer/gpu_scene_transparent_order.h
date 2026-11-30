// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md: the count ->
// scan -> scatter push ABIs and CPU order oracle for the depth-bucket ordering
// chain (gpu_scene_transparent_{count,scan,scatter}.cs.hlsl). The GPU scatters
// source indices into far-to-near order; the oracle reproduces that order on
// the CPU for parity validation.

#include <cstddef>
#include <cstdint>
#include <vector>

namespace tour::gpu_scene {

inline constexpr uint32_t TransparentGroupSize = 256;
inline constexpr uint32_t TransparentMaxBlocks = 16384; // MaxRowSlots / GroupSize
inline constexpr uint32_t TransparentMaxWaves = 8;      // GroupSize / 32

// HLSL GpuSceneTransparentCountPush (scalar-packed).
struct TransparentCountPush {
    uint64_t buckets = 0;
    uint64_t blockCounts = 0;
    uint32_t sourceCount = 0;
    uint32_t bucketCount = 0;
};
static_assert(sizeof(TransparentCountPush) == 24);
static_assert(offsetof(TransparentCountPush, buckets) == 0);
static_assert(offsetof(TransparentCountPush, blockCounts) == 8);
static_assert(offsetof(TransparentCountPush, sourceCount) == 16);
static_assert(offsetof(TransparentCountPush, bucketCount) == 20);

// HLSL GpuSceneTransparentScanPush (scalar-packed).
struct TransparentScanPush {
    uint64_t blockCounts = 0;
    uint64_t blockBases = 0;
    uint64_t bucketTotals = 0;
    uint32_t blockCount = 0;
    uint32_t bucketCount = 0;
};
static_assert(sizeof(TransparentScanPush) == 32);
static_assert(offsetof(TransparentScanPush, blockCounts) == 0);
static_assert(offsetof(TransparentScanPush, blockBases) == 8);
static_assert(offsetof(TransparentScanPush, bucketTotals) == 16);
static_assert(offsetof(TransparentScanPush, blockCount) == 24);
static_assert(offsetof(TransparentScanPush, bucketCount) == 28);

// HLSL GpuSceneTransparentScatterPush (scalar-packed). The trailing `reserved`
// pads the aggregate to the 8-byte alignment of the three BDA members so the
// C++ struct is byte-identical to the shader's scalar push block (36 bytes of
// payload + 4 bytes of tail padding).
struct TransparentScatterPush {
    uint64_t buckets = 0;
    uint64_t blockBases = 0;
    uint64_t ordered = 0;
    uint32_t sourceCount = 0;
    uint32_t bucketCount = 0;
    uint32_t blockCount = 0;
    uint32_t reserved = 0;
};
static_assert(sizeof(TransparentScatterPush) == 40);
static_assert(offsetof(TransparentScatterPush, buckets) == 0);
static_assert(offsetof(TransparentScatterPush, blockBases) == 8);
static_assert(offsetof(TransparentScatterPush, ordered) == 16);
static_assert(offsetof(TransparentScatterPush, sourceCount) == 24);
static_assert(offsetof(TransparentScatterPush, bucketCount) == 28);
static_assert(offsetof(TransparentScatterPush, blockCount) == 32);
static_assert(offsetof(TransparentScatterPush, reserved) == 36);

// CPU oracle: far-to-near stable ordering of source indices given per-source
// depth buckets. Returns the ordered list of source indices (length = number of
// valid buckets); invalid-bucket sources are dropped. Matches the GPU scatter.
[[nodiscard]] inline std::vector<uint32_t> TransparentStableOrder(const uint32_t* buckets,
                                                                  uint32_t sourceCount,
                                                                  uint32_t bucketCount) {
    std::vector<uint32_t> order;
    order.reserve(sourceCount);
    for (uint32_t b = 0; b < bucketCount; ++b) {
        for (uint32_t i = 0; i < sourceCount; ++i) {
            if (buckets[i] == b)
                order.push_back(i);
        }
    }
    return order;
}

} // namespace tour::gpu_scene
