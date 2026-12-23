// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// placement_cull.cs.hlsl — PR03 chain 1/4: per-instance visibility.
// One thread per live instance slot (dispatch over liveCount, the
// CPU-known clamped bound — no count readback). Tests the per-proto
// cooked-mesh sphere against the view frustum, the constraint-alive
// flag and the species draw distance; writes the bitpack mask
// (InterlockedOr) and bumps the per-proto bin counts (atomics).
// All outputs are order-free; within-bin order is finalized by the
// scatter pass (documented: the buffer position is NOT an identity —
// overrides key by StableID).

#define PLACEMENT_INSTANCED_PASS
#include "common.hlsli"
#include "gfxfilter.hlsli"
#include "placement_common.hlsli"
#include "placement_cull.hlsli"
#include "gpu_platform.hlsli"

GPU_PUSH(PlacementCullPush, pc);

[numthreads(64, 1, 1)]
void mainCS(uint3 groupId : SV_GroupID, uint3 threadId : SV_GroupThreadID)
{
    // Self-bounded: the LIVE count is GPU-side (min of the raw count and
    // the capacity) — the dispatch width is the CPU-known capacity upper
    // bound; threads past the live count exit. No count readback on the
    // frame path.
    const uint liveCount = min(pc.count.Get().count, pc.count.Get().capacity);
    const uint slot = groupId.x * 64 + threadId.x;
    if (slot >= liveCount)
        return;

    PlacementRenderInstance inst = pc.instances.Get().items[slot];
    const uint3 draws = PlacementDrawBins(inst, pc.protoCount, pc.cullFlags, pc.camPos);
    inst.position.y = PlacementRootY(pc.ground, slot, inst.position.y);
    const PlacementProtoRow row = pc.protoTable.Get().rows[draws.x];

    bool visible = PlacementInstanceVisible(pc.renderViews, pc.renderViewIndex,
                                            pc.cullFlags, row, pc.camPos, inst);
    if (visible && (pc.cullFlags & PLACEMENT_CULL_ALIVE) != 0
        && pc.alive.Get().v[slot].y == 0)
        visible = false; // constraint-killed instance

    // Only the main view receives a current-frame pyramid. Reuse GPU
    // Scene's conservative projection, near-plane guards and MIN test.
    if (visible && pc.hizInfo != 0u && row.bounds.w > 0.0f)
    {
        GfxHzbCtx ctx;
        ctx.viewProj = pc.renderViews.Get().views[pc.renderViewIndex].m_viewProjectionMatrix;
        ctx.eye = pc.camPos;
        ctx.width = pc.hizInfo & 0x3fffu;
        ctx.height = (pc.hizInfo >> 14u) & 0x3fffu;
        ctx.mips = pc.hizInfo >> 28u;
        ctx.hzb = pc.hiz;
        // The placement VS applies uniform scale before rotating about the pivot.
        float3 center = inst.position +
            mul(PlacementQuatMatrix(inst.rotation), row.bounds.xyz * inst.scale.x);
        float4 sphere = float4(center, row.bounds.w * abs(inst.scale.x));
        const float4x4 identity = float4x4(1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1);
        BoundProjection p = ProjectBound(sphere, identity, ctx);
        if (p.testable && p.onTarget && BoundHzbOccluded(p, ctx))
        {
            if ((pc.cullFlags & PLACEMENT_CULL_DIAGNOSTIC) != 0u)
            {
                uint previous;
                InterlockedAdd(pc.bins.Get().v[PLACEMENT_BINS_HIZ_REJECTED], 1u, previous);
            }
            return;
        }
    }

    if (visible)
    {
        InterlockedOr(pc.mask.Get().w[slot / PLACEMENT_MASK_BITS],
            1u << (slot % PLACEMENT_MASK_BITS));
        // The second LOD can have ranges even if the first does not.
        if (draws.x < PLACEMENT_CROWN_BINS && (row.seasonal.x || draws.z)) {
            uint tier = PlacementCrownTier(inst, pc.snowLine, pc.contactReach, pc.contactEye);
            InterlockedMax(pc.bins.Get().v[PLACEMENT_BINS_CROWN_BASE + draws.x], tier);
            if (draws.z && draws.y < PLACEMENT_CROWN_BINS)
                InterlockedMax(pc.bins.Get().v[PLACEMENT_BINS_CROWN_BASE + draws.y], tier);
        }
        uint binCount; // unused by design — the prefix pass reads counts[]
        InterlockedAdd(pc.bins.Get().v[PLACEMENT_BINS_COUNT_BASE + draws.x], 1u, binCount);
        if (draws.z)
            InterlockedAdd(pc.bins.Get().v[PLACEMENT_BINS_COUNT_BASE + draws.y], 1u, binCount);
    }
}
