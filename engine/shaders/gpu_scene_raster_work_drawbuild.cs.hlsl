// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Raster-command build over GPU-scene work expansion. The per-flight work
// buffer contains instance slot/generation + revision-local registered
// geometry ID. The geometry table resolves that ID to real index-buffer
// ranges. ALL commands are written in compute (no transfer seeding).
//
// Work count stays GPU-resident in workOffsets[candidateCount]. Zero commands
// for unused slots make fixed-capacity indirect consumption safe. Counted
// shadow bins compact in the same shader, preserving the original work slot.
//
// Indirect firstInstance = work slot. The raster VS must fetch work[i],
// then validate the persistent Instance row's slot AND generation.
#include "gpu_simd.hlsli"
#include "gpu_table.hlsli"
#include "gpu_scene_geometry_limits.hlsli"

#define GS_RASTER_MAX_WORK     1048576u
#define GS_RASTER_MAX_COMMANDS (8u * GS_RASTER_MAX_WORK)
#define GS_RASTER_MAX_CANDIDATES 1048576u
#define GS_INVALID            0xffffffffu

struct SceneSubmeshWork { uint4 identity; uint4 detail; };
struct RasterIndexedGeometry {
    uint indexCount;
    uint firstIndex;
    int vertexOffset;
    uint flags;
};
struct RasterIndirectCmd {
    uint indexCount;
    uint instanceCount;
    uint firstIndex;
    int vertexOffset;
    uint firstInstance;
};
struct GpuSceneShadowStats {
    uint triCount;
    uint casterCount;
    uint lodHist[16];
    uint reserved0;
    uint reserved1;
};
typedef gpu::Table<SceneSubmeshWork, GS_RASTER_MAX_WORK> WorkBuffer;
struct OffsetBuffer { uint values[GS_RASTER_MAX_CANDIDATES + 1u]; };
typedef gpu::Table<RasterIndexedGeometry, GS_MAX_GEO> GeometryBuffer;
typedef gpu::Table<RasterIndirectCmd, GS_RASTER_MAX_COMMANDS> IndirectBuffer;
struct AliasBuffer { uint slots[GS_MAX_GEO]; };

struct RasterWorkDrawBuildPush {
    GPU_PTR_READ(WorkBuffer) work;
    GPU_PTR_READ(OffsetBuffer) workOffsets;
    GPU_PTR_READ(GeometryBuffer) indexedGeometry;
    GPU_PTR(IndirectBuffer) indirect;
    uint candidateCount;
    uint geometryCount;
    uint commandCapacity;
    uint binStride; // number of work slots per raster class
    GPU_PTR_READ(AliasBuffer) aliases;
    uint aliasCount;
    uint meshletBoundary; // task/mesh owns ids < this boundary when non-zero
    GPU_PTR(GpuSceneShadowStats) stats; // atomic statistics sink (read-modify-write)
    uint statsEnabled;                  // 0 = skip the atomics
    uint directionalShadow;
};
GPU_PUSH(RasterWorkDrawBuildPush, pc);

[numthreads(256, 1, 1)]
void mainCS(uint3 tid : SV_DispatchThreadID) {
    const uint i = tid.x;
    const bool dense = pc.directionalShadow == 2u;
    if (pc.directionalShadow == 3u) {
        if (i < 3u && pc.commandCapacity <= 3u * GS_RASTER_MAX_WORK)
            pc.indirect.Get().rows[pc.commandCapacity+i].indexCount = 0u;
        return;
    }
    if (dense && (i >= pc.binStride || pc.binStride > GS_RASTER_MAX_WORK))
        return;
    if (i >= pc.commandCapacity || i >= GS_RASTER_MAX_COMMANDS)
        return;
    RasterIndirectCmd command;
    command.indexCount = 0;
    command.instanceCount = 0;
    command.firstIndex = 0;
    command.vertexOffset = 0;
    command.firstInstance = 0;
#if defined(GS_RASTER_DEBUG_EMPTY_COMMAND_SENTINEL) && GS_RASTER_DEBUG_EMPTY_COMMAND_SENTINEL
    // Poison *unused* fields only. instanceCount and indexCount remain zero:
    // even a mistakenly submitted empty command must not fetch geometry.
    // This is a shader permutation, never enabled in production by default.
    command.firstIndex = 0xDEADBEEFu;
    command.vertexOffset = int(0x7BADBEEFu);
    command.firstInstance = 0xDEADBEEFu;
#endif

    // This offset is the GPU-computed total work count. Never trust a value
    // outside the reserved command range, including an overflowed prefix.
    const uint stride = pc.binStride;
    const bool shadow = pc.directionalShadow != 0u;
    const uint bins = shadow ? 3u : 8u;
    uint target = 0u;
    if (stride != 0u && stride <= GS_RASTER_MAX_WORK &&
        pc.commandCapacity == bins * stride &&
        pc.candidateCount <= GS_RASTER_MAX_CANDIDATES) {
        const uint bin = i / stride;
        const uint workIndex = i % stride;
        const uint count = pc.workOffsets.Get().values[pc.candidateCount];
        if (count <= stride && workIndex < count) {
            const SceneSubmeshWork work = pc.work.Get().rows[workIndex];
            const uint transientId = work.identity.z;
            // Match RecordGpuCascade: opaque (front), masked (back),
            // masked (two-sided). ProjectLit uses the same shadow shaders.
            const uint rasterClass = work.detail.z;
            const uint shadowBin = (rasterClass & 2u) ? 1u + (rasterClass & 1u) : 0u;
            target = shadowBin;
            if (work.identity.x != GS_INVALID && work.identity.y != 0u &&
                rasterClass < 8u && (dense || (shadow ? shadowBin : rasterClass) == bin) &&
                transientId >= pc.meshletBoundary &&
                transientId < pc.aliasCount && transientId < GS_MAX_GEO) {
                const uint geometry = pc.aliases.Get().slots[transientId];
                if (geometry < pc.geometryCount && geometry < GS_MAX_GEO) {
                    const RasterIndexedGeometry indexed =
                        pc.indexedGeometry.Get().rows[geometry];
                    if (indexed.indexCount != 0u) {
                    command.indexCount = indexed.indexCount;
                    command.instanceCount = 1u;
                    command.firstIndex = indexed.firstIndex;
                    command.vertexOffset = indexed.vertexOffset;
                    command.firstInstance = workIndex;
                    if (pc.statsEnabled != 0u) {
                        InterlockedAdd(pc.stats.Get().triCount, indexed.indexCount / 3u);
                        InterlockedAdd(pc.stats.Get().casterCount, 1u);
                    }
                    }
                }
            }
        }
    }
    if (!dense) {
        pc.indirect.Get().rows[i] = command;
        return;
    }
    // Depth-only draws have no ordering dependency. Reserve contiguous
    // slots per wave, issuing one atomic per nonempty bin in the wave.
    [unroll] for (uint b=0u; b<3u; ++b) {
        const bool emit = command.instanceCount != 0u && target == b;
        const gpu::SpanSum<uint> wave = gpu::WaveSelect(emit);
        uint base = 0u;
        if (wave.total != 0u && WaveIsFirstLane())
            InterlockedAdd(pc.indirect.Get().rows[pc.commandCapacity+b].indexCount, wave.total, base);
        base = WaveReadLaneFirst(base);
        if (emit && base + wave.prefix < stride)
            pc.indirect.Get().rows[b*stride + base + wave.prefix] = command;
    }
}
