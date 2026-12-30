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
// One shared 16x16 patch draws the resident roots and streamed quadtree
// leaves. Each sample stores height and the authored RGBA8 attributes
// (A < 0.5 clips holes). The R16 atlas remains available to material,
// normal, water and shadow queries independently of streaming.
//
// Shadows (T3): shadowmap RECEIVE (lights[0] sun convention, PCF/EVSM like
// default_pom) combined with distance-aware heightfield self-shadowing
// (terrain_shadow.hlsli) by minimum visibility. Mode/steps ride the frag
// push tail from the RunConfig snapshot (TOURMALINE_TERRAIN_HFSHADOW[_STEPS]).
//
// SelectBlocks culls roots and water. PreparePatches refines the visible
// roots once for depth and shading. Reflection uses a separate root list.

#include <Engine/App/world.h>
#include <Engine/Graph/procedural_surface.h>
#include <Engine/Memory/pool.h>
#include <Engine/Placement/canopy_projection.h>
#include <Engine/RHI/resource_manager.h>
#include <Engine/Renderer/Renderer.h>
#include <Engine/Renderer/mesh.h>
#include <Engine/Rendergraph/rendergraph.h>
#include <Engine/Rendergraph/terrain_height_edit.h>
#include <Engine/Rendergraph/terrain_quadtree.h>
#include <Engine/Scene/terrain_tracks.h>
#include <Engine/Scene/water_settings.h>
#include <Engine/WorldPartition/WindVolumes.h>
#include <Engine/platform.h>

#include <glm/glm.hpp>
#include <glm/packing.hpp>

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

namespace tour {
namespace terrain_lod {
struct Runtime;

// Per-flight links into the same contour and consecutive SurfaceLayer rows
// used by the ocean ribbon. Mirrored by ShoreSpray in particles_emit.cs.hlsl.
struct alignas(8) ShoreSpray {
    uint64_t contours = 0, roots = 0, layers = 0, frameUniforms = 0;
    uint32_t layerCount = 0, blocks = 0, atlas = UINT32_MAX, riverAtlas = UINT32_MAX;
    glm::vec2 origin{};
    float invWorld = 0.f, baseY = 0.f;
    float range = 0.f, snowLine = 0.f;
    glm::vec2 wind{};
};
static_assert(sizeof(ShoreSpray) == 80 && offsetof(ShoreSpray, frameUniforms) == 24 &&
              offsetof(ShoreSpray, layerCount) == 32 && offsetof(ShoreSpray, riverAtlas) == 44 &&
              offsetof(ShoreSpray, origin) == 48 && offsetof(ShoreSpray, range) == 64 &&
              offsetof(ShoreSpray, wind) == 72);
} // namespace terrain_lod

enum class TerrainPass { Main, Depth, Gbuffer, Reflection };

// Produced once per view. Depth, occlusion and shading consume identical
// block IDs, index ranges, skirts and far-grid instance IDs.
struct TerrainGeometry {
    std::array<std::vector<uint32_t>, 4> lodBlocks;
    std::vector<uint32_t> wetBlocks;
    smvk::LogicalBufferHandle input{}, output{};
    smvk::BufferHandle draws{};
    bool ocean = false;
    bool waterBehindRidge = false;
    float lakeMirrorLevel = 0.f;
    float lakeMirrorWeight = 0.f;
    smvk::LogicalBufferHandle shorelineOutput{};
    smvk::BufferHandle shorelineDraw{};
    uint64_t shorelineAddress = 0;
    uint64_t shoreSprayAddress = 0; // ShoreSpray in this flight's patch input
    struct MeshDraw {
        uint64_t address;
        uint32_t vertices, candidates;
        uint32_t surfaceTexture = UINT32_MAX;
        uint32_t siteSeed = 0;
        uint32_t batches = 0;

