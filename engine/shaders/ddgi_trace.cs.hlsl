// SPDX-License-Identifier: MIT
#define CONTACT_SHADOW_PASS
#include "ddgi_trace_shared.hlsli"

[[vk::binding(8, 0)]]
RaytracingAccelerationStructure rayScene;

// Hardware-RT DDGI trace: sky misses + material hit lighting (compact
// per-instance albedo/emissive/metallic), plus distance moments for the
// Chebyshev visibility.
struct DdgiTracePush {
    GPU_PTR_READ(FrameUniforms) frameUniforms;
    GPU_PTR_WRITE(DdgiRayBuffer) scratch;
    float originX, originY, originZ, spacing;
    uint dimX, dimY, dimZ, rays;
    float maxDistance;
    uint updateIndex;
    GPU_PTR_READ(DdgiIrrBuffer) oldIrr; // skip unchanged carried probes
    GPU_PTR_READ(RayMaterialBuffer) rayMaterials; // per-TLAS-instance material
    GPU_PTR_READ(DdgiRelocationBuffer) relocation; // per-probe relocation offset
    int deltaX, deltaY, deltaZ; // scroll delta (probe units) for the carry test
    uint reset; // 1 = trace everything (first frame / spacing change)
    GPU_PTR_READ(GpuPositions) positions; // static vertex positions (hit normal)
    GPU_PTR_READ(GpuIndices) indices;     // static triangle indices (hit normal)
    float indirectScale; // secondary path scale (0 = off)
    float sunScale;      // direct-sun scale (0 = off)
    uint traceAll;       // 1 = re-trace every probe each frame (no 1/4 subset)
    uint bounces; // diffuse continuations after the primary ray
};
GPU_PUSH(DdgiTracePush, sp);

// Stateless sampling at the same lattice point must agree across pages,
// solar keys and probe scrolls. Mix the ray sequence, never the light key.
uint DdgiMix(uint v) {
    v ^= v >> 16;
    v *= 0x7feb352du;
    v ^= v >> 15;
    v *= 0x846ca68bu;
    return v ^ (v >> 16);
}

float3 DdgiCosineDirection(float3 n, uint seed) {
    float2 u = float2(DdgiMix(seed) >> 8, DdgiMix(seed ^ 0x9e3779b9u) >> 8) / 16777216.0f;
    float3 t = normalize(cross(abs(n.y) < 0.99f ? float3(0,1,0) : float3(1,0,0), n));
    float angle = 2.0f * DDGI_PI * u.y;
    return sqrt(u.x) * (t * cos(angle) + cross(n, t) * sin(angle)) + n * sqrt(1.0f - u.x);
}

