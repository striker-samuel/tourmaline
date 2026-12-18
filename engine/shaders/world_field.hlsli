// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "gpu_platform.hlsli"

// WorldFields — the ONE shared world-space voxel-field sampler.
// Included AFTER common.hlsli (FrameUniforms carries the table BDA;
// volumeTextures[] + samplers[] are the bindless arrays).
//
// Every consumer (volumetric fog, wind particles, future ambient/sim
// effects) calls SampleWorldField / SampleWorldFieldAuto instead of
// re-implementing world->brick conversion, page-table lookup, slot
// decode and filtering. A fog shader must not know how atlas residency
// works; a wind shader must not know fog exists.
//
// CPU mirror: Engine/WorldFields/WorldFieldGpu.h (layout contract, both
// sides pinned by static_asserts + these offset comments) and
// WorldField.cpp's addressing helpers (identical formulas — the
// world-field tests pin negative coordinates, LOD boundaries and exact
// brick edges against both).
//
// GPU table (one storage buffer, BDA = frame.worldFields):
//   +0                  WorldFieldTableHeader (16 B)
//   +16                 WorldFieldGpu fields[fieldCount] (320 B stride)
//   +header.pagesOffset WorldPageGpu pages[] (16 B each, flat pool;
//                      each field level's array addressed by
//                      WorldLevelGpu.pageTableOffset, z-major cells)
//
// Field ids are REGISTRATION ORDER (fog registers first —
// WorldRenderer::InitWorldFields keeps the WORLD_FIELD_ID_* order).
//
// Missing-brick policy: try the requested level, then each coarser one
// (the coarse fallback pages), then the field's DECODED fallbackValue —
// consumers never need their own fallback plumbing.

// ---- constants: MUST match Engine/WorldFields (WorldFieldGpu.h /
// WorldField.h — editing either side recompiles everything via the
// SHADER_HEADERS glob) ----
#define WORLD_FIELD_MAX_FIELDS 8
#define WORLD_FIELD_MAX_LODS 4
#define WORLD_FIELD_BRICK_INTERIOR 64 // interior voxel count per axis
#define WORLD_FIELD_BRICK_STORED 68   // interior + 2-texel halo per side
#define WORLD_FIELD_BRICK_BORDER 2

// WorldFieldEncoding (Engine/WorldFields/WorldField.h)
#define WORLD_FIELD_ENC_LINEAR 0
#define WORLD_FIELD_ENC_SQRT_UNORM 1
#define WORLD_FIELD_ENC_SIGNED_NORMALIZED 2

// Field ids (registration order — the App registers fog, then fog-GI,
// then wind).
#define WORLD_FIELD_ID_FOG 0
#define WORLD_FIELD_ID_FOG_GI 1
// Field ids are WorldRenderer::InitWorldFields' REGISTRATION order: fog
// density (0), the fog-GI BC6H radiance (1), the fog-GI BC4 coverage
// (2 — SampleFogGi's pair, registered right after the radiance). WIND is
// the NEXT free id: 3 (an old draft said 2 — that is the coverage pair's
// slot now; the wind sampler does not exist yet, fix it HERE before it
// ever ships).
#define WORLD_FIELD_ID_FOG_GI_COVERAGE 2
#define WORLD_FIELD_ID_WIND 3

// ---- struct mirrors (offsets pinned; see WorldFieldGpu.h) ----

struct WorldPageGpu
{
    // xyz = ABSOLUTE brick coord (the stale-toroidal guard rechecks it),
    // w = physical atlas slot (-1 = not resident this frame).
    int4 brickSlot;                                           // 0
};                                                            // 16 B

struct WorldLevelGpu
{
    int4 windowMinBrick;   // 0   xyz = min brick coord of the window; w pad
    uint4 windowDim;       // 16  xyz = per-axis entry counts (power of two)
    uint pageTableOffset;  // 32  byte offset of this level's pages in the table
    float voxelSizeMeters; // 36  voxel edge at this LOD (base * 2^lod)
    uint2 reserved;        // 40
};                          // 48 B

