// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Hierarchical-instancing coarse cull: frustum-test each HierarchyInstance
// placement against its aggregate cell AABB, writing a per-placement visible
// count (hierarchyCount when visible, 0 when culled) that the prefix scan +
// expand stages consume to compact the shared range into per-node work.
#include "gpu_platform.hlsli"
#include "gpu_scene.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u

struct GpuSceneHierarchyInstances {
    GpuSceneHierarchyInstanceRow rows[GPU_SCENE_MAX_ROW_SLOTS];
};
struct GpuScenePlacementCounts {
    uint values[GPU_SCENE_MAX_ROW_SLOTS];
};
// Render-origin-relative frustum (mirror GpuSceneCullView in the instance cull).
struct GpuSceneHierarchyCullView {
    DoubleFloat3 origin;
    float4 inwardPlanes[6];
};

struct GpuSceneHierarchyCullPush {
    GPU_PTR_READ(GpuSceneHierarchyInstances) placements;
    GPU_PTR_WRITE(GpuScenePlacementCounts) counts;
    GPU_PTR_READ(GpuSceneHierarchyCullView) view;
    uint4 countsInfo; // x placementCount, y/w/z reserved
};
GPU_PUSH(GpuSceneHierarchyCullPush, pcS);

// Placement linear part applied to a column vector (no translation) — the
// aggregate center is a point in cell-root space, so translation is added
// separately below.
float3 PlacementRotScale(GpuSceneHierarchyInstance p, float3 v) {
    float3 s, c;
    sincos(radians(p.rotate.xyz), s, c);
    v *= p.scale.xyz;
    v = float3(c.z * v.x - s.z * v.y, s.z * v.x + c.z * v.y, v.z);
    v = float3(c.y * v.x + s.y * v.z, v.y, -s.y * v.x + c.y * v.z);
    return float3(v.x, c.x * v.y - s.x * v.z, s.x * v.y + c.x * v.z);
}

[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint slot = tid.x;
    if (slot >= pcS.countsInfo.x) {
        return;
    }
    const GpuSceneHierarchyInstanceRow row = pcS.placements.Get().rows[slot];
    if (row.identity.y != 1u) {
        pcS.counts.Get().values[slot] = 0u;
        return;
    }
    const GpuSceneHierarchyInstance p = row.value;
    // Pass-all (countsInfo.y != 0): keep every placement alive so the shadow
    // instance-cull sees off-screen casters (a placement outside the main
    // frustum can still cast a shadow into view). The per-view instance-cull
    // does the actual filtering.
    if (pcS.countsInfo.y != 0u) {
        pcS.counts.Get().values[slot] = p.hierarchyCount;
        return;
    }
    // Aggregate AABB -> bounding sphere in cell-root space.
    const float3 half = (p.boundsMax.xyz - p.boundsMin.xyz) * 0.5f;
    const float3 centerLocal = p.boundsMin.xyz + half;
    const float radiusLocal = length(half);
    // World sphere under placement: linear part scales/rotates the sphere
    // (radius scales by the max axis scale; rotations preserve it), then the
    // translation offsets the center.
    const float3 center = PlacementRotScale(p, centerLocal) + p.translate.xyz;
    const float maxScale = max(p.scale.x, max(p.scale.y, p.scale.z));
    const float radius = radiusLocal * maxScale;
    // Rebase against the render origin.
    const float3 centerRelative =
        center - pcS.view.Get().origin.high.xyz - pcS.view.Get().origin.low.xyz;
    bool visible = true;
    if (!all(isfinite(centerRelative)) || !isfinite(radius) || radius < 0.0f) {
        visible = true; // unknown bounds never cull
    } else {
        [unroll]
        for (uint plane = 0; plane < 6u; ++plane) {
            const float4 pl = pcS.view.Get().inwardPlanes[plane];
            const float d = dot(pl.xyz, centerRelative) + pl.w;
            if (!isfinite(d) || !all(isfinite(pl))) {
                visible = true;
                break;
            }
            const float slack = 0.02f + 2e-6f * (abs(d) + radius + 1.0f);
            if (d < -(radius + slack)) {
                visible = false;
                break;
            }
        }
    }
    pcS.counts.Get().values[slot] = visible ? p.hierarchyCount : 0u;
}
