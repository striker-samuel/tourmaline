// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Ordinary heightfields only. Keep the opt-in math and branches out of
// the production shader, including spline raster and canopy generation.
// Same push prefix as the other scatter domains. Flags mirror
// PlacementProgramGpu::HeightfieldFlags. Bits 0..4 remain reserved.
// Hardware division can use an approximate reciprocal. Correct the
// quotient with the fused residual before choosing the bilinear footprint.
// World-space terrain pitches need not be powers of two.
float PlacementReplayTexel(float position, float origin, float pitch)
{
    precise float delta = position - origin;
    precise float inv = 1.f / pitch;
    precise float q = delta * inv;
    precise float residual = mad(-q, pitch, delta);
    precise float texel = mad(residual, inv, q);
    return texel;
}

#define PLACEMENT_REPLAY_MATH
#include "placement_common.hlsli"
#include "placement_field.hlsli"
#include "placement_domains.hlsli"
#include "gpu_platform.hlsli"

// Shared 64-byte prefix of C++ PlacementScatterPush.
struct PlacementScatterPush
{
    GPU_PTR_WRITE(PlacementInstanceBuffer) outInstances; // 0
    GPU_PTR_WRITE(PlacementCountBuffer) outCount;        // 8
    GPU_PTR_READ(PlacementDomainParams) prm;            // 16
    uint64_t pad0;                                           // 24
    uint seedLo;      // 32
    uint seedHi;      // 36
    uint nodeId;      // 40
    uint candidateCount; // 44
    int3 tile;        // 48
    uint flags;       // 60
};

GPU_PUSH(PlacementScatterPush, pc);

[numthreads(64, 1, 1)]
void mainCS(uint3 groupId : SV_GroupID, uint3 threadId : SV_GroupThreadID)
{
    uint i = groupId.x * 64 + threadId.x;
    if (i >= pc.candidateCount)
        return;

    uint4 id = PlacementMakeStableID(pc.seedLo, pc.seedHi, pc.nodeId,
        pc.tile, 0, i);
    float2 j = PlacementRandom02(id, PLACEMENT_CH_POSITION);
    float2 lo = float2(pc.prm.Get().extMinX, pc.prm.Get().extMinZ);
    float2 hi = float2(pc.prm.Get().extMaxX, pc.prm.Get().extMaxZ);
    precise float2 xz = lo + j * (hi - lo);
    float x = xz.x, z = xz.y;

    // The host proves deferred inputs cannot reach the selected output.
    // The general interpreter still executes dead ops with defined values.
    bool lateHeight = (pc.flags & 32u) != 0u;
    bool lateNormal = (pc.flags & 64u) != 0u;
    float y = 0.0f;
    float3 nrm = float3(0, 1, 0);
    [branch] if (!lateHeight)
        y = PlacementHfHeight(pc.prm.Get(), x, z);
    [branch] if (!lateNormal)
        nrm = PlacementHfNormal(pc.prm.Get(), x, z);
    float3 p = float3(x, y, z);

    // ---- THE PROGRAM + accept (PR02: the actual graph SSA). ----
    PlacementEcoMask eco;
    eco.weights = pc.prm.Get().eco;
    eco.channels = pc.prm.Get().ecoChannels;
    eco.w = pc.prm.Get().ecoW;
    eco.h = pc.prm.Get().ecoH;
    eco.ox = pc.prm.Get().ecoOX;
    eco.oz = pc.prm.Get().ecoOZ;
    eco.sx = pc.prm.Get().ecoSX;
    eco.sz = pc.prm.Get().ecoSZ;
    float d;
    [branch] if ((pc.flags & 128u) != 0u)
    {
        PlacementFieldInstr mask = pc.prm.Get().instrs.Get().i[0];
        d = PlacementSampleEcoMask(eco, (uint)mask.params.x, x, z);
    }
    else
    {
        d = PlacementEvaluateField(pc.prm.Get().instrs,
            pc.prm.Get().instrCount, pc.prm.Get().acceptIndex,
            p, nrm, pc.seedLo, pc.seedHi, eco);
    }
    float q = PlacementQuantizeDensity(d * pc.prm.Get().densityScale);
    if (q < 1.f && PlacementRandom01(id, PLACEMENT_CH_DENSITY) >= q)
        return;

    [branch] if (lateHeight)
        p.y = PlacementHfHeight(pc.prm.Get(), x, z);
    [branch] if (lateNormal && pc.prm.Get().slopeToRock != 0u && pc.prm.Get().protoCount > 1u)
        nrm = PlacementHfNormal(pc.prm.Get(), x, z);

    // ---- Prototype + transform (own channels). ----
    float rv = PlacementRandom01(id, PLACEMENT_CH_VARIANT);
    uint proto = PlacementScatterProto(rv, pc.prm.Get());
    proto = PlacementSlopeToRock(proto, nrm, pc.prm.Get().protoCount,
        pc.prm.Get().slopeToRock, pc.prm.Get().slopeThresholdDeg);
    precise float yaw = (PlacementRandom01(id, PLACEMENT_CH_ROTATION) * 2.0f - 1.0f) * 3.14159265f;
    precise float sc = pc.prm.Get().minScale
        + PlacementRandom01(id, PLACEMENT_CH_SCALE)
        * (pc.prm.Get().maxScale - pc.prm.Get().minScale);

    PlacementRenderInstance inst;
    inst.position = p;
    inst.rootGrade = 0u;
    float2 yw = PlacementHeightfieldYaw(yaw);
    inst.rotation = float4(0.f, yw.x, 0.f, yw.y);
    inst.scale = float3(sc, sc, sc);
    inst.prototypeId = proto;
    inst.stableLow = id.x;
    inst.customB = i;

    // ---- Bounded append (the capacity guard; see placement_common). ----
    uint slot;
    InterlockedAdd(pc.outCount.Get().count, 1u, slot);
    if (slot >= pc.outCount.Get().capacity)
    {
        InterlockedAdd(pc.outCount.Get().overflow, 1u);
        return;
    }
    pc.outInstances.Get().items[slot] = inst;
}