struct WorldFieldGpu
{
    float4 originMeters;     // 0   xyz = world min corner of brick (0,0,0)
    float4 decodeScale;      // 16
    float4 decodeBias;       // 32
    float4 fallbackValue;    // 48  DECODED fallback (world units)
    uint4 atlasSlots;       // 64  xyz = physical slot grid (atlas dims = slots * 68)
    uint4 meta;             // 80  x = atlas bindless index (0xffffffff = none),
                            //     y = encoding, z = levelCount, w = flags
    WorldLevelGpu levels[4]; // 96  WORLD_FIELD_MAX_LODS
    uint4 reserved[2];      // 288
};                          // 320 B

struct WorldFieldTableHeader
{
    // x = fieldCount, y = fieldStride (bytes), z = pagesOffset, w = pad.
    uint4 h;                                                  // 0
};                                                            // 16 B

// ---- raw table loads (arbitrary-offset BDA reads; the
// probePremixSel pattern) ----

WorldFieldTableHeader WorldFieldLoadHeader(uint64_t tableBda)
{
    return GPU_PTR(WorldFieldTableHeader)(tableBda).Get();
}

WorldFieldGpu WorldFieldLoadField(uint64_t tableBda, uint fieldId, uint fieldStride)
{
    return GPU_PTR(WorldFieldGpu)(
        tableBda + uint64_t(16u + fieldId * fieldStride)).Get();
}

WorldPageGpu WorldFieldLoadPage(uint64_t tableBda, uint pageTableOffset, uint byteIndex)
{
    return GPU_PTR(WorldPageGpu)(tableBda + uint64_t(pageTableOffset + byteIndex)).Get();
}

// Encoded texel -> attribute. Called AFTER interpolation: hardware
// trilinear filters the encoded range, then this decodes (signed wind
// vectors blend correctly as SNORM first; sqrt-density's encoded-domain
// filtering is a deliberate precision trade, unit-tested against a
// dense reference on the CPU side).
float4 WorldFieldDecode(float4 encoded, const WorldFieldGpu f)
{
    if (f.meta.y == WORLD_FIELD_ENC_SQRT_UNORM)
        return f.decodeScale * (encoded * encoded) + f.decodeBias;
    return f.decodeScale * encoded + f.decodeBias; // Linear + SignedNormalized
}

// Shared by random-access lookups and ray-local page caching.
bool WorldFieldResolveBrick(uint64_t tableBda, const WorldFieldGpu f,
    const WorldLevelGpu lv, int3 brick, out float3 slotOrigin)
{
    slotOrigin = 0.0;
    // Inside this level's window?
    const int3 rel = brick - lv.windowMinBrick.xyz;
    if (any(rel < 0) || any(rel >= int3(lv.windowDim.xyz)))
        return false;

    // Toroidal cell (power-of-two dims -> bitmask wrap; uint3(int3) is
    // two's complement, so brick -1 wraps to dim-1 exactly like the CPU).
    const uint3 ring = uint3(brick) & (lv.windowDim.xyz - 1u);
    const uint byteIndex = ((ring.z * lv.windowDim.y + ring.y)
        * lv.windowDim.x + ring.x) * 16u;
    const WorldPageGpu page = WorldFieldLoadPage(tableBda, lv.pageTableOffset, byteIndex);

    // Residency + the stale-toroidal guard: a wrapped-around cell may
    // still hold an entry tagged with a DIFFERENT absolute brick — that
    // entry is a previous window's ghost, not this brick's data.
    if (page.brickSlot.w < 0 || any(page.brickSlot.xyz != brick))
        return false;

    // Slot -> atlas XYZ (slot grid from the field).
    const uint s = uint(page.brickSlot.w);
    const uint sx = s % f.atlasSlots.x;
    const uint sy = (s / f.atlasSlots.x) % f.atlasSlots.y;
    const uint sz = s / (f.atlasSlots.x * f.atlasSlots.y);

    slotOrigin = float3(sx, sy, sz) * 68.0;
    return true;
}

