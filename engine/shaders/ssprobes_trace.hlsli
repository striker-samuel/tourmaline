// SPDX-License-Identifier: MIT
#pragma once
#include "ddgi_common.hlsli"

// Screen-space probe trace adapter: one unified hit result, hardware TLAS/BLAS
// inline ray query only (the SDF octree backend was removed).

struct SsProbeHit {
    bool valid;
    float3 baseColor;
    float emissive;
    float metallic;
    float3 normal;
};

[[vk::binding(8, 0)]]
RaytracingAccelerationStructure rayScene;

// Hardware RT backend: inline ray query against the shared TLAS/BLAS with the
// per-TLAS-instance compact material. No per-hit normal is exposed by the
// inline query (CommittedTriangleVertexPositions is unavailable), so the
// up-facing sky is the ambient normal proxy — the DDGI hardware-RT convention.
SsProbeHit SsProbeTrace(GPU_PTR_READ(RayMaterialBuffer) rayMaterials,
                        float3 origin, float3 dir, float maxDist) {
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = dir;
    ray.TMin = 0.001f;
    ray.TMax = maxDist;
    RayQuery<RAY_FLAG_NONE> q;
    q.TraceRayInline(rayScene, RAY_FLAG_NONE, 0xff, ray);
    while (q.Proceed()) {}
    SsProbeHit result = (SsProbeHit)0;
    if (q.CommittedStatus() == COMMITTED_TRIANGLE_HIT) {
        const RayMaterial m = rayMaterials.Get().items[q.CommittedInstanceIndex()];
        result.valid = true;
        result.baseColor = max(m.albedoEmissive.rgb, 0.0f);
        result.emissive = max(m.albedoEmissive.w, 0.0f);
        result.metallic = saturate(m.pbr.x);
        result.normal = float3(0.0f, 1.0f, 0.0f);
    }
    return result;
}