        [[nodiscard]] uint32_t Sites() const {
            return batches * candidates;
        }
        [[nodiscard]] uint32_t TaskGroups() const {
            return (Sites() + 31u) / 32u;
        }
        [[nodiscard]] bool Fits(const smvk::MeshShaderLimits& limits) const {
            return TaskGroups() <= limits.maxTaskWorkGroupCount[0] &&
                   TaskGroups() <= limits.maxTaskWorkGroupTotalCount;
        }
    };
    std::array<MeshDraw, ProceduralSurfaces::MaxMeshes> meshDraws{};
    std::array<uint64_t, ProceduralSurfaces::MaxFoam> foamDraws{};
    uint32_t meshCount = 0, foamCount = 0;
    uint64_t windAddress = 0;
    uint64_t surfaceLookup = 0; // camera-selected patch table for canopy pivots and emitters
    uint32_t driftRiverAtlas = UINT32_MAX;
    bool mainLoadsTerrainDepth = false;
    bool profileDraws = false;
    uint64_t riverAddress = 0;
    uint64_t rapidAddress = 0; // optional emitter index list in this flight's input
    uint32_t riverCount = 0;
    std::vector<uint32_t> rapidSegments;
    uint64_t grassAddress = 0;
    uint64_t trackAddress = 0;
    uint32_t powderContact = UINT32_MAX; // low 16-bit relief slot, then log2 size above 1K
    uint32_t screenVisibility = UINT32_MAX;
    uint32_t grassCount = 0;
    uint64_t drawAddress = 0;
    uint64_t address = 0;
    uint32_t count = 0;
    terrain_lod::Refinements refinements;
    // The camera prepass uses the same terrain displacement, scatter sites,
    // wind and cutouts as Main. Water and shoreline ribbons own separate depth rules.
    // Reuse only a loaded prepass. Solid diagnostics deliberately omit alpha.
    [[nodiscard]] smvk::DepthSettings GroundDepth(TerrainPass pass,
                                                  bool solid,
                                                  smvk::DepthSettings depth) const {
        if (pass == TerrainPass::Main && mainLoadsTerrainDepth && !solid) {
            depth.depthFunc = smvk::CompareOp::Equal;
            depth.writeEnable = false;
        }
        return depth;
    }

    [[nodiscard]] bool HasGround() const {
        return !lodBlocks[0].empty() || !lodBlocks[1].empty() || !lodBlocks[2].empty() ||
               !lodBlocks[3].empty();
    }
};

enum class TerrainChannelView : uint32_t {
    Material,
    Ecotope,
    Density,
    Coverage,
    Albedo,
    MatCap,
    Lods
};

// Analytic material capture for relief inspection. View-space light angle
// is clockwise from the top of the viewport. Slope gain affects shading only.
struct TerrainMatCap {
    enum class Finish : uint8_t { Clay, Silver, Terracotta };
    Finish finish = Finish::Clay;
    float angle = -45.f;
    float relief = 1.5f;
    bool water = true; // CPU geometry selection only, independent of surface scatter

    uint32_t Pack() const {
        const float radians = glm::radians(angle);
        // XY unit light direction, slope gain in 1/60 steps, finish ID.
        return glm::packUnorm4x8(glm::vec4(.5f + .5f * glm::sin(radians),
                                           .5f + .5f * glm::cos(radians),
                                           glm::clamp(relief, .5f, 4.f) * (60.f / 255.f),
                                           uint8_t(finish) / 255.f));
    }
};

} // namespace tour

namespace smvk::terrain {

// ---- configuration ------------------------------------------------------
struct TerrainDesc {
    // Distance buckets order root submission. lodFar also bounds live
    // page demand. Geometric error selects subdivisions inside each root.
    float lodNearFull = 400.0f;
    float lodMid = 900.0f;
    float lodFar = 2000.0f;
    // Resident roots and water run to the view's clip planes. Only an
    // explicit distance budget adds a spherical cutoff inside the frustum.
    float maxDrawDistance = std::numeric_limits<float>::infinity();
    // LOD 0..2 can use resident pages. LOD 3 always draws the root.
    std::array<float, 3> pixelBudget{4.f, 4.f, 4.f};
    float refinementRadius = 42.f;
    float scatterRadius = 320.f;
    float reliefDistanceScale = 1.f;
    float parallaxDistanceScale = 1.f;
    float localShadowDistance = 112.f;
    float glintDistance = 240.f;
    float ridgeDistance = 600.f;
    float groveDistance = 2150.f;
    float shadowReach = 4096.f;
    float shadowViewDistance = 0.f; // zero keeps the ray at every camera distance
    int mirrorShadowSteps = 16;
    int fogShadowSteps = 32;
};

// Per-block baked constants (16 x 16 grid, row-major: idx = gz * 16 + gx).
struct TerrainBlockInfo {
    // Includes the source filtering footprint and skirt depth.
    glm::vec3 min{0.0f};
    glm::vec3 max{0.0f};
    // Quarter-block minima refine the mirror receiver bounds at the coast.
    // Zero padding marks a synthetic block without subcell information.
    std::array<float, 16> waterMin{};
    float waterPad = 0.f;
    bool solid = false; // complete mask coverage, required for local occlusion
};

inline constexpr uint32_t kDefaultBlocksPerAxis = 16;

// Per-draw tail @192 for all LODs, mirrored by terrain_push.hlsli.
// firstInstance selects the block record at every LOD.
struct TerrainBlockPush {
    // All geometry passes use the authored datum, even inland. The same
    // soil blend moves both displaced vertices and scatter roots.
    explicit TerrainBlockPush(std::optional<float> seaLevel) noexcept
        : waterLevel(seaLevel.value_or(-3.4e38f)) {}

