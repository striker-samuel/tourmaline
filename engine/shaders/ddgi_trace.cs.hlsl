// SPDX-License-Identifier: MIT
#define CONTACT_SHADOW_PASS
#define DDGI_FIXED_EMITTERS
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
    uint flags; // bit 0 resets history, bit 1 selects a fixed page bake
    GPU_PTR_READ(GpuPositions) positions; // static vertex positions (hit normal)
    GPU_PTR_READ(GpuIndices) indices;     // static triangle indices (hit normal)
    float indirectScale; // secondary path scale (0 = off)
    float sunScale;      // direct-sun scale (0 = off)
    uint tracePhaseMask; // Local phases selected by the CPU
    uint bounces; // diffuse continuations after the primary ray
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
    const float3 offset = sp.relocation.Get().values[probe].xyz;
    if ((sp.flags & 1u) == 0u && !DdgiProbeTraced(probe, sp.tracePhaseMask)) {
        uint oldProbe;
        const bool carry = DdgiProbeCarried(int3(DdgiGridCoord(probe, dims)),
                                            int3(sp.deltaX, sp.deltaY, sp.deltaZ), dims, oldProbe);
        if (carry) {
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
    FrameUniforms frame = sp.frameUniforms.Get();
    // Live and offline traces can share a frame. Only the stationary
    // page uses lattice weather, including on the history reset iteration.
    [branch] if ((sp.flags & 2u) != 0u) {
        const uint64_t columns = frame.ddgiParams.Get().bakeClimate;
        if (columns != 0u) {
            uint3 coord = DdgiGridCoord(probe, dims);
            float4 env = vk::RawBufferLoad<float4>(columns + 16u * (coord.x + coord.z * sp.dimX));
            frame.env.sunColor = float4(env.rgb, frame.ddgiParams.Get().bakeSunIntensity);
            frame.env.ground.w = env.w;
        }
    }
    sp.scratch.Get().values[probe * sp.rays + rayIndex] =
        TraceProbePath(frame, sp.rayMaterials, sp.positions, sp.indices,
                       origin, direction, sp.maxDistance, seed, sp.bounces,
                       sp.indirectScale, sp.sunScale);
}