// The resolve half of a level attempt: window bounds -> toroidal
// lookup -> stale/absent guard -> slot decode -> halo-padded atlas UVW.
// false = miss (outside the window, page not resident, stale toroidal
// tag, or no atlas). The SAMPLE half lives in WorldFieldTryLevel; the
// split lets a caller distinguish "brick not resident" from a sampled
// value (the fog-GI coverage pair streams its two fields' pages
// independently — see SampleFogGi).
bool WorldFieldResolveUvw(uint64_t tableBda, const WorldFieldGpu f,
    const WorldLevelGpu lv, float3 worldPos, out float3 uvw)
{
    uvw = float3(0.0, 0.0, 0.0);
    if (f.meta.x == 0xffffffffu)
        return false; // no physical atlas (creation degraded)

    // Continuous voxel cell. floor() everywhere: negative world coords
    // map to NEGATIVE bricks (truncation puts every negative cell one
    // brick off — the classic sparse-paging bug).
    const float3 cell = (worldPos - f.originMeters.xyz) / lv.voxelSizeMeters;
    const int3 brick = int3(floor(cell / 64.0)); // exact: floor made integers
    const float3 local = cell - float3(brick) * 64.0;

    float3 slotOrigin;
    if (!WorldFieldResolveBrick(tableBda, f, lv, brick, slotOrigin))
        return false;

    // Stored-texel position: slot origin (stored units) + interior local
    // + halo skip. The 2-texel halo means edge-filtered samples read the
    // NEIGHBOR brick's data as stored INSIDE this slot — correct
    // world-space filtering with zero slot-to-slot atlas bleed.
    const float3 atlasVoxel = slotOrigin + local + 2.0;
    uvw = atlasVoxel / (f.atlasSlots.xyz * 68.0);
    return true;
}

// One level attempt: resolve -> trilinear -> decode.
// false = miss (outside the window, page not resident, stale toroidal
// tag, or no atlas) — the caller walks coarser, then falls back.
bool WorldFieldTryLevel(uint64_t tableBda, const WorldFieldGpu f, const WorldLevelGpu lv,
    float3 worldPos, out float4 result)
{
    float3 uvw;
    if (!WorldFieldResolveUvw(tableBda, f, lv, worldPos, uvw))
        return false;

    // NonUniformResourceIndex: the shared API must stay correct for a
    // per-pixel divergent fieldId (a wave-uniform caller pays a little
    // descriptor-path overhead; hand-inline if that ever measures).
    Texture3D<float4> atlas = volumeTextures[NonUniformResourceIndex(f.meta.x)];
    // samplers[2] = linear clamp-to-edge (the cross-backend slot
    // contract); mip 0 — virtual LODs are resident bricks, never atlas mips.
    const float4 encoded = atlas.SampleLevel(samplers[2], uvw, 0.0);

    result = WorldFieldDecode(encoded, f);
    return true;
}

// Page tables are immutable for this march. Coarser bricks align to
// whole groups of fine bricks, so a resolved slot (including a miss)
// stays valid until the LOD-0 key changes. Never cache filtered density.
struct WorldFieldRayCache
{
    int3 brick;
    float3 offset;
    float voxelSize; // negative = uninitialized, zero = missing
};

