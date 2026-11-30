// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md: assign each
// admitted transparent source a GLOBAL depth bucket (positive view-space depth,
// far-to-near bucket order). This is the cull + depth-quantize foundation; the
// count/prefix/scatter + indirect build + per-bucket draw land on top of it.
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
    DoubleFloat3 origin;   // camera world position (split double-float)
    float4 camFwdNear;     // xyz = camera forward, w = near plane (> 0)
    float4 farInvRange;    // x = far plane, y = 1/(far - near)
    uint4 counts;          // x = sourceCount, y = bucketCount (<= 128)
};
GPU_PUSH(GpuSceneTransparentBinPush, pc);

// Positive view-space depth: distance along the camera forward. Behind the
// near plane or beyond the far plane is uncullable at this stage (fail open);
// a zero bucketCount is invalid and the caller must not dispatch.
[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint i = tid.x;
    if (i >= pc.counts.x || i >= GPU_SCENE_MAX_ROW_SLOTS)
        return;
    const GpuSceneTransparentSource src = pc.sources.Get().sources[i];
    // Invalid identity: mark uncullable (UINT32_MAX) so downstream never drops it.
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
    const float depth = dot(rel, pc.camFwdNear.xyz);
    const float near = pc.camFwdNear.w;
    const float far = pc.farInvRange.x;
    if (!isfinite(depth) || depth <= near || depth >= far) {
        pc.buckets.Get().buckets[i] = 0xFFFFFFFFu; // outside the bucketed range
        return;
    }
    // bin 0 = farthest (far-to-near draw order). Bucket index stays monotonic in
    // depth so the draw walks bin 0..B-1 back-to-front.
    const float t = (far - depth) * pc.farInvRange.y; // 0 = far, 1 = near
    const uint b = uint(clamp(t * float(pc.counts.y), 0.0f, float(pc.counts.y - 1u)));
    pc.buckets.Get().buckets[i] = b;
}
