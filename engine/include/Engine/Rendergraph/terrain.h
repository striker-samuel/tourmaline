// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Tiled terrain heightfield — baked from authored H-tiles (no procedural
// fallback; see Rendergraph/terrain_pack.h + terrain_hfield.h).
//
// ::tour::World: worldSize x worldSize m from terrain.meta (default 4096 x 4096).
// The block grid derives from the meta: blocksPerAxis = worldSize / gBlock
// (default 16 x 16 G-blocks of 256 m), the H-tile grid from
// tilesPerAxis = worldSize / hTileSize (default 4 x 4 of 1024 m):
//  - near LODs L0/L1/L2 (64/32/16 quads, ::tour::TerrainVertex 32 B — the article's
//    Terrain I..III full-float layout) with skirts, one vertex buffer +
//    one shared index buffer per LOD;
//  - far L3 (16 quads, ::tour::TerrainFarVertex 12 B half4 + RGBA8):
//    grid coords and S-mask attributes; world XZ reconstructs in the
//    VS from the per-block push tail (blockSize/blocksPerAxis), height
//    samples the R16 atlas.
// Heights/normals come from the H-field (computed normals; the import stub
// stays reserved). Vertex color preserves S-tile RGBA attributes at all
// LODs: R = default surface blend, G/B = user material attributes,
// A < 0.5 = clipping hole (0 = hole, 255 = solid).
//
// Height atlas: the tilesPerAxis^2 H-tiles merged into ONE atlasRes^2
// R16_UNORM texture (RG16 bits copied verbatim — linear filtering stays
// CORRECT, unlike packed-RGBA filtering). One bindless slot serves the far
// VS, the shadow raymarch, and future collision/GI. Masks bake into vertex
// color and are dropped after the build (GPU mask textures land with the
// atlas in phase 4). Hole masking currently applies to visual terrain only,
// not CPU collision or heightfield-based shadow raymarching.
//
// Shadows (T3): shadowmap RECEIVE (lights[0] sun convention, PCF/EVSM like
// default_pom) combined with distance-aware heightfield self-shadowing
// (terrain_shadow.hlsli) by minimum visibility. Mode/steps ride the frag
// push tail from the RunConfig snapshot (TOURMALINE_TERRAIN_HFSHADOW[_STEPS]).
//
// Geometry production (SelectBlocks): CPU frustum-cull per block (AABB vs the 6
// viewProj planes) + distance LOD, then grouped binds (3x near full-format
// + 1x far) with one DrawIndexed per visible block. The terrain rides the
// SAME scene push constants as the Main pass; per-draw tails (shade/far)
// overlay bytes [192, 256).

#include <Engine/App/world.h>
#include <Engine/Memory/pool.h>
#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/Renderer.h>
#include <Engine/Renderer/mesh.h>
#include <Engine/Rendergraph/rendergraph.h>
#include <Engine/platform.h>

#include <glm/glm.hpp>

#include <array>
#include <cstdint>
#include <optional>
#include <vector>

namespace tour {

// Produced once per view. Depth, occlusion and shading consume identical
// block IDs, index ranges, skirts and far-grid instance IDs.
struct TerrainGeometry {
    std::array<std::vector<uint32_t>, 4> lodBlocks;
    std::vector<uint32_t> wetBlocks;
    [[nodiscard]] bool HasGround() const {
        return !lodBlocks[0].empty() || !lodBlocks[1].empty() || !lodBlocks[2].empty() ||
               !lodBlocks[3].empty();
    }
};

enum class TerrainPass { Main, Depth, Gbuffer, Reflection };

} // namespace tour

