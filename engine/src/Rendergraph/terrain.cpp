// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Tiled terrain heightfield, baked from authored H-tiles — see
// Rendergraph/terrain.h. CPU bake: per-block LOD grids from the H-field
// (terrain_blocks.h) into one vertex buffer + one shared index buffer per
// LOD. Draw: 6-plane frustum cull + distance LOD, grouped into three
// pipeline phases (one per LOD topology).

#include <Engine/Renderer/Renderer.h>
#include <Engine/Renderer/vertex_layouts.h>
#include <Engine/Rendergraph/terrain.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <Engine/Rendergraph/terrain_occlusion.h>
#include <Engine/Utils/shader_library.h> // the unified shader reader (dev trees + engine-shaders.pak)

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace smvk::terrain {

static constexpr const char* kTerrainDepthPs = "content/shaders/terrain_depth.frag.hlsl.spv";

static constexpr const char* kTerrainGbufferPs = "content/shaders/terrain_gbuffer.frag.hlsl.spv";

bool TerrainField::EnsureShaders(ResourceManager& ctx,
                                 const char* vsPath,
                                 const char* psPath,
                                 const char* farVsPath) {
    bool ok = true;
    try {
        if (vsModule.empty())
            vsModule =
                ctx.CreateShaderModule(tour::Read(vsPath ? vsPath : kTerrainVsPath), "terrainVert");
        if (psModule.empty())
            psModule =
                ctx.CreateShaderModule(tour::Read(psPath ? psPath : kTerrainPsPath), "terrainFrag");
        if (farVsModule.empty())
            farVsModule = ctx.CreateShaderModule(
                tour::Read(farVsPath ? farVsPath : kTerrainFarVsPath), "terrainFarVert");
    } catch (...) {
        ok = false;
    }
    if (vsModule.empty() || psModule.empty())
        ok = false;
    if (ok && !ShadersValid()) {
        Shader vs{.module = vsModule, .entryPoint = "mainVS", .stage = ShaderStage::Vertex};
        Shader ps{.module = psModule, .entryPoint = "mainPS", .stage = ShaderStage::Fragment};
        program = {.shaders = {vs, ps}, .shaderCount = 2};
    }
    if (farVsModule.empty() || psModule.empty())
        ok = false;
    if (ok && !FarShadersValid()) {
        Shader vs{.module = farVsModule, .entryPoint = "mainVS", .stage = ShaderStage::Vertex};
        Shader ps{.module = psModule, .entryPoint = "mainPS", .stage = ShaderStage::Fragment};
        farProgram = {.shaders = {vs, ps}, .shaderCount = 2};
    }
    // A missing optional variant leaves the lit programs available.
    const auto ensurePair = [&](const char* path,
                                const char* name,
                                Holder<ShaderModuleHandle>& module,
                                ShaderProgram& nearVariant,
                                ShaderProgram& farVariant) {
        if (!ok || nearVariant.shaderCount != 0)
            return;
        try {
            if (module.empty())
                module = ctx.CreateShaderModule(tour::Read(path), name);
        } catch (...) {
            return;
        }
        if (!module.empty()) {
            Shader ps{.module = module, .entryPoint = "mainPS", .stage = ShaderStage::Fragment};
            nearVariant = {.shaders = {program.shaders[0], ps}, .shaderCount = 2};
            farVariant = {.shaders = {farProgram.shaders[0], ps}, .shaderCount = 2};
        }
    };
    ensurePair(kTerrainDepthPs, "terrainDepth", depthPsModule, depthProgram, farDepthProgram);
    ensurePair(
        kTerrainGbufferPs, "terrainGbuffer", gbufferPsModule, gbufferProgram, farGbufferProgram);
    return ok;
}

static constexpr const char* kWaterVs = "content/shaders/terrain_water.vert.hlsl.spv";
static constexpr const char* kWaterPs = "content/shaders/terrain_water.frag.hlsl.spv";

bool TerrainField::EnsureWaterShaders(ResourceManager& ctx) {
    try {
        if (waterVsModule.empty())
            waterVsModule = ctx.CreateShaderModule(tour::Read(kWaterVs), "terrainWaterVert");
        if (waterPsModule.empty())
            waterPsModule = ctx.CreateShaderModule(tour::Read(kWaterPs), "terrainWaterFrag");
    } catch (...) {
        return false;
    }
    if (waterVsModule.empty() || waterPsModule.empty())
        return false;
    Shader vs{.module = waterVsModule, .entryPoint = "mainVS", .stage = ShaderStage::Vertex};
    Shader ps{.module = waterPsModule, .entryPoint = "mainPS", .stage = ShaderStage::Fragment};
    waterProgram = {.shaders = {vs, ps}, .shaderCount = 2};
    return true;
}

void TerrainField::DestroyShaders() {
    waterProgram = smvk::ShaderProgram();
    waterVsModule = {};
    waterPsModule = {};
    program = ShaderProgram();
    farProgram = ShaderProgram();
    depthProgram = ShaderProgram();
    farDepthProgram = ShaderProgram();
    gbufferProgram = ShaderProgram();
    farGbufferProgram = ShaderProgram();
    vsModule = {};
    psModule = {};
    farVsModule = {};
    depthPsModule = {};
    gbufferPsModule = {};
}

bool TerrainField::ReloadShaders(ResourceManager& ctx, std::vector<ShaderModuleHandle>& retired) {
    bool any = false;
    any |= SwapShaderModule(ctx, kTerrainVsPath, "terrainVert", vsModule, retired);
    any |= SwapShaderModule(ctx, kTerrainPsPath, "terrainFrag", psModule, retired);
    any |= SwapShaderModule(ctx, kTerrainFarVsPath, "terrainFarVert", farVsModule, retired);
    any |= SwapShaderModule(ctx, kTerrainDepthPs, "terrainDepth", depthPsModule, retired);
    any |= SwapShaderModule(ctx, kTerrainGbufferPs, "terrainGbuffer", gbufferPsModule, retired);
    if (waterLevel) {
        bool changed = SwapShaderModule(ctx, kWaterVs, "terrainWaterVert", waterVsModule, retired);
        changed |= SwapShaderModule(ctx, kWaterPs, "terrainWaterFrag", waterPsModule, retired);
        if (changed)
            any |= EnsureWaterShaders(ctx);
    }
    if (!any)
        return false;
    program = ShaderProgram();
    farProgram = ShaderProgram();
    depthProgram = ShaderProgram();
    farDepthProgram = ShaderProgram();
    gbufferProgram = ShaderProgram();
    farGbufferProgram = ShaderProgram();
    EnsureShaders(ctx);
    return true;
}

bool TerrainField::BuildFromSource(ResourceManager& ctx,
                                   const ::tour::TerrainSource& src,
                                   const TerrainDesc& d) {
    if (!src.hasTerrain || !src.hfield.valid()) {
        std::fprintf(stderr, "[terrain] no valid terrain source (empty or broken harvest)\n");
        return false;
    }
    const TerrainHField& hf = src.hfield;
    if (!src.occlusionTiles.empty() && src.occlusionTiles.size() != hf.tiles.size())
        return false;
    // ::tour::World-size-driven grid: one G-block of meta.gBlock meters (default
    // 256) per cell, so blocksPerAxis == worldSize/gBlock; the height atlas
    // tiles likewise derive from worldSize/hTileSize. The default 4096 m
    // world keeps the original 16 x 16 block grid, so the sampled samples
    // and tests stay byte-identical.
    const uint32_t blocksPerAxis = static_cast<uint32_t>(
        std::lround(static_cast<double>(hf.meta.worldSize) / static_cast<double>(hf.meta.gBlock)));
    const uint32_t tilesPerAxis = static_cast<uint32_t>(std::lround(
        static_cast<double>(hf.meta.worldSize) / static_cast<double>(hf.meta.hTileSize)));
    if (blocksPerAxis < 1 || blocksPerAxis > tour::limits::MaxTerrainBlocksPerAxis ||
        tilesPerAxis < 1 || src.masks.size() != size_t(blocksPerAxis) * size_t(blocksPerAxis) ||
        !std::all_of(
            src.masks.begin(),
            src.masks.end(),
            [](const auto& tile) {
                return tile.size() == size_t(kMaskTileRes) * kMaskTileRes * 4;
            })) {
        std::fprintf(stderr, "[terrain] no valid terrain source (empty or broken harvest)\n");
        return false;
    }

    Destroy();
    desc = d;
    hfield = hf; // retained for queries (collision / T3 CPU)
    this->blocksPerAxis = blocksPerAxis;
    blocks.resize(size_t(blocksPerAxis) * size_t(blocksPerAxis));

    MaskSet masks;
    masks.tiles = &src.masks;
    masks.tilesPerAxis = blocksPerAxis;
    masks.res = kMaskTileRes;

    // ---- per-LOD shared topologies ------------------------------------
    // Winding references: real baked positions (L0 block (0,0) for the
    // near pattern; a 16-grid height sample for the far pattern — same
    // ring layout, resolution-independent check).
    std::vector<std::vector<uint32_t>> lodIndices(3);
    // Shared edge-specific topology, independent of sampled block heights.
    for (int l = 0; l < 3; ++l)
        BuildBlockIndices(kBlockLods[l], lodIndices[size_t(l)]);
    for (int l = 0; l < 3; ++l)
        indicesPerLod[size_t(l)] = uint32_t(lodIndices[size_t(l)].size());

    // ---- per-block verts (L0 AABB first, then all LOD ranges) ----------
    std::vector<::tour::TerrainVertex> verts;
    verts.reserve(size_t(1600000));
    std::vector<::tour::TerrainFarVertex> farVerts;
    farVerts.reserve(size_t(100000));
    float globalMinY = 1e30f;
    float globalMaxY = -1e30f;
    GBlockMesh scratch;
    std::vector<::tour::TerrainFarVertex> farScratch;
    for (uint32_t gz = 0; gz < blocksPerAxis; ++gz) {
        for (uint32_t gx = 0; gx < blocksPerAxis; ++gx) {
            TerrainBlockInfo& info = blocks[size_t(gz) * size_t(blocksPerAxis) + gx];
            float skirtDepth = kSkirtDepth;
            for (int l = 0; l < 3; ++l) {
                BakeGBlockVerts(hf, masks, gx, gz, kBlockLods[l], skirtDepth, scratch);
                if (l == 0)
                    skirtDepth = scratch.FitLodSkirts();
                info.vertexBase[size_t(l)] = int32_t(verts.size());
                verts.insert(verts.end(), scratch.verts.begin(), scratch.verts.end());
                if (l == 0) {
                    info.min = scratch.bmin;
                    info.max = scratch.bmax;
                    globalMinY = std::min(globalMinY, scratch.bmin.y);
                    globalMaxY = std::max(globalMaxY, scratch.bmax.y);
                }
            }
            BakeFarBlockVerts(hf, masks, gx, gz, farScratch);
            const uint16_t packedDepth = glm::packHalf1x16(skirtDepth);
            for (auto& vertex : farScratch)
                vertex.p[2] = packedDepth;
            info.farVertexBase = int32_t(farVerts.size());
            farVerts.insert(farVerts.end(), farScratch.begin(), farScratch.end());
        }
    }
    vertexCount = uint32_t(verts.size());
    farVertexCount = uint32_t(farVerts.size());
    // Shared far topology, wound from real 16-grid positions.
    std::vector<uint32_t> farIndices;
    BuildBlockIndices(kFarQuads, farIndices);
    farIndexCount = uint32_t(farIndices.size());
    boundsMin = glm::vec3(hf.meta.originX, globalMinY, hf.meta.originZ);
    boundsMax = glm::vec3(
        hf.meta.originX + hf.meta.worldSize, globalMaxY, hf.meta.originZ + hf.meta.worldSize);

    // ---- GPU upload ----------------------------------------------------
    vertexBuffer = ctx.CreateBuffer(
        sizeof(::tour::TerrainVertex) * verts.size(), BufferType_Vertex, "terrain blocks vertices");
    if (vertexBuffer.empty()) {
        smvk::OnResourceExhaustion("terrain/blocks vertices");
        Destroy();
        return false;
    }
    for (int l = 0; l < 3; ++l) {
        indexBuffers[l] = ctx.CreateBuffer(sizeof(uint32_t) * lodIndices[size_t(l)].size(),
                                           BufferType_Index,
                                           "terrain blocks indices");
        if (indexBuffers[l].empty()) {
            smvk::OnResourceExhaustion("terrain/blocks indices");
            Destroy();
            return false;
        }
    }
    farVertexBuffer = ctx.CreateBuffer(sizeof(::tour::TerrainFarVertex) * farVerts.size(),
                                       BufferType_Vertex,
                                       "terrain far vertices");
    if (farVertexBuffer.empty()) {
        smvk::OnResourceExhaustion("terrain/far vertices");
        Destroy();
        return false;
    }
    farIndexBuffer = ctx.CreateBuffer(
        sizeof(uint32_t) * farIndices.size(), BufferType_Index, "terrain far indices");
    if (farIndexBuffer.empty()) {
        smvk::OnResourceExhaustion("terrain/far indices");
        Destroy();
        return false;
    }
    // Height atlas: tilesPerAxis^2 H-tiles merged into ONE atlasRes^2
    // R16_UNORM image. RG16 bits copy verbatim (R=MSB, G=LSB -> uint16 =
    // R*256+G), so the .r sample IS h01 and hardware linear filtering
    // interpolates TRUE heights (packed-channel filtering would corrupt
    // transitions). atlasRes = tilesPerAxis * hRes (4096 for the default
    // 4 x 1024 world, scales for a larger island).
    const uint32_t hRes = hf.meta.hRes;
    const uint32_t atlasRes = tilesPerAxis * hRes;
    this->atlasRes = atlasRes;
    std::vector<uint16_t> atlasPixels;
    atlasPixels.resize(size_t(atlasRes) * size_t(atlasRes));
    const auto copyTiles = [&](const auto& tiles) {
        for (size_t i = 0; i < tiles.size(); ++i) {
            const auto& px = tiles[i];
            if (px.empty())
                continue;
            if (px.size() != size_t(hRes) * hRes * 4)
                return false;
            const size_t tx = i % tilesPerAxis;
            const size_t tz = i / tilesPerAxis;
            for (uint32_t py = 0; py < hRes; ++py) {
                for (uint32_t x = 0; x < hRes; ++x) {
                    const size_t s = (size_t(py) * hRes + x) * 4;
                    atlasPixels[(size_t(tz) * hRes + py) * atlasRes + size_t(tx) * hRes + x] =
                        PackHeightR16(px[s], px[s + 1]);
                }
            }
        }
        return true;
    };
    if (!copyTiles(hf.tiles))
        return false;
    {
        ImageCreateInfo ci;
        ci.type = ImageType::Image2D;
        ci.extent = Extent3D{atlasRes, atlasRes, 1};
        ci.format = Format::R16_UNorm;
        ci.mipLevels = 1;
        ci.name = "terrain/height-atlas";
        heightAtlas = ctx.CreateTexture(ci, atlasPixels.data());
        if (heightAtlas.empty()) {
            smvk::OnResourceExhaustion("terrain/height-atlas");
            Destroy();
            return false;
        }
        atlasSlot = ctx.GetTextureBindlessIndex(heightAtlas);
        shadowHeightSlot = atlasSlot;
        if (!src.occlusionTiles.empty()) {
            if (!copyTiles(src.occlusionTiles)) {
                Destroy();
                return false;
            }
            ci.name = "terrain/shadow-height-atlas";
            shadowHeightAtlas = ctx.CreateTexture(ci, atlasPixels.data());
            if (!shadowHeightAtlas.empty())
                shadowHeightSlot = ctx.GetTextureBindlessIndex(shadowHeightAtlas);
            else
                std::fprintf(stderr, "[terrain] baked mesh shadow heights unavailable\n");
        }
    }
    // Optional cooked mesh+terrain max-Y hierarchy. This is a distinct
    // sampled texture: no hardware mip reductions, each hierarchy level
    // was max-filtered conservatively during pak cooking. Other layouts
    // march the height atlas directly, without empty-space skipping.
    if (atlasRes == 4096 &&
        src.occlusionPyramid.size() == size_t(kOcclusionAtlasWidth) * kOcclusionAtlasHeight * 2) {
        std::vector<uint16_t> maxHeights(size_t(kOcclusionAtlasWidth) * kOcclusionAtlasHeight);
        for (size_t i = 0; i < maxHeights.size(); ++i)
            maxHeights[i] = uint16_t(src.occlusionPyramid[2 * i]) |
                            uint16_t(src.occlusionPyramid[2 * i + 1]) << 8;
        ImageCreateInfo ci;
        ci.type = ImageType::Image2D;
        ci.extent = Extent3D{kOcclusionAtlasWidth, kOcclusionAtlasHeight, 1};
        ci.format = Format::R16_UNorm;
        ci.mipLevels = 1;
        ci.name = "terrain/occlusion/max_pyramid";
        occlusionAtlas = ctx.CreateTexture(ci, maxHeights.data());
        if (!occlusionAtlas.empty())
            occlusionSlot = ctx.GetTextureBindlessIndex(occlusionAtlas);
        else
            std::fprintf(stderr,
                         "[terrain] occlusion max pyramid upload failed;"
                         " falling back to terrain-only shadows\\n");
    }
    ctx.UploadDataToBuffer(vertexBuffer,
                           verts.data(),
                           sizeof(::tour::TerrainVertex) * verts.size(),
                           PipelineStageBit_AllGraphics,
                           AccessFlags::VertexAttributeRead,
                           0,
                           0);
    for (int l = 0; l < 3; ++l) {
        ctx.UploadDataToBuffer(indexBuffers[size_t(l)],
                               lodIndices[size_t(l)].data(),
                               sizeof(uint32_t) * lodIndices[size_t(l)].size(),
                               PipelineStageBit_AllGraphics,
                               AccessFlags::IndexRead,
                               0,
                               0);
    }
    ctx.UploadDataToBuffer(farVertexBuffer,
                           farVerts.data(),
                           sizeof(::tour::TerrainFarVertex) * farVerts.size(),
                           PipelineStageBit_AllGraphics,
                           AccessFlags::VertexAttributeRead,
                           0,
                           0);
    ctx.UploadDataToBuffer(farIndexBuffer,
                           farIndices.data(),
                           sizeof(uint32_t) * farIndices.size(),
                           PipelineStageBit_AllGraphics,
                           AccessFlags::IndexRead,
                           0,
                           0);
    valid = true;

    if (!EnsureShaders(ctx)) {
        std::fprintf(stderr,
                     "[terrain] shader compile failed - the field stays built but "
                     "draws are skipped until the .spv files exist\n");
    }
    std::fprintf(stderr,
                 "[terrain] built: %u blocks x 4 LODs "
                 "(%u near verts, %u far verts, idx %u/%u/%u/%u, atlas slot %u) "
                 "heights [%.1f, %.1f]\n",
                 blocksPerAxis * blocksPerAxis,
                 vertexCount,
                 farVertexCount,
                 indicesPerLod[0],
                 indicesPerLod[1],
                 indicesPerLod[2],
                 farIndexCount,
                 atlasSlot,
                 globalMinY,
                 globalMaxY);
    return true;
}

void TerrainField::Destroy() {
    vertexBuffer = {};
    for (auto& ib : indexBuffers)
        ib = {};
    farVertexBuffer = {};
    farIndexBuffer = {};
    heightAtlas = {};
    shadowHeightAtlas = {};
    shadowHeightSlot = 0xFFFFFFFFu;
    occlusionAtlas = {};
    atlasSlot = 0xFFFFFFFFu;
    occlusionSlot = 0xFFFFFFFFu;
    hfield = TerrainHField{};
    valid = false;
    blocks.clear();
    blocksPerAxis = kDefaultBlocksPerAxis;
    atlasRes = 4096;
    indicesPerLod = {0, 0, 0};
    farIndexCount = 0;
    vertexCount = 0;
    farVertexCount = 0;
    boundsMin = glm::vec3(0.0f);
    boundsMax = glm::vec3(0.0f);
}

namespace {

// Frustum planes from a (post Y-flip, reversed-Z ok) viewProj: the 6
// row-pair planes, Gribb/Hartmann extraction. Planes face INWARD (a point
// inside satisfies dot(p, n) + d >= 0 for all 6).
inline void ExtractFrustumPlanes(const glm::mat4& m, glm::vec4 out[6]) {
    // Rows of m (column-major glm: m[i] is column i; row j = (m[0][j],
    // m[1][j], m[2][j], m[3][j])).
    const glm::vec4 r0(m[0][0], m[1][0], m[2][0], m[3][0]);
    const glm::vec4 r1(m[0][1], m[1][1], m[2][1], m[3][1]);
    const glm::vec4 r2(m[0][2], m[1][2], m[2][2], m[3][2]);
    const glm::vec4 r3(m[0][3], m[1][3], m[2][3], m[3][3]);
    // left, right, bottom, top (w + the respective row); reversed-Z:
    // near/far flip to r3-r2 / r3+r2, which still bound the same volume.
    out[0] = r3 + r0;
    out[1] = r3 - r0;
    out[2] = r3 + r1;
    out[3] = r3 - r1;
    out[4] = r3 - r2;
    out[5] = r3 + r2;
    for (int i = 0; i < 6; ++i) {
        const float l = glm::length(glm::vec3(out[i]));
        if (l > 1e-12f)
            out[i] /= l;
    }
}

// AABB vs 6 inward planes: outside when fully behind any one plane.
inline bool AabbInFrustum(const glm::vec3& mn, const glm::vec3& mx, const glm::vec4 planes[6]) {
    for (int i = 0; i < 6; ++i) {
        const glm::vec3 p(planes[i].x > 0.0f ? mx.x : mn.x,
                          planes[i].y > 0.0f ? mx.y : mn.y,
                          planes[i].z > 0.0f ? mx.z : mn.z);
        if (glm::dot(p, glm::vec3(planes[i])) + planes[i].w < 0.0f)
            return false;
    }
    return true;
}

bool VisibleWaterBlock(const TerrainBlockInfo& b,
                       float level,
                       const glm::vec3& eye,
                       float maxD2,
                       const glm::vec4 planes[6]) {
    if (b.min.y > level)
        return false;
    const glm::vec3 lo(b.min.x, level, b.min.z);
    const glm::vec3 hi(b.max.x, level, b.max.z);
    const glm::vec3 toPlane = glm::clamp(eye, lo, hi) - eye;
    return glm::dot(toPlane, toPlane) <= maxD2 && AabbInFrustum(lo, hi, planes);
}

} // namespace

void TerrainField::SelectBlocks(tour::TerrainGeometry& geometry,
                                const glm::mat4& viewProj,
                                const glm::vec3& eye,
                                bool includeWater,
                                int fixedLod,
                                float maxDistance,
                                uint32_t maxBlocks) const {
    auto& [lodBlocks, wetBlocks] = geometry;
    for (auto& lod : lodBlocks)
        lod.clear();
    wetBlocks.clear();
    glm::vec4 planes[6];
    ExtractFrustumPlanes(viewProj, planes);

    // Cull + LOD split per block. Distance = closest approach from the
    // eye to the block AABB (squared, vs the desc splits).
    const bool water = includeWater && waterLevel;
    const float near2 = desc.lodNearFull * desc.lodNearFull;
    const float mid2 = desc.lodMid * desc.lodMid;
    const float far2 = desc.lodFar * desc.lodFar;
    const float maxD = maxDistance >= 0.0f ? maxDistance : desc.maxDrawDistance;
    const float maxD2 = maxD * maxD;
    uint32_t accepted = 0;
    for (uint32_t bi = 0; bi < blocks.size(); ++bi) {
        const TerrainBlockInfo& b = blocks[bi];
        // A submerged block can be outside the camera frustum while
        // its water surface is visible. Test the plane independently.
        if (water && VisibleWaterBlock(b, *waterLevel, eye, maxD2, planes))
            wetBlocks.push_back(bi);
        if (!AabbInFrustum(b.min, b.max, planes))
            continue;
        const glm::vec3 d = glm::clamp(eye, b.min, b.max) - eye;
        const float d2 = glm::dot(d, d);
        if (d2 > maxD2)
            continue;
        if (accepted >= maxBlocks)
            break;
        const int lod = fixedLod >= 0 && fixedLod <= 3
                            ? fixedLod
                            : (d2 > far2 ? 3 : (d2 > mid2 ? 2 : (d2 > near2 ? 1 : 0)));
        lodBlocks[lod].push_back(bi);
        ++accepted;
    }
}

uint32_t TerrainField::RecordBlocks(CommandBuffer& cmd,
                                    const tour::TerrainGeometry& geometry,
                                    tour::TerrainPass pass,
                                    const tour::IRenderer::PushConstants& push,
                                    const DepthSettings& depth,
                                    const StencilSettings& stencil,
                                    const BlendSettings& blend,
                                    const MSAASettings& msaa,
                                    int hfShadow,
                                    int hfSteps,
                                    ShaderProgram* reflectionNear,
                                    ShaderProgram* reflectionFar,
                                    uint32_t waterReflection) {
    if (!valid || blocks.empty() || vertexBuffer.empty())
        return 0;
    const bool reflection = pass == tour::TerrainPass::Reflection;
    ShaderProgram* nearShader = &program;
    ShaderProgram* farShader = &farProgram;
    switch (pass) {
    case tour::TerrainPass::Main:
        if (!ShadersValid())
            return 0;
        break;
    case tour::TerrainPass::Depth:
        if (!DepthReady())
            return 0;
        nearShader = &depthProgram;
        farShader = &farDepthProgram;
        break;
    case tour::TerrainPass::Gbuffer:
        if (!GbufferReady())
            return 0;
        nearShader = &gbufferProgram;
        farShader = &farGbufferProgram;
        break;
    case tour::TerrainPass::Reflection:
        if (!reflectionNear || !reflectionFar)
            return 0;
        nearShader = reflectionNear;
        farShader = reflectionFar;
        break;
    }

    const auto& [lodBlocks, wetBlocks] = geometry;
    // The damp band uses the same waterline in Main and the G-buffer.
    // Only Main draws the water plane.
    const bool shoreline = waterLevel && waterProgram.shaderCount == 2 && !wetBlocks.empty();
    const bool water = pass == tour::TerrainPass::Main && shoreline;
    if (!geometry.HasGround() && !water)
        return 0;

    // Shared tail words (atlas + world mapping + shadow mode).
    TerrainBlockPush tail{};
    tail.atlasSlot = atlasSlot;
    tail.shadowHeightSlot = shadowHeightSlot;
    tail.occlusionSlot = occlusionSlot;
    tail.originX = hfield.meta.originX;
    tail.originZ = hfield.meta.originZ;
    tail.invWorldSize = 1.0f / hfield.meta.worldSize;
    tail.baseY = hfield.meta.baseY;
    tail.range = hfield.meta.range;
    tail.hfShadow = reflection ? 0 : hfShadow;
    tail.hfSteps = hfSteps;
    tail.ecotopes = ecotopes ? 1u : 0u;
    tail.blockSize = hfield.meta.gBlock;
    tail.blocksPerAxis = blocksPerAxis;
    tail.invAtlasRes = 1.0f / static_cast<float>(atlasRes);
    if (shoreline) {
        tail.waterLevel = *waterLevel;
        tail.waterReflection = waterReflection;
    }

    uint32_t drawn = 0;
    // The scene pc rides every bind: pushed AFTER each pipeline bind so
    // the draws never depend on a prior push in the pass. The terrain
    // tail overlays bytes [192, 256) after it.
    const auto pushPcTail = [&cmd, &push, &tail]() {
        cmd.PushConstants(0, sizeof(tour::IRenderer::PushConstants), &push, ShaderStage::All);
        cmd.PushConstants(kTerrainPushOffset, sizeof(TerrainBlockPush), &tail, ShaderStage::All);
    };
    // Near phases: baked verts, one tail push per LOD (world-uniform).
    cmd.BindVertexBuffer(vertexBuffer, 0, 0);
    for (int l = 0; l < 3; ++l) {
        if (lodBlocks[l].empty() || indexBuffers[l].empty())
            continue;
        cmd.BindIndexBuffer(indexBuffers[l], 0);
        cmd.BindRenderPipeline(
            *nearShader,
            ::tour::TerrainFull,
            depth,
            stencil,
            blend,
            msaa,
            RasterSettings{.cullMode = reflection ? CullMode::Front : CullMode::Back});
        pushPcTail();
        for (uint32_t bi : lodBlocks[l]) {
            cmd.DrawIndexed(indicesPerLod[size_t(l)], 1, 0, blocks[bi].vertexBase[size_t(l)], 0);
            ++drawn;
        }
    }
    // Far phase shares the same shadow mode. Only firstInstance changes.
    if (!lodBlocks[3].empty() && !farVertexBuffer.empty() && !farIndexBuffer.empty() &&
        farShader->shaderCount == 2) {
        cmd.BindVertexBuffer(farVertexBuffer, 0, 0);
        cmd.BindIndexBuffer(farIndexBuffer, 0);
        cmd.BindRenderPipeline(
            *farShader,
            ::tour::TerrainFarGrid,
            depth,
            stencil,
            blend,
            msaa,
            RasterSettings{.cullMode = reflection ? CullMode::Front : CullMode::Back});
        pushPcTail();
        for (uint32_t bi : lodBlocks[3]) {
            cmd.DrawIndexed(farIndexCount, 1, 0, blocks[bi].farVertexBase, bi);
            ++drawn;
        }
    }
    // Reversed-Z depth against the actual selected terrain LOD cuts the
    // shoreline. Write water depth so later opaque draws occlude correctly.
    if (water) {
        cmd.BindRenderPipeline(waterProgram,
                               ::tour::Empty,
                               depth,
                               stencil,
                               blend,
                               msaa,
                               RasterSettings{.cullMode = CullMode::None});
        pushPcTail();
        for (uint32_t bi : wetBlocks)
            cmd.Draw(6, 1, 0, bi);
    }
    return drawn;
}

} // namespace smvk::terrain
