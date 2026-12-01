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

#include <glm/glm.hpp>

namespace tour::gpu_scene {

inline constexpr uint32_t TransparentGroupSize = 256;
inline constexpr uint32_t TransparentMaxBlocks = 16384; // MaxRowSlots / GroupSize
inline constexpr uint32_t TransparentMaxWaves = 8;      // GroupSize / 32
inline constexpr uint32_t TransparentInvalid = 0xFFFFFFFFu;

// HLSL WorkRow (gpu_scene_transparent_select): identity = instance slot,
// generation, registered geometry, material; detail = LOD, submesh slot,
// raster class (0), pass mask. Mirrors the opaque gpu_scene_work_scatter row.
struct alignas(16) TransparentWorkRow {
    glm::uvec4 identity{TransparentInvalid, 0u, TransparentInvalid, TransparentInvalid};
    glm::uvec4 detail{0u, 0u, 0u, 0u};
};
static_assert(sizeof(TransparentWorkRow) == 32);

// HLSL GpuSceneTransparentSelectPush (scalar-packed). The trailing `reserved`
// pads the 7-BDA aggregate to its 8-byte alignment.
struct TransparentSelectPush {
    uint64_t sources = 0;
    uint64_t instances = 0;
    uint64_t meshes = 0;
    uint64_t lods = 0;
    uint64_t submeshes = 0;
    uint64_t dense = 0; // compacted source-index list (skip culled sources)
    uint64_t work = 0;
    uint32_t sourceCount = 0;
    uint32_t instanceSlots = 0;
    uint32_t meshSlots = 0;
    uint32_t lodSlots = 0;
    uint32_t submeshSlots = 0;
    uint32_t reserved = 0;
};
static_assert(sizeof(TransparentSelectPush) == 80);
static_assert(offsetof(TransparentSelectPush, sources) == 0);
static_assert(offsetof(TransparentSelectPush, instances) == 8);
static_assert(offsetof(TransparentSelectPush, meshes) == 16);
static_assert(offsetof(TransparentSelectPush, lods) == 24);
static_assert(offsetof(TransparentSelectPush, submeshes) == 32);
static_assert(offsetof(TransparentSelectPush, dense) == 40);
static_assert(offsetof(TransparentSelectPush, work) == 48);
static_assert(offsetof(TransparentSelectPush, sourceCount) == 56);
static_assert(offsetof(TransparentSelectPush, instanceSlots) == 60);
static_assert(offsetof(TransparentSelectPush, meshSlots) == 64);
static_assert(offsetof(TransparentSelectPush, lodSlots) == 68);
static_assert(offsetof(TransparentSelectPush, submeshSlots) == 72);
static_assert(offsetof(TransparentSelectPush, reserved) == 76);

// HLSL GpuSceneTransparentDrawBuildPush (scalar-packed).
struct TransparentDrawBuildPush {
    uint64_t ordered = 0;
    uint64_t work = 0;
    uint64_t workOrdered = 0;
    uint64_t aliases = 0;
    uint64_t indexedGeometry = 0;
    uint64_t commands = 0;
    uint64_t bucketTotals = 0;
    uint32_t geometryCount = 0;
    uint32_t aliasCount = 0;
    uint32_t bucketCount = 0;
    uint32_t reserved = 0;
};
static_assert(sizeof(TransparentDrawBuildPush) == 72);
static_assert(offsetof(TransparentDrawBuildPush, ordered) == 0);
static_assert(offsetof(TransparentDrawBuildPush, work) == 8);
static_assert(offsetof(TransparentDrawBuildPush, workOrdered) == 16);
static_assert(offsetof(TransparentDrawBuildPush, aliases) == 24);
static_assert(offsetof(TransparentDrawBuildPush, indexedGeometry) == 32);
static_assert(offsetof(TransparentDrawBuildPush, commands) == 40);
static_assert(offsetof(TransparentDrawBuildPush, bucketTotals) == 48);
static_assert(offsetof(TransparentDrawBuildPush, geometryCount) == 56);
static_assert(offsetof(TransparentDrawBuildPush, aliasCount) == 60);
static_assert(offsetof(TransparentDrawBuildPush, bucketCount) == 64);
static_assert(offsetof(TransparentDrawBuildPush, reserved) == 68);

// HLSL GpuSceneTransparentCountPush (scalar-packed).
struct TransparentCountPush {
    uint64_t buckets = 0;
    uint64_t dense = 0; // compacted source-index list
    uint64_t blockCounts = 0;
    uint32_t sourceCount = 0;
    uint32_t bucketCount = 0;
};
static_assert(sizeof(TransparentCountPush) == 32);
static_assert(offsetof(TransparentCountPush, buckets) == 0);
static_assert(offsetof(TransparentCountPush, dense) == 8);
static_assert(offsetof(TransparentCountPush, blockCounts) == 16);
static_assert(offsetof(TransparentCountPush, sourceCount) == 24);
static_assert(offsetof(TransparentCountPush, bucketCount) == 28);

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
// pads the aggregate to the 8-byte alignment of the four BDA members.
struct TransparentScatterPush {
    uint64_t buckets = 0;
    uint64_t dense = 0; // compacted source-index list
    uint64_t blockBases = 0;
    uint64_t ordered = 0;
    uint32_t sourceCount = 0;
    uint32_t bucketCount = 0;
    uint32_t blockCount = 0;
    uint32_t reserved = 0;
};
static_assert(sizeof(TransparentScatterPush) == 48);
static_assert(offsetof(TransparentScatterPush, buckets) == 0);
static_assert(offsetof(TransparentScatterPush, dense) == 8);
static_assert(offsetof(TransparentScatterPush, blockBases) == 16);
static_assert(offsetof(TransparentScatterPush, ordered) == 24);
static_assert(offsetof(TransparentScatterPush, sourceCount) == 32);
static_assert(offsetof(TransparentScatterPush, bucketCount) == 36);
static_assert(offsetof(TransparentScatterPush, blockCount) == 40);
static_assert(offsetof(TransparentScatterPush, reserved) == 44);

// HLSL GpuSceneTransparentCompactCountPush (scalar-packed).
struct TransparentCompactCountPush {
    uint64_t buckets = 0;
    uint64_t blockCounts = 0;
    uint32_t sourceCount = 0;
    uint32_t reserved = 0;
};
static_assert(sizeof(TransparentCompactCountPush) == 24);
static_assert(offsetof(TransparentCompactCountPush, buckets) == 0);
static_assert(offsetof(TransparentCompactCountPush, blockCounts) == 8);
static_assert(offsetof(TransparentCompactCountPush, sourceCount) == 16);
static_assert(offsetof(TransparentCompactCountPush, reserved) == 20);

// HLSL GpuSceneTransparentCompactScanPush (scalar-packed).
struct TransparentCompactScanPush {
    uint64_t blockCounts = 0;
    uint64_t blockBases = 0;
    uint64_t dispatch = 0;
    uint32_t blockCount = 0;
    uint32_t reserved = 0;
};
static_assert(sizeof(TransparentCompactScanPush) == 32);
static_assert(offsetof(TransparentCompactScanPush, blockCounts) == 0);
static_assert(offsetof(TransparentCompactScanPush, blockBases) == 8);
static_assert(offsetof(TransparentCompactScanPush, dispatch) == 16);
static_assert(offsetof(TransparentCompactScanPush, blockCount) == 24);
static_assert(offsetof(TransparentCompactScanPush, reserved) == 28);

// HLSL GpuSceneTransparentCompactScatterPush (scalar-packed).
struct TransparentCompactScatterPush {
    uint64_t buckets = 0;
    uint64_t blockBases = 0;
    uint64_t dense = 0;
    uint32_t sourceCount = 0;
    uint32_t reserved = 0;
};
static_assert(sizeof(TransparentCompactScatterPush) == 32);
static_assert(offsetof(TransparentCompactScatterPush, buckets) == 0);
static_assert(offsetof(TransparentCompactScatterPush, blockBases) == 8);
static_assert(offsetof(TransparentCompactScatterPush, dense) == 16);
static_assert(offsetof(TransparentCompactScatterPush, sourceCount) == 24);
static_assert(offsetof(TransparentCompactScatterPush, reserved) == 28);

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
