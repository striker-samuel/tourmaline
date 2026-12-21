// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Stable per-instance/per-submesh expansion. No atomics or draw calls.
#include "gpu_platform.hlsli"
#include "gpu_scene.hlsli"
#define GS_MAX_CANDIDATES 1048576u
#define GS_MAX_WORK 1048576u
#define GS_MAX_GROUPS 4096u
#define GS_INVALID 0xffffffffu
struct WorkChoice { uint4 identity; uint4 range; };
typedef gpu::Table<WorkChoice, GS_MAX_CANDIDATES> Choices;
struct Offsets { uint values[GS_MAX_CANDIDATES + 1u]; };
struct Groups { uint values[GS_MAX_GROUPS]; };
struct WorkRow { uint4 identity; uint4 detail; };
// identity: instance slot, instance generation, registered geometry, material.
// detail: selected LOD index, persistent submesh slot, raster class, pass mask.
// raster classes: 0 opaque/back, 1 opaque/two-sided, 2 masked/back,
// 3 masked/two-sided, and +4 for the ProjectLit family (same coverage matrix).
// One bin per work slot.
typedef gpu::Table<WorkRow, GS_MAX_WORK> WorkOutput;
struct Push {
    GPU_PTR_READ(Choices) choices;
    GPU_PTR_READ(Offsets) offsets;   // LOCAL offsets (block scan), not global
    GPU_PTR_READ(GpuSceneSubmeshes) submeshes;
    GPU_PTR_WRITE(WorkOutput) output;
    uint4 limits; // candidateCount, submeshSlots, workCapacity, fused-add flag
    GPU_PTR_READ(Groups) bases;      // exclusive group base (fused prefix-add)
    uint2 _pad;                      // match the C++ 16-byte-aligned struct (64B)
};
GPU_PUSH(Push, pcW);
[numthreads(64,1,1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint i = tid.x;
    if (i >= pcW.limits.x || i >= GS_MAX_CANDIDATES) return;
    const WorkChoice choice = pcW.choices.Get().rows[i];
    if (choice.identity.x == GS_INVALID || choice.range.y == 0u) return;
    const uint first = choice.identity.w;
    const uint count = choice.range.x;
    const uint slots = min(pcW.limits.y, GpuSceneMaxSlots);
    if (count == 0u || count > 16u || !gpu::ContainsRange(slots, first, count)) return;
    // Fused prefix-add (opt-in, limits.w): global offset = local offset +
    // exclusive group base. When off, the prefix-add kernel already added the
    // base to the materialized offsets, so the base is skipped. A branch (not
    // a ternary) so the fused-visibility path (serial prefix, no bases buffer)
    // never dereferences the null bases pointer.
    const uint group = i / 256u;
    uint outputSlot = pcW.offsets.Get().values[i];
    if (pcW.limits.w != 0u) {
        const uint base = pcW.bases.Get().values[group];
        if (!gpu::ContainsRange(min(pcW.limits.z, GS_MAX_WORK), base, outputSlot)) return;
        outputSlot += base;
    }
    for (uint j=0u; j<count; ++j) {
        const uint subSlot = first + j;
        const GpuSceneSubmeshRow sub = pcW.submeshes.Get().rows[subSlot];
        if (!gpu::IsLive(sub) || sub.value.geometryId == GS_INVALID) continue;
        WorkRow work;
        work.identity = uint4(choice.identity.x, choice.identity.y,
                              sub.value.geometryId, sub.value.materialId);
        work.detail = uint4(choice.identity.z, subSlot,
                            choice.range.z, sub.value.passMask);
        if (!gpu::TryStore(pcW.output, pcW.limits.z, outputSlot, work)) return;
        ++outputSlot;
    }
}
