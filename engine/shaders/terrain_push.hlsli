// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "terrain_patch.hlsli"

// Terrain push block: DXC allows a SINGLE push_constant block per entry, so
// terrain shaders that need the per-draw tail declare ONE block here.
// The first 64 bytes replace the unused model matrix. Bytes 64..192 match
// push_constants.hlsli. Bytes [192, 256) carry the C++ TerrainBlockPush
// tail (Rendergraph/terrain.h, static_assert(sizeof==64) pins it).
// Shaders using this block MUST #define TERRAIN_NOPC before including
// common.hlsli (excludes the scene pc from that stage — same split as
// DEFAULT_DIRECT_PASS / PLACEMENT_INSTANCED_PASS).
// Drift rule: any field added to PushConstants below byte 192 must be
// mirrored here (like DefaultVsPush in default.vert.hlsl).

#ifdef TERRAIN_WATER
// The water draw reuses the grass header slots at bytes 16..31.
// The final component holds speed in the first section and foam in the second.
struct RiverSection { float4 centerDistance; float4 acrossGradeParam; };
struct RiverSegment { RiverSection a; RiverSection b; };
struct RiverSegments { RiverSegment items[65536]; };
static const uint WATER_LAKE = 0u;
static const uint WATER_OCEAN = 1u;
static const uint WATER_RIVER = 2u;
static const uint WATER_SWASH = 3u;
#else
struct TerrainGrassBatches { uint4 batches[1024]; };
#endif

struct TerrainPushBlock
{
    GPU_PTR_READ(TerrainPatches) patches;
#ifdef TERRAIN_GRASS
    uint64_t windVolumes;
#else
    GPU_PTR_READ(TerrainDraws) draws;
#endif
#ifdef TERRAIN_WATER
    uint waterCells;
    uint waterModel;
    GPU_PTR_READ(RiverSegments) rivers;
#else
#ifdef TERRAIN_GRASS
    uint64_t surfaceAddress;
#else
    uint firstVisible;
    uint reserved;
#endif
    GPU_PTR_READ(TerrainGrassBatches) grass;
#endif
#ifdef TERRAIN_WATER
    uint64_t surfaceAddress;
    uint2 unusedSurface;
#elif defined(TERRAIN_GRASS)
    uint candidatesPerBatch;
    uint3 unusedSurface;
#else
    uint4 reliefSlots;
#endif
    uint2 reliefSettings; // x = terrain detail mode, y = asuint(snow line in metres)
    uint64_t deformationAddress; // optional per-flight terrain displacement table
    GPU_PTR_READ(FrameUniforms) frameUniforms;
    GPU_PTR_READ(LightBuffer) bLights;
    GPU_PTR_READ(MaterialsBuffer) bMats;
    GPU_PTR_READ(DirectionalCascadeBuffer) cascadeBuffer;
    uint materialId;
    uint comparisonSamplerId;
    uint numCascades;
    uint cascadeIndex;
    GPU_PTR_READ(ForwardPlusLightBuffer) fpLights;
    GPU_PTR_READ(ForwardPlusTileCountBuffer) fpTileCounts;
    GPU_PTR_READ(ForwardPlusTileIndexBuffer) fpTileIndices;
    uint fpTileCountX;
    uint fpLightCount;
    uint fpTileSize;
    uint fpMaxPerTile;
    GPU_PTR_READ(SpotShadowBuffer) spotShadowBuffer;
    uint spotShadowMapIndex;
    uint spotShadowCount;
    uint spotIndex;
    uint pad_pc;
    GPU_PTR_READ(RenderViewBuffer) renderViews;
    uint mainRenderView;
    uint renderViewIndex;
    // Terrain tail (C++ TerrainBlockPush words).
    uint atlasSlot;
    float originX;
    float originZ;
    float invWorldSize;
    float baseY;
    float range;
    int hfShadow;
    int hfSteps;
    uint occlusionSlot;
    float blockSize;
    uint blocksPerAxis;
    float invAtlasRes;
    uint shadowHeightSlot;
    float waterLevel;
    uint waterReflection;
    uint ecotopes;
};

GPU_PUSH(TerrainPushBlock, pcT);

float TerrainHeight01(uint slot, float2 uv)
{
    return textures[NonUniformResourceIndex(slot)].SampleLevel(samplers[2], uv, 0).r;
}
