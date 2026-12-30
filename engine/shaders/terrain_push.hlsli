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
#include "terrain_river.hlsli"
static const uint WATER_LAKE = 0u;
static const uint WATER_OCEAN = 1u;
static const uint WATER_RIVER = 2u;
static const uint WATER_SWASH = 3u;
#else
struct TerrainGrassBatches {
    uint4 layers;
    uint snowSlots;
    uint plantGrid; // plant grid | road atlas << 16
    uint64_t tracks;
    uint plantMargins[16]; // left, right, top inset in 1/256 units per atlas tile
    uint4 batches[12288]; // terrain_surfaces::GrassCapacity
};
#endif

struct TerrainPushBlock
{
    GPU_PTR_READ(TerrainPatches) patches;
#ifdef TERRAIN_WATER_PIXEL
    // WaterHeader at bytes 8..15. Swash reads draws only in the vertex stage.
    float mirrorLevel;
    uint mirrorWeightAndOcean;
#elif defined(TERRAIN_SCATTER_MESH)
    // Scatter has no terrain draw list. Reuse bytes 8..15 for dispatch bounds.
    uint siteCount, vertexCount;
#else
    GPU_PTR_READ(TerrainDraws) draws;
#endif
#ifdef TERRAIN_WATER
    uint waterCells;
    uint waterModel;
    GPU_PTR_READ(RiverSegments) rivers;
#else
    uint firstVisible; // grass cards pack RGBA in low 16, R8 in high 16 (0xffff absent)
    uint surfaceMode; // 1 = blades, otherwise packed crown areas (zero without woodland)
#ifdef TERRAIN_GRASS
    GPU_PTR_READ(TerrainGrassBatches) grass;
#else
    // Soil and grass are independent draws with the same 64-byte header.
    uint64_t tracks;
#endif
#endif
#if defined(TERRAIN_GRASS) || defined(TERRAIN_WATER)
    uint64_t surfaceAddress;
    uint64_t windVolumes;
#else
    uint4 reliefSlots;
#endif
    // Terrain: mode | editor view << 8 | soil << 16, snow pair, overview | road atlas << 16, contact.
    uint4 reliefSettings;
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
    uint bankSlots; // opaque terrain uses the transparency word for gravel detail | color << 16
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
#ifdef TERRAIN_WATER
    uint waterReflection;
#else
    uint riverHeightSlot;
#endif
    uint ecotopes; // palette in low byte, five 2-bit log2 resolution increases from bit 8
};

GPU_PUSH(TerrainPushBlock, pcT);

uint TerrainPalette()
{
    return pcT.ecotopes & 255u;
}

// Texture resolution changes the mip choice, never world-space periods,
// parallax reach, or the physical displacement used by the depth pass.
float TerrainLayerBias(uint layer)
{
    return float((pcT.ecotopes >> (8u + 2u * layer)) & 3u);
}

float TerrainLayerMip(float footprintAt1K, uint layer)
{
    return max(0.f, log2(max(footprintAt1K, 1.e-5f)) + TerrainLayerBias(layer));
}

#include "double_float.hlsli"

// Main depth, shading and motion reconstruction share the same split eye.
// Mirrors have an independent absolute VP, even in the same frame.
float4 TerrainClipPosition(float3 anchor, float3 local)
{
    if (pcT.mainRenderView < MAX_RENDER_VIEWS)
    {
        RenderView view = pcT.renderViews.Get().views[pcT.mainRenderView];
        if ((view.m_renderViewFlags & RENDERVIEW_FLAG_MAIN_VIEW) != 0u)
        {
            float3 relative = CameraRelativePoint(anchor, local,
                pcT.frameUniforms.Get().cameraOriginHigh.xyz,
                pcT.frameUniforms.Get().cameraOriginLow.xyz);
            return mul(pcT.frameUniforms.Get().relativeViewProj, float4(relative, 1));
        }
        return mul(view.m_viewProjectionMatrix, float4(anchor + local, 1));
    }
    return mul(pcT.frameUniforms.Get().viewProj, float4(anchor + local, 1));
}

float TerrainHeight01(uint slot, float2 uv)
{
    return textures[NonUniformResourceIndex(slot)].SampleLevel(samplers[2], uv, 0).r;
}

#ifndef TERRAIN_WATER
// Classify a complete cell before filtering. The dry sentinel must
// never participate in a difference, especially at a flat lake edge.
float RapidCell(float2 uv, float2 size)
{
    float4 levels = textures[NonUniformResourceIndex(pcT.riverHeightSlot)].GatherRed(samplers[2], uv);
    if (any(levels <= 0.f)) return 0.f;
    float2 delta = float2(levels.y + levels.z - levels.x - levels.w,
                          levels.x + levels.y - levels.z - levels.w);
    float grade = length(delta * size) * (.5f * pcT.range * pcT.invWorldSize);
    return smoothstep(.075f,.16f,grade);
}

float RapidShelf(float2 uv, float clearance, bool blendCells = false, float limit = 17.f)
{
    [branch] if (clearance >= limit || pcT.riverHeightSlot == 0xffffffffu)
        return 0.f;
    uint w, h;
    textures[NonUniformResourceIndex(pcT.riverHeightSlot)].GetDimensions(w, h);
    float2 size = float2(w, h);
    float fade = 1.f - smoothstep(limit * (10.f / 17.f),limit,clearance);
    // Keep the single gather for discrete plant and gravel candidates.
    if (!blendCells)
        return RapidCell(uv, size) * fade;

    // Gather cells are centred on integer texel coordinates. Shade
    // continuously across the shared edge and only read neighbours
    // that contribute. Cell interiors still need one gather.
    float2 grid = uv * size;
    float2 cell = floor(grid + .5f);
    float2 delta = grid - cell;
    float2 weight = smoothstep(.25f,.75f,abs(delta));
    float2 inv = rcp(size);
    float2 p = cell * inv;
    float2 q = (cell + sign(delta)) * inv;
    float low = RapidCell(p, size);
    [branch] if (weight.x > 0.f)
        low = lerp(low, RapidCell(float2(q.x,p.y), size), weight.x);
    [branch] if (weight.y > 0.f)
    {
        float high = RapidCell(float2(p.x,q.y), size);
        [branch] if (weight.x > 0.f)
            high = lerp(high, RapidCell(q, size), weight.x);
        low = lerp(low, high, weight.y);
    }
    return low * fade;
}

float RiverClearance(float2 uv, float height)
{
    [branch] if (pcT.riverHeightSlot != 0xffffffffu)
    {
        float level = TerrainHeight01(pcT.riverHeightSlot, uv);
        if (level > 0.f)
            return height - (pcT.baseY + level * pcT.range);
    }
    return 1.e6f;
}
#endif
