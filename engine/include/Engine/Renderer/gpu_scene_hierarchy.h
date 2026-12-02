// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Hierarchical-instancing GPU chain push constants (C++ mirror of the HLSL):
// placement cull -> prefix scan -> expansion, producing compacted synthetic
// GpuSceneInstance rows that the existing work/raster stages consume.
//
// The HLSL push-constant blocks use scalar (4-byte) layout, so the C++ count
// fields are uint32_t[4] (NOT glm::uvec4, which is 16-aligned and would pad
// the block out of step with the shader).

#include <cstddef>
#include <cstdint>

namespace tour::gpu_scene {

// HLSL: GpuSceneHierarchyCullPush. placements + counts + view BDAs, then
// countsInfo (x placementCount).
struct HierarchyCullPush {
    uint64_t placements = 0;
    uint64_t counts = 0;
    uint64_t view = 0;
    uint32_t countsInfo[4] = {0u, 0u, 0u, 0u};
};
static_assert(sizeof(HierarchyCullPush) == 40);
static_assert(offsetof(HierarchyCullPush, countsInfo) == 24);

// HLSL: GpuSceneHierarchyPrefixPush. counts + offsets BDAs, then info.
struct HierarchyPrefixPush {
    uint64_t counts = 0;
    uint64_t offsets = 0;
    uint32_t info[4] = {0u, 0u, 0u, 0u}; // x placementCount
};
static_assert(sizeof(HierarchyPrefixPush) == 32);
static_assert(offsetof(HierarchyPrefixPush, info) == 16);

// HLSL: GpuSceneHierarchyExpandPush. placements + nodes + counts + persistent
// + expanded BDAs, then countsInfo (x placementCount, y stride, z nonCellCount).
struct HierarchyExpandPush {
    uint64_t placements = 0;
    uint64_t nodes = 0;
    uint64_t counts = 0;
    uint64_t persistent = 0;
    uint64_t expanded = 0;
    uint32_t countsInfo[4] = {0u, 0u, 0u, 0u};
};
static_assert(sizeof(HierarchyExpandPush) == 56);
static_assert(offsetof(HierarchyExpandPush, countsInfo) == 40);

// HLSL: GpuSceneHierarchyInstanceCullPush. instances + verdicts + view BDAs,
// then counts (x start slot, y count).
struct HierarchyInstanceCullPush {
    uint64_t instances = 0;
    uint64_t verdicts = 0;
    uint64_t view = 0;
    uint32_t counts[4] = {0u, 0u, 0u, 0u};
};
static_assert(sizeof(HierarchyInstanceCullPush) == 40);
static_assert(offsetof(HierarchyInstanceCullPush, counts) == 24);

} // namespace tour::gpu_scene
