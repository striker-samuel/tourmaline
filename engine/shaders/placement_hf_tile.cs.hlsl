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

// One writer per candidate, independent of the order of successful appends.
struct CrownHeights { float heights[192 * 192]; };
// Must match C++ PlacementScatterPush (104 bytes).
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
    GPU_PTR_WRITE(CrownHeights) crowns; // 64
    float crownTops[8];                // 72
};

GPU_PUSH(PlacementScatterPush, pc);

#ifndef PLACEMENT_CANOPY_MASK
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

#endif

[numthreads(64, 1, 1)]
void mainCS(uint3 groupId : SV_GroupID, uint3 threadId : SV_GroupThreadID)
{
    uint i = groupId.x * 64 + threadId.x;
    if (i >= pc.candidateCount)
        return;

#ifndef PLACEMENT_CANOPY_MASK
    [branch] if ((pc.flags & 1u) != 0u)
    {
        RasterBand(i);
        return;
    }
#endif
    uint4 id = PlacementMakeStableID(pc.seedLo, pc.seedHi, pc.nodeId,
        pc.tile, 0, i);

    // ---- Heightfield sample (mirrors HeightfieldDomain::sample). ----
#ifdef PLACEMENT_CANOPY_MASK
    // Host admission proves a single remapped density plane, the 192^2
    // canopy lattice and no spline. Preserve the native sampler arithmetic.
    const bool canopy = true;
    const uint flags = 0u;
    const float tangentYaw = 0.f;
    float2 loXZ = float2(pc.prm.Get().extMinX, pc.prm.Get().extMinZ);
    float2 hiXZ = float2(pc.prm.Get().extMaxX, pc.prm.Get().extMaxZ);
    float2 xz = CanopyXZ(id, i, 192u, loXZ, hiXZ);
    float x = xz.x, z = xz.y;
#else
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
    float y = PlacementHfHeight(pc.prm.Get(), x, z) + lift;
    float3 nrm = PlacementHfNormal(pc.prm.Get(), x, z);
    float3 p = float3(x, y, z);

#endif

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
#ifdef PLACEMENT_CANOPY_MASK
    bool keep = CanopyAccept(id, PlacementSampleEcoMask(eco, 0u, x, z));
#else
    float d = PlacementEvaluateField(pc.prm.Get().instrs,
        pc.prm.Get().instrCount, pc.prm.Get().acceptIndex,
        p, nrm, pc.seedLo, pc.seedHi, eco);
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
#endif
    // Every rejected cell also overwrites its previous tenant on slot reuse.
    if (!keep) {
        if ((pc.flags & 8u) != 0u)
            pc.crowns.Get().heights[i] = -1e20f;
        return;
    }

#ifdef PLACEMENT_CANOPY_MASK
    // A surviving tree needs both the terrain height and the root grade.
    // Rejected cells need neither. Share all subsequent canopy outputs.
    float y = PlacementHfHeight(pc.prm.Get(), x, z);
    float3 nrm = PlacementHfNormal(pc.prm.Get(), x, z);
    float3 p = float3(x, y, z);
#endif
    // ---- Prototype + transform (own channels). ----
    float rv = PlacementRandom01(id, PLACEMENT_CH_VARIANT);
    uint proto = PlacementScatterProto(rv, pc.prm.Get());
    proto = PlacementSlopeToRock(proto, nrm, pc.prm.Get().protoCount,
        pc.prm.Get().slopeToRock, pc.prm.Get().slopeThresholdDeg);
    float yaw = (PlacementRandom01(id, PLACEMENT_CH_ROTATION) * 2.0f - 1.0f) * 3.14159265f;
    float sc = pc.prm.Get().minScale
        + PlacementRandom01(id, PLACEMENT_CH_SCALE)
        * (pc.prm.Get().maxScale - pc.prm.Get().minScale);

    uint stand = 0u;
    if (canopy) {
        // For heightfield canopies the index stream holds the local
        // stand mix, packed alongside the tile's density upload.
        if ((pc.flags & 16u) != 0u)
            stand = pc.prm.Get().idx.Get().i[CanopyStandIndex(i)];
        proto = CanopySpecies(id, pc.prm.Get().protoCount, stand);
        sc = CanopyScale(id, pc.prm.Get().minScale, pc.prm.Get().maxScale);
        if ((pc.flags & 8u) != 0u)
            pc.crowns.Get().heights[i] = y + sc * (pc.crownTops[proto] - 0.45f);
    }
    PlacementRenderInstance inst;
    inst.position = p;
    inst.rootGrade = 0u;
    inst.rotation = PlacementQuatFromYaw((flags & 16u) != 0u ? tangentYaw : yaw);
    inst.scale = float3(sc, sc, sc);
    inst.prototypeId = proto;
    inst.stableLow = id.x;
    inst.customB = i;
    if (canopy) {
        // The generation halo gives a stable slope through terrain LOD
        // changes. Reuse its normal and the word before the quaternion.
        float2 grade = clamp(-nrm.xz / max(nrm.y, .01f), -1.5f, 1.5f);
        inst.rootGrade = f32tof16(grade.x) | (f32tof16(grade.y) << 16);
        // Plane zero in a single-channel harvest is tree density, not heath.
        float tint = .5f;
        if (stand != 0u)
            tint = float(stand >> 24u) * (1.0f / 255.0f);
        else if (eco.channels >= 3u)
            tint += .5f * (PlacementSampleEcoMask(eco, 2u, x, z) - PlacementSampleEcoMask(eco, 0u, x, z));
        inst.customB = uint(255.0f * saturate(tint + .085f * sin(yaw * 3.0f)) + .5f);
        // Keep the unjittered stand for seasonal palettes. The high bit
        // distinguishes a valid zero stand colour from an unpainted cell.
        if (stand != 0u)
            inst.customB |= ((stand >> 24u) << 8u) | (1u << 16u);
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
