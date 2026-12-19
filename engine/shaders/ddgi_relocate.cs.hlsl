// SPDX-License-Identifier: MIT
#define CONTACT_SHADOW_PASS
#include "common.hlsli"
#include "ddgi_terrain.hlsli"

// Escape an embedded origin through the closest observed backface exit.
// Keep the offset within its probe cell; classification handles probes that
// cannot be relocated safely.

[[vk::binding(8, 0)]]
RaytracingAccelerationStructure rayScene;

struct DdgiRelocatePush {
    GPU_PTR_WRITE(DdgiRelocationBuffer) relocation;
    float originX, originY, originZ, spacing;
    uint dimX, dimY, dimZ, probes;
    float maxDistance;
    uint relocate;
    DdgiTerrain terrain;
};
GPU_PUSH(DdgiRelocatePush, sp);

[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint probe = tid.x;
    if (probe >= sp.probes)
        return;
    const uint3 dims = uint3(sp.dimX, sp.dimY, sp.dimZ);
    const float3 origin = float3(sp.originX, sp.originY, sp.originZ);
    const float3 worldPos = origin + float3(DdgiGridCoord(probe, dims)) * sp.spacing;

    const float clearance = max(0.02f, .05f * sp.spacing);
    const float limit = .45f * sp.spacing;
    float lift = DdgiGroundLift(sp.terrain, worldPos, clearance);
    // Negative W invalidates every bin and prevents tracing buried probes.
    if (lift > limit || sp.relocate == 0u) {
        bool buried = lift >= clearance;
        sp.relocation.Get().values[probe] = float4(0, 0, 0, buried ? -1.f : 0.f);
        return;
    }
    const float3 axes[6] = { float3(1, 0, 0),  float3(-1, 0, 0), float3(0, 1, 0),
                             float3(0, -1, 0), float3(0, 0, 1),  float3(0, 0, -1) };
    float closestExit = sp.maxDistance;
    int bestAxis = -1;
    [unroll]
    for (uint a = 0; a < 6; ++a) {
        RayDesc ray;
        ray.Origin = worldPos + float3(0,lift,0);
        ray.Direction = axes[a];
        ray.TMin = 0.001;
        ray.TMax = sp.maxDistance;
        RayQuery<RAY_FLAG_NONE> q;
        q.TraceRayInline(rayScene, RAY_FLAG_NONE, 0xff, ray);
        while (q.Proceed()) {}
        if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT &&
            !q.CommittedTriangleFrontFace() && q.CommittedRayT() < closestExit) {
            closestExit = q.CommittedRayT();
            bestAxis = int(a);
        }
    }

    const float move = closestExit + max(0.002f, sp.spacing * 0.05f);
    float3 offset = float3(0, lift, 0);
    if (bestAxis >= 0 && move <= limit) {
        float3 candidate = offset + axes[bestAxis] * move;
        if (length(candidate) <= limit &&
            DdgiGroundLift(sp.terrain, worldPos + candidate, .004f) == 0.f)
            offset = candidate;
    }
    sp.relocation.Get().values[probe] = float4(offset, 0.0f);
}
