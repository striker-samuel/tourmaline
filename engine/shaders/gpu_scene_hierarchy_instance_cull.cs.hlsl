// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Main and each shadow cascade receive dense candidate indices. A compact
// list of runs maps them back to the shared expansion. Keep the expanded slot
// in the verdict so work selection and raster still address the same row.
#include "gpu_platform.hlsli"
#include "gpu_scene.hlsli"
#include "gpu_scene_cull_view.hlsli"

#define GPU_SCENE_MAX_CANDIDATES 1048576u

struct GpuSceneCullVerdict {
    uint4 value; // x slot, y generation, z visible, w bypass
};
struct GpuSceneCullVerdicts {
    GpuSceneCullVerdict values[GPU_SCENE_MAX_CANDIDATES];
};
struct GpuSceneHierarchyViewRanges {
    uint2 values[GPU_SCENE_MAX_CANDIDATES]; // expanded slot, first candidate
};

struct GpuSceneHierarchyInstanceCullPush {
    GPU_PTR_READ(GpuSceneInstances) instances;
    GPU_PTR_WRITE(GpuSceneCullVerdicts) verdicts;
    GPU_PTR_READ(GpuSceneCullView) view;
    GPU_PTR_READ(GpuSceneHierarchyViewRanges) ranges;
    uint4 counts; // expanded slots, candidates, shadow filter, run count
};
GPU_PUSH(GpuSceneHierarchyInstanceCullPush, pcS);

[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= min(pcS.counts.y, GPU_SCENE_MAX_CANDIDATES))
        return;
    uint slot = tid.x;
    if (pcS.counts.w > GPU_SCENE_MAX_CANDIDATES) {
        pcS.verdicts.Get().values[tid.x].value = uint4(0xFFFFFFFFu, 0u, 0u, 0u);
        return;
    }
    if (pcS.counts.w != 0u) {
        uint first = 0u, end = pcS.counts.w;
        while (first + 1u < end) {
            const uint mid = (first + end) / 2u;
            if (pcS.ranges.Get().values[mid].y <= tid.x)
                first = mid;
            else
                end = mid;
        }
        const uint2 range = pcS.ranges.Get().values[first];
        const uint local = tid.x - range.y;
        if (range.y > tid.x || !gpu::ContainsRange(GpuSceneMaxSlots, range.x, local)) {
            pcS.verdicts.Get().values[tid.x].value = uint4(0xFFFFFFFFu, 0u, 0u, 0u);
            return;
        }
        slot = range.x + local;
    }
    GpuSceneInstanceRow row;
    if (!gpu::TryLoad(pcS.instances, pcS.counts.x, slot, row) || !gpu::IsLive(row)) {
        pcS.verdicts.Get().values[tid.x].value = uint4(0xFFFFFFFFu, 0u, 0u, 0u);
        return;
    }
    // Shadow-caster filter (counts.z != 0): only instances with the CastShadow
    // flag (refs.w bit 5) survive, so the cascade chain emits shadow casters
    // and never re-rasterizes non-casting instances into the shadow atlas.
    if (pcS.counts.z != 0u && (row.value.refs.w & (1u << 5)) == 0u) {
        pcS.verdicts.Get().values[tid.x].value = uint4(0xFFFFFFFFu, 0u, 0u, 0u);
        return;
    }
    const bool visible = GpuSceneSphereVisible(row.value, pcS.view.Get());
    // The generation must match the row's identity.x so the work-select's
    // `inst.identity.x == verdict.y` admission and the raster VS's
    // `row.identity.x == generation` recheck both pass for copied root rows
    // (their original generation) and synthetic rows (generation 1).
    pcS.verdicts.Get().values[tid.x].value =
        uint4(slot, row.identity.x, visible ? 1u : 0u, 0u);
}