    uint32_t atlasSlot = 0xFFFFFFFFu; // R16 height-atlas bindless slot
    float originX = 0.0f;             // world origin (atlas uv00)
    float originZ = 0.0f;
    float invWorldSize = 0.0f; // 1/worldSize (uv = (xz-origin)*inv)
    float baseY = 0.0f;        // worldY = baseY + h01*range
    float range = 1.0f;
    int32_t hfShadow = 2;                 // 0 off | 1 receive | 2 receive+raymarch
    int32_t hfSteps = 32;                 // full-resolution ray budget
    uint32_t occlusionSlot = 0xFFFFFFFFu; // optional packed maximum height atlas
    // World-to-grid scale for terrain and water:
    // blockSize == meta.gBlock, blocksPerAxis == worldSize / gBlock.
    float blockSize = 256.0f;
    uint32_t blocksPerAxis = 16;
    // Height-atlas texel size in UV (1 / atlasRes, atlasRes == tilesPerAxis
    // * hRes): the far VS's central-difference normal taps.
    float invAtlasRes = 1.0f / 4096.0f;
    uint32_t shadowHeightSlot = 0xFFFFFFFFu; // atlasSlot or ground + baked meshes
    float waterLevel;
    uint32_t waterReflection = UINT32_MAX;
    uint32_t ecotopes = 0; // Low byte selects palette, bits 8..17 carry TSF6 tile sizes.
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
    TerrainHField hfield{}; // kept for queries (collision/T3 CPU)
    std::shared_ptr<tour::terrain_lod::Runtime> detail;
    std::shared_ptr<tour::TerrainTracks> tracks;
    std::optional<tour::ProceduralSurfaces> surfaces;
    tour::WindLayers windVolumes;
    glm::vec2 surfaceWind{};
    bool waveSpray = false;
    bool riverSpray = false;
    bool terrainDrift = false;
    glm::uvec4 alpineWater{}; // deep/shallows RGBA8, snow line bits, override mask
    glm::vec4 waves{1.f};     // speed, swell, chop, whitecaps
    Holder<BufferHandle> indexBuffer;
    Holder<TextureHandle> heightAtlas{};       // merged 4096 R16 (one slot)
    Holder<TextureHandle> occlusionAtlas{};    // cooked 2048x1024 R16 max hierarchy
    Holder<TextureHandle> shadowHeightAtlas{}; // only if baked meshes raised samples
    uint32_t shadowHeightSlot = 0xFFFFFFFFu;
    uint32_t occlusionSlot = 0xFFFFFFFFu;
    uint32_t atlasSlot = 0xFFFFFFFFu;
    bool valid = false;

    std::vector<TerrainBlockInfo> blocks;           // blocksPerAxis^2, row-major
    uint32_t blocksPerAxis = kDefaultBlocksPerAxis; // worldSize / gBlock
    uint32_t atlasRes = 4096;                       // capped at 4096
    glm::vec3 boundsMin{0.0f};
    glm::vec3 boundsMax{0.0f};

