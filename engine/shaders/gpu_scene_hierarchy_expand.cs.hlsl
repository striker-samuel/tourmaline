// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Hierarchical (sub-hierarchy) instancing: expand each HierarchyInstance
// placement into per-node synthetic GpuSceneInstance rows, composing
// world = placement * local in-shader. The output feeds the same cull ->
// work-select -> raster chain the flat Instance path uses, so the CPU only
// uploads the shared node range + the placements instead of one flat Instance
// row per cell node.
//
// Layout: FLAT (placement * stride + nodeIndex), stride = max hierarchyCount
// across placements. Non-renderable nodes (group nodes, refs.x == InvalidIndex)
// are written with identity.y == 0 so downstream consumers skip them.
#include "gpu_platform.hlsli"
#include "gpu_scene.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u

// Bounded flat capacity: max placements * max stride. The CPU clamps the
// dispatch to placementCount * stride; the write buffer is sized for this.
struct GpuSceneHierarchyInstances {
    GpuSceneHierarchyInstanceRow rows[GPU_SCENE_MAX_ROW_SLOTS];
};
struct GpuSceneHierarchyTransforms {
    GpuSceneHierarchyTransformRow rows[GPU_SCENE_MAX_ROW_SLOTS];
};
struct GpuSceneExpandedInstances {
    GpuSceneInstanceRow rows[GPU_SCENE_MAX_ROW_SLOTS];
};

struct GpuSceneHierarchyExpandPush {
    GPU_PTR_READ(GpuSceneHierarchyInstances) placements;
    GPU_PTR_READ(GpuSceneHierarchyTransforms) nodes;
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

    // Sentinel: a non-renderable slot must still be written as not-alive so
    // the transient buffer never carries the previous frame's garbage.
    GpuSceneInstanceRow empty;
    empty.value = (GpuSceneInstance)0;
    empty.identity = uint4(0, 0, 0, 0);

    const GpuSceneHierarchyInstanceRow pRow = pcS.placements.Get().rows[placement];
    if (pRow.identity.y != 1u) {
        pcS.expanded.Get().rows[flat] = empty;
        return;
    }
    const GpuSceneHierarchyInstance p = pRow.value;
    if (nodeIdx >= p.hierarchyCount) {
        pcS.expanded.Get().rows[flat] = empty;
        return;
    }
    const GpuSceneHierarchyTransformRow nRow = pcS.nodes.Get().rows[p.transformStart + nodeIdx];
    if (nRow.identity.y != 1u) {
        pcS.expanded.Get().rows[flat] = empty;
        return;
    }
    const GpuSceneHierarchyTransform node = nRow.value;
    if (node.refs.x == 0xFFFFFFFFu) {
        pcS.expanded.Get().rows[flat] = empty;
        return;
    }
    const GpuSceneInstance synth = GpuSceneComposeHierarchyInstance(p, node);
    GpuSceneInstanceRow result;
    result.value = synth;
    result.identity = uint4(0, 1, 0, 0); // generation 0, alive 1
    pcS.expanded.Get().rows[flat] = result;
}