[numthreads(64, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    uint rayIndex = tid.x;
    uint probe = tid.y;
    uint3 dims = uint3(sp.dimX, sp.dimY, sp.dimZ);
    if (rayIndex >= sp.rays || probe >= dims.x * dims.y * dims.z)
        return;

    // Incremental tracing: carried probes (their world position existed last
    // frame) are re-traced only on their rotating-subset turn; scrolled-in
    // probes and the reset frame trace everything. Skipped probes leave the
    // scratch stale — the blend copies the carried history instead.
    const float3 offset = sp.relocation.Get().values[probe].xyz;
    if (sp.reset == 0u && sp.traceAll == 0u) {
        uint oldProbe;
        const bool carry = DdgiProbeCarried(int3(DdgiGridCoord(probe, dims)),
                                            int3(sp.deltaX, sp.deltaY, sp.deltaZ), dims, oldProbe);
        if (carry && !DdgiProbeTraced(probe, sp.updateIndex)) {
            if (DdgiSameOrigin(offset, DdgiHistoryOffset(sp.oldIrr, oldProbe)))
                return;
        }
    }

    float3 direction = DdgiRayDirection(rayIndex, sp.rays, sp.updateIndex);
    float3 origin = float3(sp.originX, sp.originY, sp.originZ)
        + float3(DdgiGridCoord(probe, dims)) * sp.spacing
        + offset;
    RayDesc ray;
    ray.Origin = origin;
    ray.Direction = direction;
    ray.TMin = 0.001;
    ray.TMax = sp.maxDistance;
    DdgiRay result = DdgiEmptyRay(direction, sp.maxDistance);
    FrameUniforms frame = sp.frameUniforms.Get();
    const float3 sun = frame.env.sunDirection.xyz;
    const float3 sunDir = sun * rsqrt(max(dot(sun, sun), 1e-8f));
    const uint3 cell = asuint(origin);
    uint seed = DdgiMix(cell.x ^ DdgiMix(cell.y ^ DdgiMix(cell.z))) ^
                DdgiMix(rayIndex + sp.rays * sp.updateIndex);
    float3 throughput = 1.0f;

    // Integrate a bounded diffuse path. Secondary hits can fall outside the
    // probe volume. Only the first ray supplies moments and classification.
    [loop]
    for (uint depth = 0u; depth <= sp.bounces; ++depth) {
        RayQuery<RAY_FLAG_NONE> q;
        q.TraceRayInline(rayScene, RAY_FLAG_NONE, 0xff, ray);
        while (q.Proceed()) {}
        if (q.CommittedStatus() != COMMITTED_TRIANGLE_HIT) {
            result.radiance += throughput * DdgiSkyRadiance(frame, ray.Direction);
            break;
        }
        const bool frontFace = q.CommittedTriangleFrontFace();
        if (depth == 0u) {
            result.distance = q.CommittedRayT();
            result.flags = frontFace ? 1 : 2;
        }
        if (!frontFace)
            break;

        const uint instanceId = q.CommittedInstanceIndex();
        const RayMaterial mat = sp.rayMaterials.Get().items[instanceId];
        float3 baseColor;
        float metallic;
        RayHitMaterial(mat, baseColor, metallic);
        const float emissive = max(mat.albedoEmissive.w, 0.0f);
        const float3 diffuse = baseColor * (1.0f - metallic);

        const float3 hitPoint = ray.Origin + ray.Direction * q.CommittedRayT();

        // Hit normal from the triangle's three vertices (flat shading),
        // fetched through the same static position/index monoblocks the
        // BLAS references (firstIndex/baseVertex map the committed
        // primitive straight to its vertices).
        const uint primIndex = q.CommittedPrimitiveIndex();
        const uint i0 = sp.indices.Get().values[mat.firstIndex + primIndex * 3u + 0u];
        const uint i1 = sp.indices.Get().values[mat.firstIndex + primIndex * 3u + 1u];
        const uint i2 = sp.indices.Get().values[mat.firstIndex + primIndex * 3u + 2u];
        // The fetched vertices are in OBJECT space; the ray + sun directions
        // are WORLD space. Transform the edges by the committed instance's
        // object-to-world before crossing, so the normal (and the NdotL,
        // shadow bias and bounce direction derived from it) are world
        // space. (float3x3 drops the translation — edges are directions.)
        const float3x4 objectToWorld = q.CommittedObjectToWorld3x4();
        const float3 e1 = mul((float3x3)objectToWorld,
                              DdgiPosition(sp.positions, mat.baseVertex + i1) -
                                  DdgiPosition(sp.positions, mat.baseVertex + i0));
        const float3 e2 = mul((float3x3)objectToWorld,
                              DdgiPosition(sp.positions, mat.baseVertex + i2) -
                                  DdgiPosition(sp.positions, mat.baseVertex + i0));
        float3 normal = cross(e1, e2);
        const float normalLen2 = dot(normal, normal);
        normal = normalLen2 > 1e-8f ? normal * rsqrt(normalLen2) : -ray.Direction;
        if (dot(normal, ray.Direction) > 0.0f)
            normal = -normal; // face the air side (toward the ray origin)

        result.radiance += throughput * baseColor * emissive;
        // Keep the offset local to the hit, independent of cascade spacing.
        const float3 start = hitPoint + normal * 0.004f;
        const float ndl = saturate(dot(normal, sunDir));
        if (sp.sunScale > 0.0f && frame.env.sunColor.w > 0.0f && ndl > 0.0f) {
            RayDesc sunRay;
            sunRay.Origin = start;
            sunRay.Direction = sunDir;
            sunRay.TMin = 0.0f;
            sunRay.TMax = sp.maxDistance;
            RayQuery<RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH> sunQ;
            sunQ.TraceRayInline(rayScene, RAY_FLAG_ACCEPT_FIRST_HIT_AND_END_SEARCH,
                                0xff, sunRay);
            while (sunQ.Proceed()) {}
            if (sunQ.CommittedStatus() != COMMITTED_TRIANGLE_HIT)
                result.radiance += throughput * diffuse * frame.env.sunColor.rgb *
                    (frame.env.sunColor.w * ndl / DDGI_PI) * sp.sunScale;
        }
        if (depth == sp.bounces || sp.indirectScale <= 0.0f)
            break;
        // Cosine sampling cancels cos(theta)/pi. Apply the artistic scale
        // once to the whole indirect term, not exponentially per bounce.
        throughput *= saturate(diffuse);
        if (depth == 0u)
            throughput *= sp.indirectScale;
        if (!any(throughput > 0.0f))
            break;
        ray.Origin = start;
        ray.Direction = DdgiCosineDirection(normal, seed + depth * 0x85ebca6bu);
    }
    sp.scratch.Get().values[probe * sp.rays + rayIndex] = result;
}