float SampleWorldFogDensity(const FrameUniforms frame, float3 pos, inout WorldFieldRayCache cache)
{
    if (frame.worldFields == 0u || frame.worldFieldCount == 0u)
        return 0.0;
    // Density is the first record, independent of the table stride.
    const WorldFieldGpu f = WorldFieldLoadField(frame.worldFields, WORLD_FIELD_ID_FOG, 0u);
    if (f.meta.x == 0xffffffffu)
        return f.fallbackValue.r;
    const float3 relative = pos - f.originMeters.xyz;
    const int3 key = int3(floor((relative / f.levels[0].voxelSizeMeters) / 64.0));
    if (cache.voxelSize < 0.0 || any(key != cache.brick))
    {
        cache.brick = key;
        cache.voxelSize = 0.0;
        [loop]
        for (uint lod = 0; lod < f.meta.z; ++lod)
        {
            // Read only this level through its BDA. Dynamically indexing
            // the four inline levels would spill the array to local memory.
            const uint address = 16u + 96u + lod * 48u; // header + levels offset + stride
            const WorldLevelGpu lv = GPU_PTR(WorldLevelGpu)(frame.worldFields + uint64_t(address)).Get();
            const int3 brick = key >> lod; // signed floor division, including negative cells
            float3 slotOrigin;
            if (WorldFieldResolveBrick(frame.worldFields, f, lv, brick, slotOrigin))
            {
                cache.offset = slotOrigin - float3(brick) * 64.0 + 2.0;
                cache.voxelSize = lv.voxelSizeMeters;
                break;
            }
        }
    }
    if (cache.voxelSize == 0.0)
        return f.fallbackValue.r;
    const float3 uvw = (cache.offset + relative / cache.voxelSize) / (f.atlasSlots.xyz * 68.0);
    // All pixels sample the same field and atlas, even on different LODs.
    return WorldFieldDecode(volumeTextures[f.meta.x].SampleLevel(samplers[2], uvw, 0.0), f).r;
}

// Sample a field at a specific LOD; walk coarser on misses; the decoded
// fallback when nothing resolves. Returns 0 when the subsystem is off
// (frame.worldFields == 0 / count 0 / id out of range) — gate on
// frame.worldFieldCount when zero-vs-fallback matters.
float4 SampleWorldField(const FrameUniforms frame, uint fieldId, float3 worldPos, uint lod)
{
    if (frame.worldFields == 0u || frame.worldFieldCount == 0u
        || fieldId >= frame.worldFieldCount)
        return 0.0.xxxx;

    const WorldFieldTableHeader h = WorldFieldLoadHeader(frame.worldFields);
    const WorldFieldGpu f = WorldFieldLoadField(frame.worldFields, fieldId, h.h.y);
    if (f.meta.x == 0xffffffffu)
        return f.fallbackValue; // degraded pool: never touch the atlas

    uint l = min(lod, f.meta.z - 1u); // beyond the chain = coarsest
    for (; l < f.meta.z; ++l) {
        float4 result;
        if (WorldFieldTryLevel(frame.worldFields, f, f.levels[l], worldPos, result))
            return result;
    }
    return f.fallbackValue;
}

// Sample at whatever level best matches a desired voxel size: the
// FINEST level whose voxels are <= the request (most detail that still
// satisfies it); a request finer than every level takes the finest
// (closest from above). Same fallback walk as SampleWorldField.
float4 SampleWorldFieldAuto(const FrameUniforms frame, uint fieldId,
    float3 worldPos, float desiredVoxelSizeMeters)
{
    if (frame.worldFields == 0u || frame.worldFieldCount == 0u
        || fieldId >= frame.worldFieldCount)
        return 0.0.xxxx;

    const WorldFieldTableHeader h = WorldFieldLoadHeader(frame.worldFields);
    const WorldFieldGpu f = WorldFieldLoadField(frame.worldFields, fieldId, h.h.y);

    uint pick = 0u; // finest default (a request finer than every level)
    for (uint l = 0; l < f.meta.z; ++l) {
        if (f.levels[l].voxelSizeMeters <= desiredVoxelSizeMeters) {
            pick = l;
            break;
        }
    }
    return SampleWorldField(frame, fieldId, worldPos, pick);
}

