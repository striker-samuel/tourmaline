// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Hierarchical (sub-hierarchy) instancing: expand each HierarchyInstance
// placement into per-node synthetic GpuSceneInstance rows, composing
// world = placement * local in-shader. A persistent prefix keeps its slot
// identities. Each selected placement contributes exactly its own node count
// after the prefix. Group nodes are written as inactive rows.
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
struct GpuScenePlacementRanges {
    uint2 values[GPU_SCENE_MAX_ROW_SLOTS]; // placement slot, first synthetic row
};

struct GpuSceneHierarchyExpandPush {
    GPU_PTR_READ(GpuSceneHierarchyInstances) placements;
    GPU_PTR_READ(GpuSceneHierarchyTransforms) nodes;
    GPU_PTR_READ(GpuScenePlacementRanges) ranges;
    GPU_PTR_READ(GpuSceneExpandedInstances) persistent; // the flat non-cell rows
    GPU_PTR_WRITE(GpuSceneExpandedInstances) expanded;
    uint4 countsInfo; // x range count, y uniform stride or 0, z persistent rows, w total output rows
};
GPU_PUSH(GpuSceneHierarchyExpandPush, pcS);

[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint flat = tid.x;
    if (flat >= pcS.countsInfo.w)
        return; // padding lanes in the final group have no output row
    const uint nonCell = pcS.countsInfo.z;
    GpuSceneInstanceRow empty;
    empty.value = (GpuSceneInstance)0;
    empty.identity = uint4(0, 0, 0, 0);

    // Keep persistent slot identities, excluding the prototypes emitted below.
    if (flat < nonCell) {
        GpuSceneInstanceRow row = pcS.persistent.Get().rows[flat];
        if ((row.value.refs.w & (1u << 19)) != 0u) // InstanceFlagHierarchyPrototype
            row = empty;
        pcS.expanded.Get().rows[flat] = row;
        return;
    }

    const uint local = flat - nonCell;
    const uint stride = pcS.countsInfo.y;
    uint index = 0u;
    if (stride != 0u) {
        index = local / stride;
    } else {
        // Mixed prototype sizes. Find the last range starting at or before local.
        uint end = pcS.countsInfo.x;
        while (index + 1u < end) {
            uint mid = (index + end) / 2u;
            if (pcS.ranges.Get().values[mid].y <= local)
                index = mid;
            else
                end = mid;
        }
    }
    if (index >= pcS.countsInfo.x) {
        pcS.expanded.Get().rows[flat] = empty;
        return;
    }
    const uint2 range = pcS.ranges.Get().values[index];
    const uint placement = range.x;
    const uint nodeIdx = local - range.y;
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