    Holder<ShaderModuleHandle> cullModule;
    ShaderProgram cullProgram{};
    Holder<ShaderModuleHandle> vsModule;
    Holder<ShaderModuleHandle> psModule;
    ShaderProgram program{};
    Holder<ShaderModuleHandle> farVsModule;
    ShaderProgram farProgram{}; // far VS + the SAME terrain frag
    Holder<ShaderModuleHandle> depthPsModule;
    ShaderProgram depthProgram{}, farDepthProgram{};
    Holder<ShaderModuleHandle> gbufferPsModule, scatterGbufferPs, scatterLitPs;
    ShaderProgram gbufferProgram{}, farGbufferProgram{};
    // Solid-color debug variant (TOURMALINE_TERRAIN_SOLID=1): uniform gray,
    // same VS/displacement, no shading — reveals culling holes as clean gaps.
    Holder<ShaderModuleHandle> solidPsModule;
    ShaderProgram solidProgram{}, farSolidProgram{};
    bool solid = false;
    std::optional<float> waterLevel;
    float perimeterHigh = 0;
    bool basalt = false;
    uint32_t reliefMode = 2; // RunConfig::terrainRelief, selected before BuildFromSource
    // Packed Q8 projected areas per square metre at full planting
    // density, for the terrain lighting proxy beyond the shadow cascades.
    uint32_t canopyArea = 0;
    tour::CanopyProjection canopyProjection{};
    bool grass = true;
    uint32_t grassAlphaSize = 0;
    bool scatterMesh = false;
    Holder<ShaderModuleHandle> grassVs, grassTask, grassMesh;
    void SetScatterMesh(ResourceManager& ctx, bool enabled);
    [[nodiscard]] bool ScatterMeshReady() const {
        return scatterMesh && !grassTask.empty() && !grassMesh.empty();
    }
    [[nodiscard]] bool UsesScatterMesh(const tour::TerrainGeometry& geometry) const;
    [[nodiscard]] PipelineStage GroundStages() const {
        return ScatterMeshReady()
                   ? PipelineStageBit_Vertex | PipelineStageBit_Task | PipelineStageBit_Mesh
                   : PipelineStage{PipelineStageBit_Vertex};
    }
    bool spatialWater = false; // interpolate existing root mask samples across water
    tour::TerrainChannelView channelView = tour::TerrainChannelView::Material;
    tour::TerrainMatCap matCap;
    bool ShowWater(bool detailEnabled) const {
        return waterProgram.shaderCount == 2 &&
               (channelView == tour::TerrainChannelView::MatCap ? matCap.water : detailEnabled);
    }
    bool ecotopes = false; // R = heath, B = wetland, remainder = meadow
    Holder<ShaderModuleHandle> waterVsModule, waterPsModule;
    ShaderProgram waterProgram{};
    Holder<ShaderModuleHandle> shorelineModule;
    ShaderProgram shorelineProgram{};
    [[nodiscard]] bool ReliefReady() const;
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

    // Build root coverage and retain page sources for asynchronous refinement.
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

    void ReleasePatchBindings(RenderGraph& graph);
    [[nodiscard]] bool CanCullPatches(const tour::TerrainGeometry& geometry, uint32_t flight) const;
    void CullPatches(ResourceManager& ctx,
                     RenderGraph& graph,
                     tour::TerrainGeometry& geometry,
                     uint32_t flight,
                     LogicalBufferHandle hiz,
                     uint64_t address,
                     uint32_t info,
                     const glm::mat4& vp,
                     const glm::vec3& eye);
    // Notify on the render thread after editing resident mask tiles.
    bool UpdateHeights(ResourceManager& ctx,
                       const tour::TerrainSource& source,
                       tour::terrain_lod::HeightEdit rect);
    void UpdateCanopyCover(ResourceManager& ctx,
                           const tour::TerrainSource& source,
                           std::span<const uint32_t> tiles);
    void MarkMaskTiles(std::span<const uint32_t> tiles);
    void PreparePatches(ResourceManager& ctx,
                        const tour::TerrainSource& source,
                        RenderGraph& graph,
                        tour::TerrainGeometry& geometry,
                        const glm::mat4& vp,
                        const glm::vec3& eye,
                        uint32_t height,
                        uint32_t flight,
                        const glm::mat4* warm,
                        const tour::WaterSettings& water,
                        uint64_t frameUniforms,
                        bool showDetail = true);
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
                          uint32_t waterReflection = UINT32_MAX,
                          const smvk::Shader* wireFragment = nullptr);
};

} // namespace smvk::terrain
