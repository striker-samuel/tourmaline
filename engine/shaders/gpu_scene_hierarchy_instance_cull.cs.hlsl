// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Main and each shadow cascade receive dense candidate indices. A compact
// list of runs maps them back to the shared expansion. Keep the expanded slot
// in the verdict so work selection and raster still address the same row.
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
    float4 receiverPlanes[12];
    uint4 receiverInfo; // plane count, padding
};

struct GpuSceneHierarchyViewRanges {
    uint2 values[GPU_SCENE_MAX_CANDIDATES]; // expanded slot, first candidate
};

struct GpuSceneHierarchyInstanceCullPush {
    GPU_PTR_READ(GpuSceneExpandedInstances) instances;
    GPU_PTR_WRITE(GpuSceneCullVerdicts) verdicts;
    GPU_PTR_READ(GpuSceneHierarchyCullView) view;
    GPU_PTR_READ(GpuSceneHierarchyViewRanges) ranges;
    uint4 counts; // expanded slots, candidates, shadow filter, run count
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
    // Additional PCF shadow planes are in the same camera-relative frame.
    // The local sphere's exact affine support along n is r * |transpose(B) n|.
    // This also bounds mirrored and sheared meshes without inflating by sqrt(3).
    for (uint j = 0u; j < view.receiverInfo.x; ++j) {
        const float4 p = view.receiverPlanes[j];
        const float d = dot(p.xyz, center) + p.w;
        const float3 axis = float3(dot(bx, p.xyz), dot(by, p.xyz), dot(bz, p.xyz));
        const float reach = instance.localSphere.w * length(axis);
        const float slack = 0.02f + 2e-6f * (abs(d) + reach + 1.0f);
        if (isfinite(d) && isfinite(reach) && d < -(reach + slack))
            return false;
    }
    return true;
}

[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    if (tid.x >= pcS.counts.y)
        return;
    uint slot = tid.x;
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
        slot = range.x + (tid.x - range.y);
    }
    if (slot >= pcS.counts.x) {
        pcS.verdicts.Get().values[tid.x].value = uint4(0xFFFFFFFFu, 0u, 0u, 0u);
        return;
    }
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
