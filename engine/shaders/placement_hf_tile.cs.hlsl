// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// placement_hf_tile.cs.hlsl — GPU tile evaluation, heightfield domain.
// Mirrors CPU EvaluateTile() for heightfield layers: uniform XZ pick +
// bilinear height + central-difference normal, density field, quantized
// accept, weighted prototype, yaw + uniform scale, atomic append.

#include "placement_common.hlsli"
#include "placement_field.hlsli"
#include "placement_domains.hlsli"
#include "gpu_platform.hlsli"

// Must match C++ PlacementScatterPush (64 bytes).
struct PlacementScatterPush
{
    GPU_PTR_WRITE(PlacementInstanceBuffer) outInstances; // 0
    GPU_PTR_WRITE(PlacementCountBuffer) outCount;        // 8
    GPU_PTR_READ(PlacementDomainParams) prm;            // 16
    uint fieldImage;   // 24
    uint fieldSize;    // 28
    uint seedLo;      // 32
    uint seedHi;      // 36
    uint nodeId;      // 40
    uint candidateCount; // 44
    int3 tile;        // 48
    uint flags;       // 60
};

GPU_PUSH(PlacementScatterPush, pc);

// One tile-local R32F field, generated on activation only. A single
// compute PSO covers the raster and scatter dispatches.
[[vk::binding(2, 0)]] RWTexture2D<float> splineFields[];

void RasterBand(uint i)
{
    uint2 xy = uint2(i % pc.fieldSize, i / pc.fieldSize);
    float2 lo = float2(pc.prm.Get().extMinX, pc.prm.Get().extMinZ);
    float2 hi = float2(pc.prm.Get().extMaxX, pc.prm.Get().extMaxZ);
    float2 p = lo + ((float2(xy) + 0.5f) / pc.fieldSize) * (hi - lo);
    float radius = pc.prm.Get().pos.Get().p[0].w;
    float best = radius * radius;
    float4 a = pc.prm.Get().pos.Get().p[1];
    [loop] for (uint k = 2; k < pc.prm.Get().vertCount; ++k)
    {
        float4 b = pc.prm.Get().pos.Get().p[k];
        float2 v = b.xy - a.xy;
        float2 r = p - a.xy;
        float t = saturate(dot(r, v) / dot(v, v));
        float2 n = float2(-v.y, v.x) * (lerp(a.z, b.z, t) * rsqrt(dot(v, v)));
        float2 q = r - t * v;
        best = min(best, dot(q - n, q - n));
        if ((pc.prm.Get().flags & 8u) != 0u)
            best = min(best, dot(q + n, q + n));
        a = b;
    }
    splineFields[pc.fieldImage][xy] = 1.0f - smoothstep(0.5f, 1.0f, sqrt(best) / radius);
}