namespace smvk::terrain {

// ---- configuration ------------------------------------------------------
struct TerrainDesc {
    // LOD splits (AABB closest-approach distance, meters): < lodNearFull
    // draws L0, < lodMid draws L1, < lodFar draws L2, else far L3.
    float lodNearFull = 400.0f;
    float lodMid = 900.0f;
    float lodFar = 2000.0f;
    float maxDrawDistance = 10000.0f;
};

// Per-block baked constants (16 x 16 grid, row-major: idx = gz * 16 + gx).
struct TerrainBlockInfo {
    // ::tour::World-space AABB over the L0 surface, skirt bottom included in min.
    // Shared by all 4 LODs (L1/L2/far stay inside the L0 hull: same
    // heights, coarser grids + identical skirt drop).
    glm::vec3 min{0.0f};
    glm::vec3 max{0.0f};
    // This block's first vertex index per near LOD (shared per-LOD
    // indices are block-local; vertexOffset = vertexBase[lod]).
    std::array<int32_t, 3> vertexBase{0, 0, 0};
    // This block's first vertex index in the far buffer.
    int32_t farVertexBase = 0;
};

inline constexpr uint32_t kDefaultBlocksPerAxis = 16;

// Per-draw tail @192 for all LODs, mirrored by terrain_push.hlsli.
// The far VS receives its block id via firstInstance (gl_InstanceIndex).
struct TerrainBlockPush {
    uint32_t atlasSlot = 0xFFFFFFFFu; // R16 height-atlas bindless slot
    float originX = 0.0f;             // world origin (atlas uv00)
    float originZ = 0.0f;
    float invWorldSize = 0.0f; // 1/worldSize (uv = (xz-origin)*inv)
    float baseY = 0.0f;        // worldY = baseY + h01*range
    float range = 1.0f;
    int32_t hfShadow = 2;                 // 0 off | 1 receive | 2 receive+raymarch
    int32_t hfSteps = 32;                 // full-resolution ray budget
    uint32_t occlusionSlot = 0xFFFFFFFFu; // optional packed maximum height atlas
    // ::tour::World-size-driven far-block addressing (the near verts are baked
    // world-space; the far VS reconstructs XZ from blockIdx * blockSize):
    // blockSize == meta.gBlock, blocksPerAxis == worldSize / gBlock.
    float blockSize = 256.0f;
    uint32_t blocksPerAxis = 16;
    // Height-atlas texel size in UV (1 / atlasRes, atlasRes == tilesPerAxis
    // * hRes): the far VS's central-difference normal taps.
    float invAtlasRes = 1.0f / 4096.0f;
    uint32_t shadowHeightSlot = 0xFFFFFFFFu; // atlasSlot or ground + baked meshes
    float waterLevel = -3.4e38f;
    uint32_t waterReflection = UINT32_MAX;
    uint32_t ecotopes = 0;
};
static_assert(sizeof(TerrainBlockPush) == 64 &&
                  offsetof(TerrainBlockPush, shadowHeightSlot) == 48 &&
                  offsetof(TerrainBlockPush, waterLevel) == 52 &&
                  offsetof(TerrainBlockPush, waterReflection) == 56 &&
                  offsetof(TerrainBlockPush, ecotopes) == 60 &&
                  192 + sizeof(TerrainBlockPush) <= 256,
              "TerrainBlockPush moved - update terrain_push.hlsli");

inline constexpr uint32_t kTerrainPushOffset = 192;

inline constexpr const char* kTerrainVsPath = "content/shaders/terrain.vert.hlsl.spv";
inline constexpr const char* kTerrainPsPath = "content/shaders/terrain.frag.hlsl.spv";
inline constexpr const char* kTerrainFarVsPath = "content/shaders/terrainfar.vert.hlsl.spv";

struct TerrainField {
    TerrainDesc desc{};

    // Baked state (valid == built from a ::tour::TerrainSource).
    TerrainHField hfield{};                    // kept for queries (collision/T3 CPU)
    Holder<BufferHandle> vertexBuffer;         // ALL blocks x 3 near LODs
    Holder<BufferHandle> indexBuffers[3]{};    // one shared topology per LOD
    Holder<BufferHandle> farVertexBuffer;      // ALL blocks, ::tour::TerrainFarVertex
    Holder<BufferHandle> farIndexBuffer;       // one shared far topology
    Holder<TextureHandle> heightAtlas{};       // merged 4096 R16 (one slot)
    Holder<TextureHandle> occlusionAtlas{};    // cooked 2048x1024 R16 max hierarchy
    Holder<TextureHandle> shadowHeightAtlas{}; // only if baked meshes raised samples
    uint32_t shadowHeightSlot = 0xFFFFFFFFu;
    uint32_t occlusionSlot = 0xFFFFFFFFu;
    uint32_t atlasSlot = 0xFFFFFFFFu;
    bool valid = false;

