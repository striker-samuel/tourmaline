// SPDX-License-Identifier: MIT
#define CONTACT_SHADOW_PASS
#include "ddgi_trace_shared.hlsli"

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
    DdgiTerrain terrain;
};
GPU_PUSH(DdgiTracePush, sp);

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
    const float4 placement = sp.relocation.Get().values[probe];
    if (placement.w < 0.f)
        return;
    const float3 offset = placement.xyz;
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
    const uint3 cell = asuint(origin);
    uint seed = DdgiMix(cell.x ^ DdgiMix(cell.y ^ DdgiMix(cell.z))) ^
                DdgiMix(rayIndex + sp.rays * sp.updateIndex);
    sp.scratch.Get().values[probe * sp.rays + rayIndex] =
        TraceProbePath(sp.frameUniforms.Get(), sp.rayMaterials, sp.positions, sp.indices,
                       origin, direction, sp.maxDistance, seed, sp.bounces,
                       sp.indirectScale, sp.sunScale, sp.terrain, sp.frameUniforms);
}
