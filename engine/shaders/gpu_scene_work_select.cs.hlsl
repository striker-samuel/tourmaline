// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// GPU Scene: select the coarsest in-budget registered/resident LOD for each
// visible instance and count its valid submeshes. No draw side effects.
#include "gpu_platform.hlsli"
#include "gpu_scene.hlsli"

#define GS_MAX_CANDIDATES 1048576u
#define GS_MAX_GROUPS 16384u
#define GS_MAX_ROWS 4194304u
#define GS_MAX_LODS 16u
#define GS_MAX_SUBMESHES 16u
#define GS_INVALID 0xffffffffu
struct Verdict { uint4 value; };
struct VerdictBuffer { Verdict rows[GS_MAX_CANDIDATES]; };
struct OffsetBuffer { uint values[GS_MAX_GROUPS + 1u]; };
struct Instances { GpuSceneInstanceRow rows[GS_MAX_ROWS]; };
struct Meshes { GpuSceneMeshRow rows[GS_MAX_ROWS]; };
struct Lods { GpuSceneLodRow rows[GS_MAX_ROWS]; };
struct Submeshes { GpuSceneSubmeshRow rows[GS_MAX_ROWS]; };
struct WorkChoice { uint4 identity; uint4 range; };
// identity: instance slot, instance generation, LOD index, first submesh.
// range: original submesh count, valid work count, reserved, reserved.
struct Choices { WorkChoice rows[GS_MAX_CANDIDATES]; };
struct Counts { uint values[GS_MAX_CANDIDATES]; };
// Streaming-demand feedback: one entry per visible candidate, read back by
// the CPU each frame so the GeometryStreamer sees the GPU-selected drawn LOD
// (touch) and a finer non-resident desired LOD (demand). `mesh` is the world
// mesh index; `lods` packs (drawnLod << 8) | desiredLod, with desiredLod set
// to 0xFF when no finer level is desired. An empty slot writes mesh = GS_INVALID.
struct DemandEntry { uint mesh; uint lods; };
struct DemandBuffer { DemandEntry rows[GS_MAX_CANDIDATES]; };
struct GpuSceneShadowStats {
    uint triCount;
    uint casterCount;
    uint lodHist[16];
    uint reserved0;
    uint reserved1;
};
struct Push {
    GPU_PTR_READ(VerdictBuffer) compact;
    GPU_PTR_READ(OffsetBuffer) compactOffsets;
    GPU_PTR_READ(Instances) instances;
    GPU_PTR_READ(Meshes) meshes;
    GPU_PTR_READ(Lods) lods;
    GPU_PTR_READ(Submeshes) submeshes;
    GPU_PTR_WRITE(Choices) choices;
    GPU_PTR_WRITE(Counts) counts;
    GPU_PTR_WRITE(DemandBuffer) demand;
    // 8 bytes of padding: the C++ WorkSelectPush declares `alignas(16)
    // glm::uvec4 limits` after the uint64 `demand`, so `limits` sits at
    // offset 80 — but DXC packs `uint4` at the next 4-byte boundary (72).
    // Explicitly pad so limits/limits2/lodEyeBudget/lodProjection offsets
    // match the C++ 16-byte-aligned layout.
    uint2 _pad;
    uint4 limits; // candidates, groups, instance slots, mesh slots
    uint2 limits2; // lod slots, submesh slots
    float minDetailPixels; // Main view only, zero keeps all sizes
    uint reserved;
    float4 lodEyeBudget; // absolute float camera xyz, pixel budget w
    float4 lodProjection; // viewport height, vertical FOV radians, enabled, orthographic texels/world (0 = perspective)
    GPU_PTR(GpuSceneShadowStats) stats; // atomic statistics sink (read-modify-write)
    uint statsEnabled;                  // 0 = skip the atomics
    float minCasterRadius; // directional shadows only, zero keeps all sizes
};
GPU_PUSH(Push, pcW);