    std::vector<TerrainBlockInfo> blocks; // blocksPerAxis^2, row-major
    std::array<uint32_t, 3> indicesPerLod{0, 0, 0};
    uint32_t blocksPerAxis = kDefaultBlocksPerAxis; // worldSize / gBlock
    uint32_t atlasRes = 4096;                       // tilesPerAxis * hRes
    uint32_t farIndexCount = 0;
    uint32_t vertexCount = 0;
    uint32_t farVertexCount = 0;
    glm::vec3 boundsMin{0.0f};
    glm::vec3 boundsMax{0.0f};

    Holder<ShaderModuleHandle> vsModule;
    Holder<ShaderModuleHandle> psModule;
    ShaderProgram program{};
    Holder<ShaderModuleHandle> farVsModule;
    ShaderProgram farProgram{}; // far VS + the SAME terrain frag
    Holder<ShaderModuleHandle> depthPsModule;
    ShaderProgram depthProgram{}, farDepthProgram{};
    Holder<ShaderModuleHandle> gbufferPsModule;
    ShaderProgram gbufferProgram{}, farGbufferProgram{};
    std::optional<float> waterLevel;
    bool ecotopes = false; // R = heath, B = wetland, remainder = meadow
    Holder<ShaderModuleHandle> waterVsModule, waterPsModule;
    ShaderProgram waterProgram{};
    bool EnsureWaterShaders(ResourceManager& ctx);
    [[nodiscard]] bool GbufferReady() const {
        return DepthReady() && gbufferProgram.shaderCount == 2 &&
               farGbufferProgram.shaderCount == 2;
    }
    [[nodiscard]] bool DepthReady() const {
        return valid && ShadersValid() && FarShadersValid() && depthProgram.shaderCount == 2 &&
               farDepthProgram.shaderCount == 2;
    }

    [[nodiscard]] bool ShadersValid() const {
        return program.shaderCount == 2 && !vsModule.empty() && !psModule.empty();
    }
    [[nodiscard]] bool FarShadersValid() const {
        return farProgram.shaderCount == 2 && !farVsModule.empty() && !psModule.empty();
    }

    bool EnsureShaders(ResourceManager& ctx,
                       const char* vsPath = kTerrainVsPath,
                       const char* psPath = kTerrainPsPath,
                       const char* farVsPath = kTerrainFarVsPath);
    void DestroyShaders();

    // HOT-RELOAD consumer leg (Rendergraph/ShaderSwap.h): fresh-first
    // module swap (a failed read keeps the standing module), zero the
    // programs, re-Ensure (the baked blocks survive). Returns true when
    // anything moved; the released old handles ride `retired` for the
    // caller's retirement pass.
    [[nodiscard]] bool ReloadShaders(ResourceManager& ctx,
                                     std::vector<ShaderModuleHandle>& retired);

    // Bakes G-blocks from the harvested source (H + S masks). Masks bake
    // into vertex color and are NOT retained. Idempotent (rebuilds).
    bool BuildFromSource(ResourceManager& ctx,
                         const ::tour::TerrainSource& src,
                         const TerrainDesc& d = TerrainDesc{});
    void Destroy();

    void SelectBlocks(tour::TerrainGeometry& geometry,
                      const glm::mat4& viewProj,
                      const glm::vec3& eye,
                      bool includeWater,
                      int fixedLod = -1,
                      float maxDistance = -1.0f,
                      uint32_t maxBlocks = UINT32_MAX) const;

    uint32_t RecordBlocks(CommandBuffer& cmd,
                          const tour::TerrainGeometry& geometry,
                          tour::TerrainPass pass,
                          const tour::IRenderer::PushConstants& push,
                          const DepthSettings& depth,
                          const StencilSettings& stencil,
                          const BlendSettings& blend,
                          const MSAASettings& msaa,
                          int hfShadow = 2,
                          int hfSteps = 32,
                          ShaderProgram* reflectionNear = nullptr,
                          ShaderProgram* reflectionFar = nullptr,
                          uint32_t waterReflection = UINT32_MAX);
};

} // namespace smvk::terrain
