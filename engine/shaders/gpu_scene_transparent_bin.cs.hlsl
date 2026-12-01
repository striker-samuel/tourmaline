// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md: assign each
// admitted transparent source a GLOBAL depth bucket (positive view-space depth,
// far-to-near bucket order), after a conservative 6-plane frustum cull of the
// instance's world-space sphere. Culled / behind-near / beyond-far sources are
// marked invalid (0xFFFFFFFF) so the select and count/scatter passes skip them.
#include "gpu_platform.hlsli"
#include "gpu_scene.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u
#define GPU_SCENE_MAX_BUCKETS 128u

// CPU mirror: WorldRenderer::GpuSceneTransparentSource (resolved instance id).
struct GpuSceneTransparentSource {
    uint node;
    uint meshId;
    uint materialId;
    uint instanceSlot;
    uint instanceGeneration;
};

struct GpuSceneTransparentSources {
    GpuSceneTransparentSource sources[GPU_SCENE_MAX_ROW_SLOTS];
};
struct GpuSceneInstances {
    GpuSceneInstanceRow rows[GPU_SCENE_MAX_ROW_SLOTS];
};
struct GpuSceneBuckets {
    uint buckets[GPU_SCENE_MAX_ROW_SLOTS];
};

struct GpuSceneTransparentBinPush {
    GPU_PTR_READ(GpuSceneTransparentSources) sources;
    GPU_PTR_READ(GpuSceneInstances) instances;
    GPU_PTR_WRITE(GpuSceneBuckets) buckets;
    DoubleFloat3 origin;        // camera world position (split double-float)
    float4 camFwdNear;          // xyz = camera forward, w = near plane (> 0)
    float4 farInvRange;         // x = far plane, y = 1/(far - near)
    float4 inwardPlanes[6];     // normal.xyz, d; relative to `origin`
    uint4 counts;               // x = sourceCount, y = bucketCount (<= 128)
};
GPU_PUSH(GpuSceneTransparentBinPush, pc);

[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint i = tid.x;
    if (i >= pc.counts.x || i >= GPU_SCENE_MAX_ROW_SLOTS)
        return;
    const GpuSceneTransparentSource src = pc.sources.Get().sources[i];
    if (src.instanceSlot >= GPU_SCENE_MAX_ROW_SLOTS) {
        pc.buckets.Get().buckets[i] = 0xFFFFFFFFu;
        return;
    }
    const GpuSceneInstanceRow row = pc.instances.Get().rows[src.instanceSlot];
    if (row.identity.x != src.instanceGeneration || row.identity.y != 1u) {
        pc.buckets.Get().buckets[i] = 0xFFFFFFFFu;
        return;
    }
    const GpuSceneInstance inst = row.value;
    const float3 rel = DoubleFloatRelative(inst.worldPosition, pc.origin);

    // Conservative frustum cull of the world-space sphere. Unknown/non-finite
    // bounds fail open (never prove invisibility); an all-pass frustum (the
    // validation harness) leaves every source visible.
    {
        const float3 bx = inst.basisX.xyz;
        const float3 by = inst.basisY.xyz;
        const float3 bz = inst.basisZ.xyz;
        const float3 center = rel + bx * inst.localSphere.x + by * inst.localSphere.y +
                              bz * inst.localSphere.z;
        const float basisSquared = dot(bx, bx) + dot(by, by) + dot(bz, bz);
        const float radius = sqrt(max(basisSquared, 0.0f)) * inst.localSphere.w;
        if (all(isfinite(center)) && isfinite(radius) && radius >= 0.0f) {
            [unroll]
            for (uint p = 0u; p < 6u; ++p) {
                const float4 plane = pc.inwardPlanes[p];
                const float d = dot(plane.xyz, center) + plane.w;
                if (!isfinite(d))
                    break; // fail open
                const float slack = 0.02f + 2e-6f * (abs(d) + radius + 1.0f);
                if (d < -(radius + slack)) {
                    pc.buckets.Get().buckets[i] = 0xFFFFFFFFu;
                    return;
                }
            }
        }
    }

    // Positive view-space depth of the origin point (matching the CPU oracle):
    // distance along the camera forward. bin 0 = farthest (far-to-near draw).
    const float depth = dot(rel, pc.camFwdNear.xyz);
    const float near = pc.camFwdNear.w;
    const float far = pc.farInvRange.x;
    if (!isfinite(depth) || depth <= near || depth >= far) {
        pc.buckets.Get().buckets[i] = 0xFFFFFFFFu;
        return;
    }
    const float t = (far - depth) * pc.farInvRange.y; // 0 = far, 1 = near
    const uint b = uint(clamp(t * float(pc.counts.y), 0.0f, float(pc.counts.y - 1u)));
    pc.buckets.Get().buckets[i] = b;
}
