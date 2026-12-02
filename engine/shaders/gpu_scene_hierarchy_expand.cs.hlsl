// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Hierarchical (sub-hierarchy) instancing: expand each HierarchyInstance
// placement into per-node synthetic GpuSceneInstance rows, composing
// world = placement * local in-shader. The output is COMPACTED by the
// placement cull + prefix scan: a culled placement contributes zero rows, so
// the expanded stream only contains the visible placements' nodes.
#include "gpu_platform.hlsli"
#include "gpu_scene.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u

struct GpuSceneHierarchyInstances {
    GpuSceneHierarchyInstanceRow rows[GPU_SCENE_MAX_ROW_SLOTS];
};
struct GpuSceneHierarchyTransforms {
    GpuSceneHierarchyTransformRow rows[GPU_SCENE_MAX_ROW_SLOTS];
};
struct GpuSceneExpandedInstances {
    GpuSceneInstanceRow rows[GPU_SCENE_MAX_ROW_SLOTS];
};
struct GpuScenePlacementOffsets {
    uint values[1024];
};

struct GpuSceneHierarchyExpandPush {
    GPU_PTR_READ(GpuSceneHierarchyInstances) placements;
    GPU_PTR_READ(GpuSceneHierarchyTransforms) nodes;
    GPU_PTR_READ(GpuScenePlacementOffsets) offsets;
    GPU_PTR_WRITE(GpuSceneExpandedInstances) expanded;
    uint4 counts; // x placementCount, y stride (max nodes), z/w reserved
};
GPU_PUSH(GpuSceneHierarchyExpandPush, pcS);

[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint flat = tid.x;
    const uint stride = pcS.counts.y;
    if (stride == 0u)
        return;
    const uint placement = flat / stride;
    const uint nodeIdx = flat % stride;
    if (placement >= pcS.counts.x)
        return;

    const GpuSceneHierarchyInstanceRow pRow = pcS.placements.Get().rows[placement];
    if (pRow.identity.y != 1u)
        return;
    const GpuSceneHierarchyInstance p = pRow.value;
    if (nodeIdx >= p.hierarchyCount)
        return;
    // Culled placements are not written at all (their prefix count is zero).
    if (pcS.offsets.Get().values[placement + 1] == pcS.offsets.Get().values[placement])
        return;

    const GpuSceneHierarchyTransformRow nRow = pcS.nodes.Get().rows[p.transformStart + nodeIdx];
    if (nRow.identity.y != 1u)
        return;
    const GpuSceneHierarchyTransform node = nRow.value;
    if (node.refs.x == 0xFFFFFFFFu)
        return; // group node: no renderable row

    const GpuSceneInstance synth = GpuSceneComposeHierarchyInstance(p, node);
    GpuSceneInstanceRow result;
    result.value = synth;
    result.identity = uint4(0, 1, 0, 0); // generation 0, alive 1
    pcS.expanded.Get().rows[pcS.offsets.Get().values[placement] + nodeIdx] = result;
}