[numthreads(64,1,1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    uint i = tid.x;
    if (i >= pcW.limits.x || i >= GS_MAX_CANDIDATES) return;
    WorkChoice choice;
    choice.identity = uint4(GS_INVALID, 0u, GS_INVALID, GS_INVALID);
    choice.range = uint4(0u,0u,0u,0u);
    pcW.choices.Get().rows[i] = choice;
    pcW.counts.Get().values[i] = 0u;
    DemandEntry demand;
    demand.mesh = GS_INVALID;
    demand.lods = 0u;
    pcW.demand.Get().rows[i] = demand;
    if (pcW.limits.y > GS_MAX_GROUPS) return;
    const uint visible = pcW.compactOffsets.Get().values[pcW.limits.y];
    if (i >= visible) return;
    const uint4 verdict = pcW.compact.Get().rows[i].value;
    if (verdict.x == GS_INVALID || verdict.y == 0u || verdict.z == 0u ||
        verdict.x >= min(pcW.limits.z, GS_MAX_ROWS)) return;
    const GpuSceneInstanceRow inst = pcW.instances.Get().rows[verdict.x];
    if (inst.identity.y != 1u || inst.identity.x != verdict.y) return;
    const uint meshIndex = inst.value.refs.x;
    if (meshIndex >= min(pcW.limits.w, GS_MAX_ROWS)) return;
    const GpuSceneMeshRow mesh = pcW.meshes.Get().rows[meshIndex];
    if (mesh.identity.y != 1u || mesh.identity.x != inst.value.refs.y ||
        mesh.value.lodCount == 0u || mesh.value.lodCount > GS_MAX_LODS)
        return;
    const uint lodSlots = min(pcW.limits2.x, GS_MAX_ROWS);
    const uint subSlots = min(pcW.limits2.y, GS_MAX_ROWS);
    if (mesh.value.firstLod >= lodSlots ||
        mesh.value.lodCount > lodSlots - mesh.value.firstLod) return;

    // Match the World's sphere-surface distance and per-instance max axis
    // scale (mesh simplification errors are authored in local units).
    // Near/inside bounds, invalid view data, or disabled LOD use the finest
    // available LOD. This first GPU selection has no previous-LOD hysteresis.
    // Radius uses the max column length (exact for rotation / pure scale /
    // uniform scale+rotation). FUTURE (not implemented): the tight AND
    // always-conservative radius is sigma_max (largest singular value) of
    // the basis — replace `scale` below with it in BOTH legs (here + the
    // CPU World::LodDistanceForNode) if rotated non-uniform scale ever pops.
    const float3 bx = inst.value.basisX.xyz;
    const float3 by = inst.value.basisY.xyz;
    const float3 bz = inst.value.basisZ.xyz;
    const bool orthographic = pcW.lodProjection.w > 0.0f &&
                              isfinite(pcW.lodProjection.w);
    // Orthographic shadow mode uses a conservative spectral-norm bound
    // (maximum absolute row sum of B^T B), including affine shear.
    // Keep the existing perspective metric bit-for-bit unchanged.
    const float xy = abs(dot(bx, by)), xz = abs(dot(bx, bz)), yz = abs(dot(by, bz));
    const float scale = orthographic ?
        sqrt(max(dot(bx,bx) + xy + xz,
                 max(dot(by,by) + xy + yz, dot(bz,bz) + xz + yz))) :
        max(length(bx), max(length(by), length(bz)));
    const float3 center =
        (inst.value.worldPosition.high.xyz - pcW.lodEyeBudget.xyz) +
        inst.value.worldPosition.low.xyz +
        bx * inst.value.localSphere.x + by * inst.value.localSphere.y +
        bz * inst.value.localSphere.z;
    const float radius = inst.value.localSphere.w * scale;
    // Each cascade can reject individual small static casters after expansion
    // or leaf selection. Unknown bounds always keep their geometry.
    const uint forceKeep = GPU_SCENE_INSTANCE_SKINNED | GPU_SCENE_INSTANCE_FORCED_DIRECT |
                           GPU_SCENE_INSTANCE_FORCE_LOD0 | GPU_SCENE_INSTANCE_HIGHLIGHT;
    if (orthographic && pcW.minCasterRadius > 0.0f &&
        (inst.value.refs.w & forceKeep) == 0u &&
        radius > 0.0f && isfinite(radius) && radius < pcW.minCasterRadius)
        return;
    const float distance = max(length(center) - radius, 0.0f);
    const bool useError = pcW.lodProjection.z != 0.0f &&
        pcW.lodEyeBudget.w >= 0.0f && isfinite(pcW.lodEyeBudget.w) &&
        (orthographic || (pcW.lodProjection.x > 0.0f &&
         pcW.lodProjection.y > 0.0f && pcW.lodProjection.y < 3.14159f &&
         distance > 0.0f && isfinite(distance))) &&
        scale > 0.0f && isfinite(scale);
    // lodProjection.w selects the density metric: 0 = perspective (main view,
    // pixels/world from viewport height + FOV + distance), > 0 = orthographic
    // (shadow), where w carries the texels/world upper bound for this cascade.
    const float pixelsPerWorldUnit = useError ?
        (orthographic ? pcW.lodProjection.w :
         pcW.lodProjection.x / (2.0f * tan(pcW.lodProjection.y * 0.5f) * distance)) : 0.0f;
    // Optional distance-based detail policy. Reuse the Main LOD estimate
    // (sphere-surface distance). This is an approximation near screen edges.
    // Shadows have an independent threshold so off-camera casters survive.
    if (!orthographic && pcW.minDetailPixels > 0.0f && useError &&
        (inst.value.refs.w & forceKeep) == 0u && radius > 0.0f &&
        pixelsPerWorldUnit > 0.0f && 2.0f * radius * pixelsPerWorldUnit < pcW.minDetailPixels)
        return;
    WorkChoice selected = choice;
    uint selectedWork = 0u;
    bool found = false;
    // LOD0 is finest. Scan all valid resident levels; choose the coarsest
    // within the pixel budget, while retaining the finest valid fallback.
    for (uint lodIndex = 0u; lodIndex < mesh.value.lodCount; ++lodIndex) {
        if ((mesh.value.residentMask & (1u << lodIndex)) == 0u) continue;
        const GpuSceneLodRow lod =
            pcW.lods.Get().rows[mesh.value.firstLod + lodIndex];
        if (lod.identity.y != 1u || (lod.value.flags & 5u) != 5u ||
            lod.value.submeshCount == 0u ||
            lod.value.submeshCount > GS_MAX_SUBMESHES ||
            lod.value.firstSubmesh >= subSlots ||
            lod.value.submeshCount > subSlots - lod.value.firstSubmesh ||
            ((lod.value.flags & GPU_SCENE_LOD_SHADOW_ONLY) != 0u && !orthographic))
            continue;
        uint workCount = 0u;
        for (uint j = 0u; j < lod.value.submeshCount; ++j) {
            const GpuSceneSubmeshRow sub =
                pcW.submeshes.Get().rows[lod.value.firstSubmesh + j];
            if (sub.identity.y == 1u && sub.value.geometryId != GS_INVALID)
                ++workCount;
        }
        if (workCount == 0u) continue;
        if (found && (!useError || !isfinite(pixelsPerWorldUnit) ||
            !isfinite(lod.value.simplifyError) || lod.value.simplifyError < 0.0f ||
            lod.value.simplifyError * scale * pixelsPerWorldUnit > pcW.lodEyeBudget.w))
            continue;
        selected.identity = uint4(verdict.x, verdict.y, lodIndex,
                                  lod.value.firstSubmesh);
        selected.range = uint4(lod.value.submeshCount, workCount,
                               ((inst.value.refs.w & GPU_SCENE_INSTANCE_DOUBLE_SIDED) != 0u
                                    ? 1u : 0u) |
                               ((inst.value.refs.w & GPU_SCENE_INSTANCE_MASKED) != 0u
                                    ? 2u : 0u) |
                               ((inst.value.refs.w & GPU_SCENE_INSTANCE_PROJECT_LIT) != 0u
                                    ? 4u : 0u), 0u);
        selectedWork = workCount;
        found = true;
    }
    // Desired LOD (ignoring residency): the finest level whose authored
    // error still fits the pixel budget. When it is finer than the drawn
    // (resident) level, a non-resident level is wanted and the streamer
    // must promote it - the GPU selector cannot draw it itself.
    uint desiredLod = GS_INVALID;
    if (useError) {
        for (uint lodIndex = 0u; lodIndex < mesh.value.lodCount; ++lodIndex) {
            const GpuSceneLodRow lod =
                pcW.lods.Get().rows[mesh.value.firstLod + lodIndex];
            if (lod.identity.y != 1u || !isfinite(lod.value.simplifyError) ||
                lod.value.simplifyError < 0.0f ||
                lod.value.simplifyError * scale * pixelsPerWorldUnit > pcW.lodEyeBudget.w ||
                ((lod.value.flags & GPU_SCENE_LOD_SHADOW_ONLY) != 0u && !orthographic))
                continue;
            desiredLod = lodIndex;
            break; // finest in-budget
        }
    }
    if (found) {
        pcW.choices.Get().rows[i] = selected;
        pcW.counts.Get().values[i] = selectedWork;
        demand.mesh = meshIndex;
        demand.lods = (selected.identity.z << 8) |
                      (desiredLod < selected.identity.z ? desiredLod : 0xFFu);
        if (pcW.statsEnabled != 0u) {
            InterlockedAdd(pcW.stats.Get().lodHist[min(selected.identity.z, 15u)], 1u);
        }
    }
    pcW.demand.Get().rows[i] = demand;
}
