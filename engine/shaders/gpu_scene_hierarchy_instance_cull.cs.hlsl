// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Direct per-instance frustum cull for the hierarchy-expanded synthetic
// instances. Unlike the leaf-driven cull (gpu_scene_instance_cull), these
// transient rows have no CPU leaf membership: one thread per expanded slot
// frustum-tests the row's sphere and writes a dense cull verdict that the
// existing compact -> work-select -> raster chain consumes.
#include "gpu_platform.hlsli"
#include "gpu_scene.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u
#define GPU_SCENE_MAX_CANDIDATES 1048576u

struct GpuSceneExpandedInstances {
    GpuSceneInstanceRow rows[GPU_SCENE_MAX_ROW_SLOTS];
};
struct GpuSceneCullVerdict {
    uint4 value; // x slot, y generation, z visible, w bypass
};
struct GpuSceneCullVerdicts {
    GpuSceneCullVerdict values[GPU_SCENE_MAX_CANDIDATES];
};
struct GpuSceneHierarchyCullView {
    DoubleFloat3 origin;
    float4 inwardPlanes[6];
};

struct GpuSceneHierarchyInstanceCullPush {
    GPU_PTR_READ(GpuSceneExpandedInstances) instances;
    GPU_PTR_WRITE(GpuSceneCullVerdicts) verdicts;
    GPU_PTR_READ(GpuSceneHierarchyCullView) view;
    uint4 counts; // x start slot, y count, z/w reserved
};
GPU_PUSH(GpuSceneHierarchyInstanceCullPush, pcS);

bool HierarchySphereVisible(GpuSceneInstance instance, GpuSceneHierarchyCullView view) {
    const float3 translation =
        instance.worldPosition.high.xyz - view.origin.high.xyz +
        (instance.worldPosition.low.xyz - view.origin.low.xyz);
    const float3 bx = instance.basisX.xyz;
    const float3 by = instance.basisY.xyz;
    const float3 bz = instance.basisZ.xyz;
    const float3 local = instance.localSphere.xyz;
    const float3 center = translation + bx * local.x + by * local.y + bz * local.z;
    const float basisSquared = dot(bx, bx) + dot(by, by) + dot(bz, bz);
    const float radius = sqrt(max(basisSquared, 0.0f)) * instance.localSphere.w;
    if (!all(isfinite(center)) || !isfinite(radius) || radius < 0.0f)
        return true;
    [unroll]
    for (uint plane = 0; plane < 6u; ++plane) {
        const float4 p = view.inwardPlanes[plane];
        const float d = dot(p.xyz, center) + p.w;
        if (!isfinite(d) || !all(isfinite(p)))
            return true;
        const float slack = 0.02f + 2e-6f * (abs(d) + radius + 1.0f);
        if (d < -(radius + slack))
            return false;
    }
    return true;
}

[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint slot = pcS.counts.x + tid.x;
    if (slot >= pcS.counts.x + pcS.counts.y)
        return;
    const GpuSceneInstanceRow row = pcS.instances.Get().rows[slot];
    if (row.identity.y != 1u) {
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
    const bool visible = HierarchySphereVisible(row.value, pcS.view.Get());
    // The generation must match the row's identity.x so the work-select's
    // `inst.identity.x == verdict.y` admission and the raster VS's
    // `row.identity.x == generation` recheck both pass for copied root rows
    // (their original generation) and synthetic rows (generation 1).
    pcS.verdicts.Get().values[tid.x].value =
        uint4(slot, row.identity.x, visible ? 1u : 0u, 0u);
}
