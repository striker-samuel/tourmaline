// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Hierarchical (sub-hierarchy) instancing: expand each HierarchyInstance
// placement into per-node synthetic GpuSceneInstance rows, composing
// world = placement * local in-shader. The output stream is laid out as
// [non-cell rows (copied), synthetic rows (flat placement * stride + nodeIdx)];
// culled placements and group nodes are written as not-alive rows. The result
// is a single transient instance buffer the work/raster stages read instead of
// the persistent flat table.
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
struct GpuScenePlacementCounts {
    uint values[1024];
};

struct GpuSceneHierarchyExpandPush {
    GPU_PTR_READ(GpuSceneHierarchyInstances) placements;
    GPU_PTR_READ(GpuSceneHierarchyTransforms) nodes;
    GPU_PTR_READ(GpuScenePlacementCounts) counts;
    GPU_PTR_READ(GpuSceneExpandedInstances) persistent; // the flat non-cell rows
    GPU_PTR_WRITE(GpuSceneExpandedInstances) expanded;
    uint4 countsInfo; // x placementCount, y stride, z nonCellCount, w reserved
};
GPU_PUSH(GpuSceneHierarchyExpandPush, pcS);

[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint flat = tid.x;
    const uint nonCell = pcS.countsInfo.z;
    GpuSceneInstanceRow empty;
    empty.value = (GpuSceneInstance)0;
    empty.identity = uint4(0, 0, 0, 0);

    // Copy the flat non-cell rows verbatim (they keep their slots).
    if (flat < nonCell) {
        const GpuSceneInstanceRow row = pcS.persistent.Get().rows[flat];
        pcS.expanded.Get().rows[flat] = row;
        return;
    }

    const uint stride = pcS.countsInfo.y;
    if (stride == 0u) {
        pcS.expanded.Get().rows[flat] = empty;
        return;
    }
    const uint local = flat - nonCell;
    const uint placement = local / stride;
    const uint nodeIdx = local % stride;

    if (placement >= pcS.countsInfo.x) {
        pcS.expanded.Get().rows[flat] = empty;
        return;
    }
    if (pcS.counts.Get().values[placement] == 0u) {
        pcS.expanded.Get().rows[flat] = empty;
        return;
    }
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
    // The compact/work stages require a nonzero generation to admit a verdict;
    // synthetic rows use generation 1 (they are rebuilt every frame, so the
    // exact value is irrelevant as long as it matches the cull verdict's y).
    result.identity = uint4(1u, 1u, 0u, 0u);
    pcS.expanded.Get().rows[flat] = result;
}