[numthreads(64, 1, 1)]
void mainCS(uint3 groupId : SV_GroupID, uint3 threadId : SV_GroupThreadID)
{
    uint i = groupId.x * 64 + threadId.x;
    if (i >= pc.candidateCount)
        return;

    [branch] if ((pc.flags & 1u) != 0u)
    {
        RasterBand(i);
        return;
    }
    uint4 id = PlacementMakeStableID(pc.seedLo, pc.seedHi, pc.nodeId,
        pc.tile, 0, i);

    // ---- Heightfield sample (mirrors HeightfieldDomain::sample). ----
    float2 j = PlacementRandom02(id, PLACEMENT_CH_POSITION);
    bool canopy = (pc.flags & 4u) != 0;
    float2 loXZ = float2(pc.prm.Get().extMinX, pc.prm.Get().extMinZ);
    float2 hiXZ = float2(pc.prm.Get().extMaxX, pc.prm.Get().extMaxZ);
    float2 xz = canopy ? CanopyXZ(id, i, uint(sqrt(float(pc.candidateCount)) + 0.5f), loXZ, hiXZ)
                       : loXZ + j * (hiXZ - loXZ);
    float x = xz.x, z = xz.y;
    // A spline uses the same program, terrain halo and append path. Only
    // the position RNG is path-global so jitter crossing a tile edge has
    // exactly one owner even if the two tiles are streamed independently.
    float lift = 0;
    float tangentYaw = 0;
    uint flags = pc.prm.Get().flags;
    [branch] if ((pc.flags & 2u) != 0u)
        lift = pc.prm.Get().pos.Get().p[0].y;
    else if ((flags & 4u) != 0u)
    {
        uint4 key = PlacementMakeStableID(pc.seedLo, pc.seedHi, pc.nodeId, int3(0,0,0), 0, i);
        j = PlacementRandom02(key, PLACEMENT_CH_POSITION);
        float4 settings = pc.prm.Get().pos.Get().p[0];
        uint a = 1u, b = pc.prm.Get().vertCount - 1u;
        float u = (float(i) + 0.5f + (j.x - 0.5f) * settings.z) * rcp(float(pc.candidateCount));
        float d = u * pc.prm.Get().pos.Get().p[b].w;
        [loop] while (a + 1u < b)
        {
            uint mid = (a + b) / 2u;
            if (pc.prm.Get().pos.Get().p[mid].w <= d)
                a = mid;
            else
                b = mid;
        }
        float4 start = pc.prm.Get().pos.Get().p[a];
        float4 delta = pc.prm.Get().pos.Get().p[b] - start;
        float invLength = rcp(delta.w);
        float4 centre = start + delta * ((d - start.w) * invLength);
        float side = ((flags & 8u) && (i & 1u)) ? -1.0f : 1.0f;
        float lateral = side * centre.z + (2 * j.y - 1) * settings.x;
        // Keep multiply and add separate like the CPU sampler. A one-ULP
        // lateral shift on a steep face changes its sampled height.
        precise float2 location = centre.xy + float2(-delta.y, delta.x) * (lateral * invLength);
        x = location.x;
        z = location.y;
        if (x < pc.prm.Get().extMinX || z < pc.prm.Get().extMinZ ||
            x >= pc.prm.Get().extMaxX || z >= pc.prm.Get().extMaxZ)
            return;
        lift = settings.y;
        if ((flags & 16u) != 0u)
            tangentYaw = atan2(delta.y, delta.x);
    }
    // Match PlacementProgramGpu::HeightfieldFlags. The host proves that
    // deferred inputs cannot reach acceptIndex. Dead SSA ops get defined
    // placeholders. Spline and canopy always use the original schedule.
    bool ordinary = !canopy && (flags & 4u) == 0u && pc.fieldSize == 0u;
    bool lateHeight = ordinary && (pc.flags & 8u) != 0u;
    bool lateNormal = ordinary && (pc.flags & 16u) != 0u;
    float y = 0.0f;
    float3 nrm = float3(0, 1, 0);
    [branch] if (!lateHeight)
        y = PlacementHfHeight(pc.prm.Get(), x, z) + lift;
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
    [branch] if (ordinary && (pc.flags & 32u) != 0u)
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
    [branch] if (pc.fieldSize != 0u)
    {
        float2 lo = float2(pc.prm.Get().extMinX, pc.prm.Get().extMinZ);
        float2 hi = float2(pc.prm.Get().extMaxX, pc.prm.Get().extMaxZ);
        uint2 xy = min(uint2(saturate((p.xz - lo) / (hi - lo)) * pc.fieldSize), pc.fieldSize - 1u);
        d *= splineFields[pc.fieldImage][xy];
    }
    float q = PlacementQuantizeDensity(d * pc.prm.Get().densityScale);
    bool keep = (q >= 1.0f) || (PlacementRandom01(id, PLACEMENT_CH_DENSITY) < q);
    if (canopy)
        keep = CanopyAccept(id, d);
    if (!keep)
        return;

    [branch] if (lateHeight)
        p.y = PlacementHfHeight(pc.prm.Get(), x, z) + lift;
    [branch] if (lateNormal && pc.prm.Get().slopeToRock != 0u && pc.prm.Get().protoCount > 1u)
        nrm = PlacementHfNormal(pc.prm.Get(), x, z);

    // ---- Prototype + transform (own channels). ----
    float rv = PlacementRandom01(id, PLACEMENT_CH_VARIANT);
    uint proto = PlacementScatterProto(rv, pc.prm.Get());
    proto = PlacementSlopeToRock(proto, nrm, pc.prm.Get().protoCount,
        pc.prm.Get().slopeToRock, pc.prm.Get().slopeThresholdDeg);
    float yaw = (PlacementRandom01(id, PLACEMENT_CH_ROTATION) * 2.0f - 1.0f) * 3.14159265f;
    float sc = pc.prm.Get().minScale
        + PlacementRandom01(id, PLACEMENT_CH_SCALE)
        * (pc.prm.Get().maxScale - pc.prm.Get().minScale);

    if (canopy) {
        proto = CanopySpecies(id, pc.prm.Get().protoCount);
        sc = CanopyScale(id, pc.prm.Get().minScale, pc.prm.Get().maxScale);
    }
    PlacementRenderInstance inst;
    inst.position = p;
    inst.rotation = PlacementQuatFromYaw((flags & 16u) != 0u ? tangentYaw : yaw);
    inst.scale = float3(sc, sc, sc);
    inst.prototypeId = proto;
    inst.stableLow = id.x;
    inst.customB = i;
    if (canopy) {
        float wet = PlacementSampleEcoMask(eco, 2u, x, z);
        float heath = PlacementSampleEcoMask(eco, 0u, x, z);
        inst.customB = uint(255.0f * saturate(0.5f + 0.5f * (wet - heath)
                              + 0.085f * sin(yaw * 3.0f)) + 0.5f);
    }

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