// ---------------------------------------------------------------------------
// The paired fog-GI sampler (the BC6H radiance + BC4 coverage pair — see
// WORLD_FIELD_ID_FOG_GI): resolves the world-field page table ONCE and
// samples both fields' atlases through the same brick/slot/uvw. Returns
// the radiance, the coverage, and whether a resident pair was found.
// The coverage channel distinguishes a genuinely dark covered voxel
// (radiance ~0, coverage ~1) from an uncovered position (coverage ~0 ->
// the caller uses the sky mean) — BC6H RGB cannot carry that in alpha.
// ---------------------------------------------------------------------------
struct FogGiSample
{
    float3 radiance;    // the baked isotropic mean (0.124959 * SG amps)
    float coverage;     // the baked probe coverage weight (0 = sky fall)
    bool resident;       // a resident brick pair served the sample
    // The coverage field's OWN page served (false = the coverage brick
    // is still streaming or the field is absent — `coverage` then reads
    // 1.0, the unweighted serve; the fog path ignores this, the debug
    // view (TOURMALINE_FOG_GI_DEBUG) marks it).
    bool coverageResident;
};

FogGiSample SampleFogGi(const FrameUniforms frame, float3 worldPos, uint lod)
{
    FogGiSample result;
    result.radiance = float3(0.0, 0.0, 0.0);
    result.coverage = 0.0;
    result.resident = false;
    result.coverageResident = false;
    if (frame.worldFields == 0u || frame.worldFieldCount == 0u
        || WORLD_FIELD_ID_FOG_GI >= frame.worldFieldCount)
        return result;

    // Resolve the page table + brick once (shared across both fields —
    // they use the same world addressing, brick coordinates and halos).
    const WorldFieldTableHeader h = WorldFieldLoadHeader(frame.worldFields);
    const WorldFieldGpu f = WorldFieldLoadField(
        frame.worldFields, WORLD_FIELD_ID_FOG_GI, h.h.y);
    if (f.meta.x == 0xffffffffu)
        return result; // no physical atlas

    uint l = min(lod, f.meta.z - 1u);
    for (; l < f.meta.z; ++l) {
        float3 uvw;
        if (!WorldFieldResolveUvw(frame.worldFields, f, f.levels[l],
                worldPos, uvw))
            continue; // stale toroidal entry or not resident

        // Radiance: one trilinear BC6H fetch (RGB = the baked mean).
        Texture3D<float4> atlas = volumeTextures[
            NonUniformResourceIndex(f.meta.x)];
        const float4 gi = atlas.SampleLevel(samplers[2], uvw, 0.0);
        result.radiance = gi.rgb;
        result.resident = true;

        // Coverage: the SEPARATE BC4 coverage field (field id 2). It has
        // its OWN page table + slot assignments (independent LRU from
        // the radiance field — the same brick coordinate maps to
        // different physical slots), so it resolves through its OWN
        // walk (never the radiance field's uvw — that addresses the
        // WRONG slot in the coverage atlas). A NOT-RESIDENT coverage
        // brick is the TRANSIENT (the pair streams independently), not
        // "uncovered": serve the radiance UNWEIGHTED (coverage 1) — the
        // radiance IS resident, only its normalizer hasn't streamed yet —
        // instead of dropping to the sky fallback.
        if (WORLD_FIELD_ID_FOG_GI + 1u < frame.worldFieldCount) {
            const WorldFieldGpu f2 = WorldFieldLoadField(frame.worldFields,
                WORLD_FIELD_ID_FOG_GI + 1u, h.h.y);
            if (f2.meta.x != 0xffffffffu) {
                uint l2 = min(l, f2.meta.z - 1u);
                for (; l2 < f2.meta.z; ++l2) {
                    float3 uvw2;
                    if (!WorldFieldResolveUvw(frame.worldFields, f2,
                            f2.levels[l2], worldPos, uvw2))
                        continue;
                    Texture3D<float4> atlas2 = volumeTextures[
                        NonUniformResourceIndex(f2.meta.x)];
                    result.coverage = WorldFieldDecode(
                        atlas2.SampleLevel(samplers[2], uvw2, 0.0), f2).r;
                    result.coverageResident = true;
                    break;
                }
            }
        }
        // No coverage field registered (or its pool degraded): the
        // radiance IS the data — no separate coverage baked, serve full.
        result.coverage = result.coverageResident ? result.coverage : 1.0;

        return result;
    }
    // No level resolved: not resident (the caller uses the sky).
    return result;
}
