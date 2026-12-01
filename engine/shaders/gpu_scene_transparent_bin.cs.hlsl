// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Stage B of docs/gpu_scene_transparent_tile_depth_binning.md: assign each
// admitted transparent source a GLOBAL depth bucket (positive view-space depth,
// far-to-near bucket order), after a conservative 6-plane frustum cull of the
// instance's world-space sphere. Culled / behind-near / beyond-far sources are
// marked invalid (0xFFFFFFFF). Also counts the per-block surviving sources so
// the compaction scan can build dense bases without a separate count pass.
#include "gpu_platform.hlsli"
#include "gpu_scene.hlsli"

#define GPU_SCENE_MAX_ROW_SLOTS 4194304u
#define GPU_SCENE_MAX_BUCKETS 128u
#define GPU_SCENE_GROUP 256u
#define GPU_SCENE_MAX_BLOCKS (GPU_SCENE_MAX_ROW_SLOTS / GPU_SCENE_GROUP)
#define GPU_SCENE_INVALID 0xFFFFFFFFu

// CPU mirror: WorldRenderer::GpuSceneTransparentSource (resolved instance id).
struct GpuSceneTransparentSource {
    uint node;
    uint meshId;
    uint materialId;
    uint instanceSlot;
    uint instanceGeneration;
    uint leafSlot; // dense Database.leaves slot (InvalidIndex = fail open)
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
struct BlockCounts { uint values[GPU_SCENE_MAX_BLOCKS]; };
struct LeafMask { uint visible[GPU_SCENE_MAX_ROW_SLOTS]; };

struct GpuSceneTransparentBinPush {
    GPU_PTR_READ(GpuSceneTransparentSources) sources;
    GPU_PTR_READ(GpuSceneInstances) instances;
    GPU_PTR_READ(LeafMask) leafMask;
    GPU_PTR_WRITE(GpuSceneBuckets) buckets;
    GPU_PTR_WRITE(BlockCounts) validBlockCounts;
    DoubleFloat3 origin;        // camera world position (split double-float)
    float4 camFwdNear;          // xyz = camera forward, w = near plane (> 0)
    float4 farInvRange;         // x = far plane, y = 1/(far - near)
    float4 inwardPlanes[6];     // normal.xyz, d; relative to `origin`
    uint4 counts;               // x = sourceCount, y = bucketCount (<= 128)
};
GPU_PUSH(GpuSceneTransparentBinPush, pc);

groupshared uint g_valid;

[numthreads(GPU_SCENE_GROUP, 1, 1)]
void mainCS(uint3 gid : SV_GroupID, uint3 lane : SV_GroupThreadID) {
    const uint block = gid.x;
    if (block >= GPU_SCENE_MAX_BLOCKS)
        return;
    if (lane.x == 0u)
        g_valid = 0u;
    GroupMemoryBarrierWithGroupSync();

    const uint i = block * GPU_SCENE_GROUP + lane.x;
    uint b = GPU_SCENE_INVALID;
    if (i < pc.counts.x && i < GPU_SCENE_MAX_ROW_SLOTS) {
        const GpuSceneTransparentSource src = pc.sources.Get().sources[i];
        // Broad-phase leaf cull: skip the instance gather entirely for sources
        // whose spatial leaf is invisible this frame.
        const bool leafVisible = src.leafSlot >= GPU_SCENE_MAX_ROW_SLOTS ||
                                 pc.leafMask.Get().visible[src.leafSlot] != 0u;
        if (leafVisible && src.instanceSlot < GPU_SCENE_MAX_ROW_SLOTS) {
            const GpuSceneInstanceRow row = pc.instances.Get().rows[src.instanceSlot];
            if (row.identity.x == src.instanceGeneration && row.identity.y == 1u) {
                const GpuSceneInstance inst = row.value;
                const float3 rel = DoubleFloatRelative(inst.worldPosition, pc.origin);
                // Conservative frustum cull of the world-space sphere; unknown
                // bounds fail open (never prove invisibility).
                bool culled = false;
                {
                    const float3 bx = inst.basisX.xyz;
                    const float3 by = inst.basisY.xyz;
                    const float3 bz = inst.basisZ.xyz;
                    const float3 center = rel + bx * inst.localSphere.x +
                                          by * inst.localSphere.y + bz * inst.localSphere.z;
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
                                culled = true;
                                break;
                            }
                        }
                    }
                }
                // Positive view-space depth of the origin point (matching the
                // CPU oracle); bin 0 = farthest (far-to-near draw).
                if (!culled) {
                    const float depth = dot(rel, pc.camFwdNear.xyz);
                    const float near = pc.camFwdNear.w;
                    const float far = pc.farInvRange.x;
                    if (isfinite(depth) && depth > near && depth < far) {
                        const float t = (far - depth) * pc.farInvRange.y; // 0 = far, 1 = near
                        b = uint(clamp(t * float(pc.counts.y), 0.0f, float(pc.counts.y - 1u)));
                    }
                }
            }
        }
        pc.buckets.Get().buckets[i] = b;
        if (b != GPU_SCENE_INVALID)
            InterlockedAdd(g_valid, 1u);
    }
    GroupMemoryBarrierWithGroupSync();
    if (lane.x == 0u)
        pc.validBlockCounts.Get().values[block] = g_valid;
}
