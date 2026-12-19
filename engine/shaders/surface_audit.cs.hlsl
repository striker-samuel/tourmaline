// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Opt-in audit of the actual TLAS after an in-frame position update.
#include "gpu_platform.hlsli"
[[vk::binding(8, 0)]] RaytracingAccelerationStructure rayScene;
struct Result { float depth; };
struct Push { GPU_PTR(Result) result; float x; float y; float z; };
GPU_PUSH(Push, pc);
[numthreads(1,1,1)]
void mainCS() {
    RayDesc ray;
    ray.Origin = float3(pc.x, pc.y + 0.05f, pc.z);
    ray.Direction = float3(0, -1, 0);
    ray.TMin = 0.0f;
    ray.TMax = 0.3f;
    RayQuery<RAY_FLAG_FORCE_OPAQUE> q;
    q.TraceRayInline(rayScene, RAY_FLAG_NONE, 0xff, ray);
    while (q.Proceed()) {}
    pc.result.Get().depth = q.CommittedStatus() == COMMITTED_TRIANGLE_HIT ? q.CommittedRayT() - 0.05f : -1.0f;
}
