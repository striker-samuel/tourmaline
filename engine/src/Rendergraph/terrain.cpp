// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Profile/profile.h>
#include <Engine/Renderer/Renderer.h>
#include <Engine/Renderer/vertex_layouts.h>
#include <Engine/Rendergraph/terrain.h>
#include <Engine/Rendergraph/terrain_blocks.h>
#include <Engine/Rendergraph/terrain_occlusion.h>
#include <Engine/Rendergraph/terrain_quadtree.h>
#include <Engine/Rendergraph/terrain_relief.h>
#include <Engine/Rendergraph/terrain_surfaces.h>
#include <Engine/Utils/shader_library.h> // the unified shader reader (dev trees + engine-shaders.pak)
#include <Engine/WorldPartition/EcotopeCollections.h>
#include <bit>
#include <condition_variable>
#include <thread>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace tour::terrain_lod {
using namespace ::smvk;

// Mirrored in terrain_patch.hlsli. For a fine patch the address names the
// whole page and first is the top-left sample. Coarse roots use first=0.
struct Patch {
    glm::vec4 region; // world x,z, size, parent morph weight
    uint64_t address;
    uint32_t first;
    uint32_t grid; // stride | step << 8 | edges << 16 | subcell << 20 | refined << 28
    glm::vec4 sphere;
};
static_assert(sizeof(Patch) == 48 && offsetof(Patch, address) == 16 &&
              offsetof(Patch, sphere) == 32);
// Grounding header followed by SurfaceLookup entries. The addresses
// refer to the current flight's immutable draw list and its pinned pages.
struct Grounding {
    uint64_t patches;
    uint32_t width, atlas;
    glm::vec2 origin;
    float blockSize, invWorldSize;
    float baseY, range;
};
static_assert(sizeof(Grounding) == 40 && offsetof(Grounding, baseY) == 32);
struct Detail {
    uint32_t block;
    std::vector<Sample> samples;
    Metrics metrics;
};
struct Slot {
    Holder<BufferHandle> gpu;
    uint32_t block = UINT32_MAX;
    uint32_t flights = 0;
    UploadTicket upload;
    Metrics metrics;
};
// Mutable masks never enter the background page decoder. Each fenced
// flight redirects only edited roots and resident leaves to its own
// samples. An older asynchronous detail upload can then finish safely.
struct EditedPage {
    Holder<BufferHandle> gpu;
    uint32_t block = UINT32_MAX;
    uint64_t revision = 0;
};
struct EditedFlight {
    Holder<BufferHandle> roots;
    std::vector<Patch> patches;
    std::array<EditedPage, PageCount> pages{};
    uint64_t revision = 0;
};
struct Flight {
    std::unique_ptr<EditedFlight> edits;
    Holder<BufferHandle> patches, commands, shoreline;
    LogicalBufferHandle shorelineOutput{};
    LogicalBufferHandle input{}, output{};
    size_t capacity = 0, riverCapacity = 0, lookupBytes = 0;
    std::weak_ptr<tour::TerrainTracks> trackOwner;
    std::unique_ptr<tour::TerrainTracks::Cache> trackCache;
};
struct Runtime {
    std::array<Holder<TextureHandle>, terrain_relief::Count> reliefMaps{};
    std::array<Holder<TextureHandle>, terrain_relief::Count> colorMaps{};
    Holder<TextureHandle> overview;
    uint32_t overviewSlot = UINT32_MAX;
    std::array<uint32_t, terrain_relief::Count> reliefSlots{};
    bool reliefReady = false;
    uint32_t peakSubcells = 0;
    std::array<Slot, PageCount> slots{};
    Flight flights[smvk::limits::MaxFramesInFlight]{};
    Holder<BufferHandle> roots, samples;
    std::vector<Patch> coarse;
    std::vector<int> lookup;
    SurfaceLookup surface;
    uint64_t editSerial = 0;
    std::vector<uint64_t> versions;
    std::vector<Sample> paintScratch;
    uint64_t rootAddress = 0;
    uint32_t waterFirst = 0, waterCells = 0, shoreFirst = 0;
    uint64_t uploads = 0, replacements = 0;
    // The source is independent of the World and of GPU resource lifetimes.
    // In a mapped session this copies page handles and empty tile headers.
    smvk::terrain::TerrainHField heights;
    std::vector<std::vector<uint8_t>> masks;
    smvk::terrain::MaskSet maskSet;
    std::mutex mutex;
    std::condition_variable cv;
    std::vector<uint32_t> todo;
    std::vector<Detail> ready;
    bool busy = false;
    // Declared last so destruction joins the worker before releasing its data.
    std::jthread worker;

    void Fill(uint32_t block,
              unsigned cells,
              Sample* out,
              const smvk::terrain::MaskSet& masksIn) const {
        const auto& meta = heights.meta;
        const unsigned n = maskSet.tilesPerAxis;
        const float spacing = meta.gBlock / float(cells);
        for (unsigned j = 0; j <= cells; ++j) {
            const float z = meta.originZ + float((block / n) * cells + j) * spacing;
            for (unsigned i = 0; i <= cells; ++i) {
                const float x = meta.originX + float((block % n) * cells + i) * spacing;
                const auto c = smvk::terrain::SampleMaskBytes(masksIn, meta, meta.worldSize, x, z);
                *out++ = {smvk::terrain::SampleHeight(heights, x, z),
                          uint32_t(c[0]) | (uint32_t(c[1]) << 8) | (uint32_t(c[2]) << 16) |
                              (uint32_t(c[3]) << 24)};
            }
        }
    }

    // The table is also consumed by spatial water and planar reflections.
    // Unedited entries keep pointing at the immutable original buffer.
    void UpdateRoots(ResourceManager& ctx, Flight& dst, const smvk::terrain::MaskSet& live) {
        rootAddress = ctx.GetBufferDeviceAddress(roots);
        const size_t table = coarse.size() * sizeof(Patch);
        const size_t stride = ((waterCells + 1) * (waterCells + 1) + 1) & ~size_t(1);
        if (!dst.edits) {
            auto next = std::make_unique<EditedFlight>();
            next->roots = ctx.CreateBuffer(table + coarse.size() * stride * sizeof(Sample),
                                           BufferType_Storage,
                                           "terrain painted roots");
            if (next->roots.empty())
                return;
            next->patches = coarse;
            dst.edits = std::move(next);
        }
        auto& e = *dst.edits;
        rootAddress = ctx.GetBufferDeviceAddress(e.roots);
        if (e.revision == editSerial)
            return;
        SMVK_PROFILE_SCOPE("Terrain_UpdateMaskRoots");
        std::array<Sample, (Quads + 1) * (Quads + 1) + 1> data{};
        bool tableChanged = !e.revision;
        for (uint32_t i = 0; i < versions.size(); ++i) {
            if (versions[i] <= e.revision)
                continue;
            const size_t offset = table + i * stride * sizeof(Sample);
            tableChanged |= e.patches[i].address != rootAddress + offset;
            e.patches[i].address = rootAddress + offset;
            Fill(i, waterCells, data.data(), live);
            ctx.UploadDataToBuffer(e.roots,
                                   data.data(),
                                   stride * sizeof(Sample),
                                   PipelineStageBit_AllGraphics | PipelineStageBit_Compute,
                                   AccessFlags::ShaderRead,
                                   0,
                                   offset);
        }
        if (tableChanged)
            ctx.UploadDataToBuffer(e.roots,
                                   e.patches.data(),
                                   table,
                                   PipelineStageBit_AllGraphics,
                                   AccessFlags::ShaderRead);
        e.revision = editSerial;
    }

    uint64_t PageAddress(ResourceManager& ctx,
                         Flight& dst,
                         const Slot& slot,
                         const smvk::terrain::MaskSet& live) {
        if (!dst.edits || !versions[slot.block])
            return ctx.GetBufferDeviceAddress(slot.gpu);
        auto& page = dst.edits->pages[&slot - slots.data()];
        if (page.block != slot.block || page.revision != versions[slot.block]) {
            constexpr size_t bytes = Side * Side * sizeof(Sample);
            if (page.gpu.empty())
                page.gpu = ctx.CreateBuffer(bytes, BufferType_Storage, "terrain painted detail");
            if (page.gpu.empty())
                return 0;
            SMVK_PROFILE_SCOPE("Terrain_UpdateMaskPage");
            // Height metrics and the quadtree remain valid across mask edits.
            paintScratch.resize(Side * Side);
            Fill(slot.block, Side - 1, paintScratch.data(), live);
            ctx.UploadDataToBuffer(page.gpu,
                                   paintScratch.data(),
                                   bytes,
                                   PipelineStageBit_AllGraphics | PipelineStageBit_Compute,
                                   AccessFlags::ShaderRead);
            page.block = slot.block;
            page.revision = versions[slot.block];
        }
        return ctx.GetBufferDeviceAddress(page.gpu);
    }

    void Work(std::stop_token stop) {
        std::stop_callback wake(stop, [this] {
            std::lock_guard lock(mutex);
            cv.notify_one();
        });
        while (!stop.stop_requested()) {
            std::vector<uint32_t> batch;
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return stop.stop_requested() || !todo.empty(); });
                if (stop.stop_requested())
                    return;
                batch.swap(todo);
            }
            std::vector<Detail> built;
            try {
                for (uint32_t block : batch) {
                    if (stop.stop_requested())
                        return;
                    Detail d{};
                    d.block = block;
                    d.samples.resize(Side * Side);
                    Fill(block, Side - 1, d.samples.data(), maskSet);
                    d.metrics = Measure(std::span<const Sample, Side * Side>{d.samples});
                    built.push_back(std::move(d));
                }
            } catch (const std::exception& e) {
                std::fprintf(stderr,
                             "[terrain] detail page failed, retaining coarse coverage: %s\n",
                             e.what());
            }
            std::lock_guard lock(mutex);
            ready.swap(built);
            busy = false;
        }
    }

    // Only the render thread mutates slots. Expire a flight reference when
    // the host hands back that fenced flight, never by assuming a frame age.
    void Update(ResourceManager& ctx, uint32_t flight, std::span<const uint32_t> wanted) {
        auto requested = [&](uint32_t b) {
            return std::find(wanted.begin(), wanted.end(), b) != wanted.end();
        };
        for (auto& slot : slots) {
            slot.flights &= ~(1u << flight);
            if (!slot.upload)
                continue;
            auto status = ctx.PollUpload(slot.upload);
            if (status == UploadStatus::Recorded || status == UploadStatus::Submitted)
                continue;
            slot.upload = {};
            if (status != UploadStatus::Completed)
                slot.block = UINT32_MAX;
        }
        std::vector<Detail> batch;
        {
            std::lock_guard lock(mutex);
            batch.swap(ready);
        }
        for (const auto& page : batch) {
            if (!requested(page.block))
                continue; // camera cut since decode
            auto it = std::find_if(
                slots.begin(), slots.end(), [](auto& s) { return s.block == UINT32_MAX; });
            if (it == slots.end())
                it = std::find_if(slots.begin(), slots.end(), [&](auto& s) {
                    return !s.flights && !s.upload && !requested(s.block);
                });
            if (it == slots.end())
                break;
            constexpr size_t bytes = Side * Side * sizeof(Sample);
            if (it->gpu.empty())
                it->gpu = ctx.CreateBuffer(bytes, BufferType_Storage, "terrain detail");
            if (it->gpu.empty())
                break;
            auto req =
                ctx.RequestBufferUpload(it->gpu,
                                        page.samples.data(),
                                        bytes,
                                        PipelineStageBit_AllGraphics | PipelineStageBit_Compute,
                                        AccessFlags::ShaderRead);
            if (!req.accepted())
                break;
            ++uploads;
            replacements += it->block != UINT32_MAX;
            it->upload = req.ticket;
            it->block = page.block;
            it->metrics = page.metrics;
        }

        std::lock_guard lock(mutex);
        if (busy || !ready.empty())
            return;
        for (uint32_t b : wanted) {
            if (std::none_of(slots.begin(), slots.end(), [&](auto& s) { return s.block == b; })) {
                todo.push_back(b);
                if (todo.size() == 4)
                    break;
            }
        }
        if (!todo.empty()) {
            busy = true;
            cv.notify_one();
        }
    }
};
} // namespace tour::terrain_lod

namespace tour::terrain_lod {
// terrain_shoreline.cs.hlsl. Each triangle can intersect the waterline
// in at most one segment. Keep one bounded output per flight.
constexpr uint32_t ShoreCells = 128;
constexpr size_t ShoreBytes = 32 + 2 * ShoreCells * ShoreCells * sizeof(glm::vec4);
static_assert(ShoreCells % 8 == 0 && ShoreBytes <= 4176u * 69u * sizeof(uint32_t));
struct ShorePush {
    uint64_t output;
    uint32_t firstIndex, cells;
    glm::vec3 eye;
    float level;
    glm::vec2 origin;
    float invWorld, baseY, range;
    uint32_t atlas;
};
static_assert(sizeof(ShorePush) == 56 && offsetof(ShorePush, eye) == 16 &&
              offsetof(ShorePush, origin) == 32 && offsetof(ShorePush, atlas) == 52);
struct ShoreFrame {
    smvk::ShaderProgram* shader;
    ShorePush push;
};
void RecordShoreline(smvk::CommandBuffer& cmd,
                     const smvk::FrameContext& fc,
                     const smvk::PassData& pd) {
    const auto& f = fc.rg->FrameData().Get<ShoreFrame>(pd.frameSlot);
    cmd.BindComputePipeline(*f.shader);
    cmd.PushConstants(0, sizeof(f.push), &f.push, smvk::ShaderStage::Compute);
    cmd.Dispatch(1, 1, 1);
    cmd.EmitComputeMemoryBarrier();
    cmd.PushConstants(
        offsetof(ShorePush, cells), sizeof(ShoreCells), &ShoreCells, smvk::ShaderStage::Compute);
    cmd.Dispatch(ShoreCells / 8, ShoreCells / 8, 1);
}

struct CullPush {
    glm::mat4 vp;
    glm::vec3 eye;
    uint32_t info;
    uint64_t patches, hiz, output;
    uint32_t count, indexCount;
};
static_assert(sizeof(CullPush) == 112 && offsetof(CullPush, info) == 76 &&
              offsetof(CullPush, output) == 96);
struct CullFrame {
    smvk::ShaderProgram* shader;
    CullPush push;
};
void RecordCull(smvk::CommandBuffer& cmd, const smvk::FrameContext& fc, const smvk::PassData& pd) {
    const auto& f = fc.rg->FrameData().Get<CullFrame>(pd.frameSlot);
    cmd.BindComputePipeline(*f.shader);
    cmd.PushConstants(0, sizeof(f.push), &f.push, smvk::ShaderStage::Compute);
    cmd.Dispatch((f.push.count + 63u) / 64u, 1, 1);
}
} // namespace tour::terrain_lod

namespace smvk::terrain {

static constexpr const char* kGrassVs = "content/shaders/terrain_grass.vert.hlsl.spv";
static constexpr const char* kTerrainCull = "content/shaders/terrain_cull.cs.hlsl.spv";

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
    try {
        if (cullModule.empty())
            cullModule = ctx.CreateShaderModule(tour::Read(kTerrainCull), "terrainCull");
        if (!cullModule.empty()) {
            Shader cs{.module = cullModule, .entryPoint = "mainCS", .stage = ShaderStage::Compute};
            cullProgram = {.shaders = {cs}, .shaderCount = 1};
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[terrain] occlusion unavailable: %s\n", e.what());
    }
    if (ecotopes && grass && grassVs.empty()) {
        try {
            grassVs = ctx.CreateShaderModule(tour::Read(kGrassVs), "terrainGrass");
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[terrain] grass unavailable: %s\n", e.what());
        }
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

static constexpr const char* kShoreCs = "content/shaders/terrain_shoreline.cs.hlsl.spv";
static constexpr const char* kWaterVs = "content/shaders/terrain_water.vert.hlsl.spv";
static constexpr const char* kWaterPs = "content/shaders/terrain_water.frag.hlsl.spv";

bool TerrainField::EnsureWaterShaders(ResourceManager& ctx) {
    try {
        if (shorelineModule.empty())
            shorelineModule = ctx.CreateShaderModule(tour::Read(kShoreCs), "terrainShoreline");
        if (waterVsModule.empty())
            waterVsModule = ctx.CreateShaderModule(tour::Read(kWaterVs), "terrainWaterVert");
        if (waterPsModule.empty())
            waterPsModule = ctx.CreateShaderModule(tour::Read(kWaterPs), "terrainWaterFrag");
    } catch (...) {
        return false;
    }
    if (waterVsModule.empty() || waterPsModule.empty() || shorelineModule.empty())
        return false;
    Shader cs{.module = shorelineModule, .entryPoint = "mainCS", .stage = ShaderStage::Compute};
    shorelineProgram = {.shaders = {cs}, .shaderCount = 1};
    Shader vs{.module = waterVsModule, .entryPoint = "mainVS", .stage = ShaderStage::Vertex};
    Shader ps{.module = waterPsModule, .entryPoint = "mainPS", .stage = ShaderStage::Fragment};
    waterProgram = {.shaders = {vs, ps}, .shaderCount = 2};
    return true;
}

void TerrainField::DestroyShaders() {
    grassVs = {};
    cullModule = {};
    cullProgram = ShaderProgram();
    waterProgram = smvk::ShaderProgram();
    shorelineProgram = smvk::ShaderProgram();
    shorelineModule = {};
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
    if (ecotopes && grass)
        any |= SwapShaderModule(ctx, kGrassVs, "terrainGrass", grassVs, retired);
    any |= SwapShaderModule(ctx, kTerrainCull, "terrainCull", cullModule, retired);
    any |= SwapShaderModule(ctx, kTerrainVsPath, "terrainVert", vsModule, retired);
    any |= SwapShaderModule(ctx, kTerrainPsPath, "terrainFrag", psModule, retired);
    any |= SwapShaderModule(ctx, kTerrainFarVsPath, "terrainFarVert", farVsModule, retired);
    any |= SwapShaderModule(ctx, kTerrainDepthPs, "terrainDepth", depthPsModule, retired);
    any |= SwapShaderModule(ctx, kTerrainGbufferPs, "terrainGbuffer", gbufferPsModule, retired);
    if (waterProgram.shaderCount == 2) {
        bool changed = SwapShaderModule(ctx, kWaterVs, "terrainWaterVert", waterVsModule, retired);
        changed |= SwapShaderModule(ctx, kWaterPs, "terrainWaterFrag", waterPsModule, retired);
        changed |= SwapShaderModule(ctx, kShoreCs, "terrainShoreline", shorelineModule, retired);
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
    if (src.shadowPages && !src.shadowPages->Matches(hf.tiles.size(), hf.meta.HeightBytes()))
        return false;
    const auto maskBytes = hf.meta.resolution.MaskBytes(kMaskTileRes);
    if (src.maskPages && !src.maskPages->Matches(src.masks.size(), maskBytes))
        return false;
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
        (!src.maskPages &&
         !std::all_of(
             src.masks.begin(),
             src.masks.end(),
             [maskBytes](const auto& tile) { return tile.size() == maskBytes; }))) {
        std::fprintf(stderr, "[terrain] no valid terrain source (empty or broken harvest)\n");
        return false;
    }

    Destroy();
    desc = d;
    basalt = src.basalt;
    hfield = hf; // retained for queries (collision / T3 CPU)
    this->blocksPerAxis = blocksPerAxis;
    blocks.resize(size_t(blocksPerAxis) * size_t(blocksPerAxis));
    perimeterHigh = -std::numeric_limits<float>::infinity();

    namespace lod = tour::terrain_lod;
    detail = std::make_shared<lod::Runtime>();
    auto& rt = *detail;
    rt.heights = hf;
    rt.masks = src.masks;
    rt.maskSet = {&rt.masks, blocksPerAxis, kMaskTileRes, src.maskPages};
    rt.lookup.resize(blocks.size(), -1);
    // Keep a small root page for every block. Above 64x64 blocks reduce
    // resident mask resolution only, using atlas displacement at draw time.
    unsigned cells = lod::Quads;
    while (cells * blocksPerAxis > 1024)
        cells /= 2;
    const unsigned row = cells + 1;
    const unsigned stride = (row * row + 1) & ~1u;
    std::vector<lod::Sample> samples(blocks.size() * stride);
    std::vector<uint32_t> indices;
    BuildBlockIndices(lod::Quads, indices);
    // Spatial water shares the resident root samples and index buffer.
    // The usual 16x16 root needs only the skirt-free prefix of the ground IB.
    rt.waterCells = cells;
    if (cells != lod::Quads) {
        rt.waterFirst = uint32_t(indices.size());
        std::vector<uint32_t> reduced;
        BuildBlockIndices(cells, reduced);
        indices.insert(indices.end(), reduced.begin(), reduced.begin() + 6 * cells * cells);
    }
    rt.shoreFirst = uint32_t(indices.size());
    indices.insert(indices.end(), {0, 1, 2, 2, 1, 3});
    indexBuffer = ctx.CreateBuffer(
        indices.size() * sizeof(uint32_t), BufferType_Index, "terrain patch indices");
    rt.samples = ctx.CreateBuffer(
        samples.size() * sizeof(lod::Sample), BufferType_Storage, "terrain coarse samples");
    rt.roots = ctx.CreateBuffer(
        blocks.size() * sizeof(lod::Patch), BufferType_Storage, "terrain coarse roots");
    if (indexBuffer.empty() || rt.samples.empty() || rt.roots.empty()) {
        smvk::OnResourceExhaustion("terrain/patches");
        Destroy();
        return false;
    }
    const uint64_t address = ctx.GetBufferDeviceAddress(rt.samples);
    float globalMinY = 1e30f;
    float globalMaxY = -1e30f;
    const auto& meta = hf.meta;
    const float pitch = meta.hTileSize / float(meta.hRes);
    const int halo =
        1 + int(std::ceil(float(meta.hRes) / std::min(meta.hRes, 4096u / tilesPerAxis)));
    for (uint32_t i = 0; i < blocks.size(); ++i) {
        auto& info = blocks[i];
        const uint32_t gx = i % blocksPerAxis, gz = i / blocksPerAxis;
        const float x = meta.originX + gx * meta.gBlock, z = meta.originZ + gz * meta.gBlock;
        rt.Fill(i, cells, samples.data() + size_t(i) * stride, rt.maskSet);
        // Include the bilinear footprint. No streamed peak can escape the
        // root AABB even while its detail page is absent.
        float lo = 1e30f, hi = -1e30f;
        const float texels = meta.gBlock / pitch;
        for (int tz = int(std::floor(gz * texels)) - halo;
             tz <= int(std::ceil((gz + 1) * texels)) + halo;
             ++tz)
            for (int tx = int(std::floor(gx * texels)) - halo;
                 tx <= int(std::ceil((gx + 1) * texels)) + halo;
                 ++tx) {
                const float y = meta.baseY + GlobalH01At(hf, tx, tz) * meta.range;
                lo = std::min(lo, y);
                hi = std::max(hi, y);
            }
        info.min = {x, lo - kSkirtDepth, z};
        info.max = {x + meta.gBlock, hi, z + meta.gBlock};
        globalMinY = std::min(globalMinY, info.min.y);
        globalMaxY = std::max(globalMaxY, info.max.y);
        if (!gx || !gz || gx + 1 == blocksPerAxis || gz + 1 == blocksPerAxis)
            perimeterHigh = std::max(perimeterHigh, hi);
        rt.coarse.push_back(
            {{x, z, meta.gBlock, 0},
             address + sizeof(lod::Sample) * stride * i,
             0,
             row,
             glm::vec4((info.max + info.min) * 0.5f, glm::length(info.max - info.min) * 0.5f)});
    }
    boundsMin = {meta.originX, globalMinY, meta.originZ};
    boundsMax = {meta.originX + meta.worldSize, globalMaxY, meta.originZ + meta.worldSize};

    // Height atlas: tilesPerAxis^2 H-tiles merged into ONE atlasRes^2
    // R16_UNORM image. ReadHeight handles native R16 and legacy RG
    // packing so the .r sample is h01 and hardware linear filtering
    // interpolates TRUE heights (packed-channel filtering would corrupt
    // transitions). Cap each resident atlas at 32 MiB. Larger islands
    // retain full precision in the paged samples. Conservative maxima in
    // the shadow atlas keep narrow baked occluders at reduced resolution.
    const uint32_t hRes = hf.meta.hRes;
    const uint32_t tileRes = std::min(hRes, 4096u / tilesPerAxis);
    const uint32_t atlasRes = tilesPerAxis * tileRes;
    this->atlasRes = atlasRes;
    std::vector<uint16_t> atlasPixels;
    atlasPixels.resize(size_t(atlasRes) * size_t(atlasRes));
    const auto copyTiles = [&](const auto& tiles, const auto& pages, bool shadow) {
        for (size_t i = 0; i < hf.tiles.size(); ++i) {
            const auto lease = pages ? pages->Read(i) : tour::TerrainTileCache::Lease{};
            const auto& px = lease ? *lease : tiles[i];
            if (px.empty())
                continue;
            if (px.size() != hf.meta.HeightBytes())
                return false;
            const size_t tx = i % tilesPerAxis;
            const size_t tz = i / tilesPerAxis;
            for (uint32_t py = 0; py < tileRes; ++py) {
                for (uint32_t x = 0; x < tileRes; ++x) {
                    auto sample = [&](uint32_t ix, uint32_t iz) {
                        return hf.meta.ReadHeight(px.data(), size_t(iz) * hRes + ix);
                    };
                    uint16_t y = sample((2 * x + 1) * hRes / (2 * tileRes),
                                        (2 * py + 1) * hRes / (2 * tileRes));
                    if (shadow && tileRes != hRes) {
                        for (unsigned j = py * hRes / tileRes; j < (py + 1) * hRes / tileRes; ++j)
                            for (unsigned k = x * hRes / tileRes; k < (x + 1) * hRes / tileRes; ++k)
                                y = std::max(y, sample(k, j));
                    }
                    atlasPixels[(tz * tileRes + py) * atlasRes + tx * tileRes + x] = y;
                }
            }
        }
        return true;
    };
    if (!copyTiles(hf.tiles, hf.pages, false))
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
        if (src.shadowPages || !src.occlusionTiles.empty()) {
            if (!copyTiles(src.occlusionTiles, src.shadowPages, true)) {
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
    if (tileRes == hRes && atlasRes == 4096 &&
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
    // Root and page samples are also read by the placement cull kernels
    // through the selected patch addresses, including live paint uploads.
    ctx.UploadDataToBuffer(rt.samples,
                           samples.data(),
                           samples.size() * sizeof(lod::Sample),
                           PipelineStageBit_AllGraphics | PipelineStageBit_Compute,
                           AccessFlags::ShaderRead);
    ctx.UploadDataToBuffer(rt.roots,
                           rt.coarse.data(),
                           rt.coarse.size() * sizeof(lod::Patch),
                           PipelineStageBit_AllGraphics,
                           AccessFlags::ShaderRead);
    rt.rootAddress = ctx.GetBufferDeviceAddress(rt.roots);
    ctx.UploadDataToBuffer(indexBuffer,
                           indices.data(),
                           indices.size() * sizeof(uint32_t),
                           PipelineStageBit_AllGraphics,
                           AccessFlags::IndexRead);
    if (!src.surfaceMaps.empty()) {
        namespace ts = tour::terrain_surfaces;
        static_assert(ts::Layers == tour::terrain_relief::Count);
        if (!ts::Valid(src.surfaceMaps))
            return false;
        const auto* cursor = src.surfaceMaps.data() + ts::Magic.size();
        auto upload = [&](unsigned size, Format fmt, const char* name, auto& texture) {
            ImageCreateInfo info;
            info.type = ImageType::Image2D;
            info.extent = Extent3D{size, size, 1};
            info.format = fmt;
            info.mipLevels = std::bit_width(size);
            info.name = name;
            texture = ctx.CreateTexture(info, cursor);
            cursor += ts::ImageBytes(size);
            return texture.empty() ? UINT32_MAX : ctx.GetTextureBindlessIndex(texture);
        };
        rt.overviewSlot = upload(ts::Overview, Format::RGBA8_SRGB, "terrain overview", rt.overview);
        if (rt.overviewSlot == UINT32_MAX)
            return false;
        for (unsigned i = 0; i < ts::Layers; ++i) {
            auto color = upload(ts::Tile, Format::RGBA8_SRGB, "terrain color", rt.colorMaps[i]);
            auto detail = upload(ts::Tile, Format::RGBA8_UNorm, "terrain relief", rt.reliefMaps[i]);
            // One pair of bindless indices per layer fits the existing push block.
            if (color > UINT16_MAX || detail > UINT16_MAX)
                return false;
            rt.reliefSlots[i] = detail | (color << 16);
        }
        rt.reliefReady = true;
        std::fprintf(stderr, "[terrain] authored overview and four material layers loaded\n");
    } else if (reliefMode) {
        namespace tr = tour::terrain_relief;
        ImageCreateInfo ci;
        ci.type = ImageType::Image2D;
        ci.extent = Extent3D{tr::Size, tr::Size, 1};
        ci.format = Format::RGBA8_UNorm;
        ci.mipLevels = tr::Levels;
        for (unsigned i = 0; i < tr::Count; ++i) {
            ci.name = tr::Names[i];
            const auto pixels = tr::Bake(tr::Material(i));
            rt.reliefMaps[i] = ctx.CreateTexture(ci, pixels.data());
            if (rt.reliefMaps[i].empty()) {
                std::fprintf(stderr, "[terrain] material upload failed, disabling relief\n");
                break;
            }
            rt.reliefSlots[i] = ctx.GetTextureBindlessIndex(rt.reliefMaps[i]);
            rt.reliefReady = i + 1 == tr::Count;
        }
    }
    rt.worker = std::jthread([ptr = &rt](std::stop_token stop) { ptr->Work(stop); });
    valid = true;

    if (!EnsureShaders(ctx)) {
        std::fprintf(stderr,
                     "[terrain] shader compile failed - the field stays built but "
                     "draws are skipped until the .spv files exist\n");
    }
    std::fprintf(stderr,
                 "[terrain] built: %u roots, %zu coarse bytes, %u detail slots, atlas %u, heights "
                 "[%.1f, %.1f]\n",
                 blocksPerAxis * blocksPerAxis,
                 samples.size() * sizeof(lod::Sample),
                 lod::PageCount,
                 atlasRes,
                 globalMinY,
                 globalMaxY);
    return true;
}

void TerrainField::Destroy() {
    if (detail && valid)
        std::fprintf(stderr,
                     "[terrain] detail uploads %llu, replacements %llu, peak refined patches %u\n",
                     static_cast<unsigned long long>(detail->uploads),
                     static_cast<unsigned long long>(detail->replacements),
                     detail->peakSubcells);
    detail.reset();
    indexBuffer = {};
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
    // Vulkan clip depth is 0 <= z <= w. Reversed Z puts the far
    // plane at z = 0 (r2), including for orthographic views.
    out[0] = r3 + r0;
    out[1] = r3 - r0;
    out[2] = r3 + r1;
    out[3] = r3 - r1;
    out[4] = r3 - r2;
    out[5] = r2;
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

// Each batch contributes a prefix of a repeatable point sequence on a
// single terrain quad. The vertex shader reconstructs the exact triangle.
// No persistent per-blade buffer or CPU copy of the detailed heights.
struct GrassBatch {
    uint32_t patch, cell, first, seed;
};
static_assert(sizeof(GrassBatch) == 16);
constexpr size_t GrassCapacity = 1024;
constexpr size_t SurfaceBytes =
    sizeof(tour::SurfaceLayer) *
        (tour::ProceduralSurfaces::MaxMeshes + tour::ProceduralSurfaces::MaxFoam) +
    tour::ProceduralSurfaces::MaxMeshes * tour::SurfaceMesh::MaxVertices *
        sizeof(tour::SurfaceMesh::Vertex);

// Maps without a surface asset retain their original tuft.
const tour::ProceduralSurfaces& DefaultSurfaces() {
    static const auto defaults = [] {
        tour::ProceduralSurfaces result;
        result.meshes[0].layer.shape = {1, 1, 1, 930};
        result.meshCount = 1;
        return result;
    }();
    return defaults;
}
void AppendGrass(std::vector<GrassBatch>& out,
                 uint32_t patch,
                 const glm::vec3& lo,
                 const glm::vec3& hi,
                 const glm::vec3& eye,
                 const glm::vec4 planes[6]) {
    const glm::vec3 delta = glm::clamp(eye, lo, hi) - eye;
    constexpr float radius = 44.0f;
    if (glm::dot(delta, delta) > radius * radius || lo.y >= 930.f)
        return;
    const float step = (hi.x - lo.x) / tour::terrain_lod::Quads;
    const float dy = delta.y * delta.y;
    for (unsigned z = 0; z < 16; ++z)
        for (unsigned x = 0; x < 16; ++x) {
            const glm::vec3 a(lo.x + step * x, lo.y, lo.z + step * z);
            const glm::vec3 b(a.x + step, hi.y + 1.f, a.z + step);
            const float dx = std::clamp(eye.x, a.x, b.x) - eye.x;
            const float dz = std::clamp(eye.z, a.z, b.z) - eye.z;
            const float d2 = dx * dx + dz * dz + dy;
            if (d2 >= radius * radius ||
                !AabbInFrustum(a - glm::vec3(.75f), b + glm::vec3(.75f), planes))
                continue;
            // The nearest cells get ~28 tufts/m². Reduce density across
            // distance while preserving the original prefix of stable seeds.
            const float density = 28.f / (1.f + d2 / 55.f);
            const uint32_t batches =
                uint32_t(std::clamp(std::ceil(step * step * density / 64.f), 1.f, 64.f));
            const uint32_t seed = std::bit_cast<uint32_t>(a.x) * 0x9e3779b9u ^
                                  std::bit_cast<uint32_t>(a.z) * 0x85ebca6bu;
            for (uint32_t i = 0; i < batches && out.size() < GrassCapacity; ++i)
                out.push_back({patch, z * 16 + x, i * 64, seed});
        }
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
    auto& lodBlocks = geometry.lodBlocks;
    auto& wetBlocks = geometry.wetBlocks;
    geometry.count = 0;
    geometry.address = 0;
    geometry.surfaceLookup = 0;
    geometry.ocean = false;
    geometry.shorelineOutput = {};
    geometry.shorelineDraw = {};
    geometry.shorelineAddress = 0;
    geometry.windAddress = geometry.trackAddress = 0;
    geometry.meshCount = geometry.foamCount = 0;
    geometry.mainLoadsTerrainDepth = false;
    geometry.riverAddress = 0;
    geometry.riverCount = 0;
    geometry.grassAddress = 0;
    geometry.trackAddress = 0;
    geometry.screenVisibility = UINT32_MAX;
    geometry.grassCount = 0;
    geometry.drawAddress = 0;
    geometry.input = {};
    geometry.output = {};
    geometry.draws = {};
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
        const glm::vec3 pad(0, reliefMode >= 3 ? tour::terrain_lod::ReliefBound : 0.f, 0);
        if (!AabbInFrustum(b.min - pad, b.max + pad, planes))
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

void TerrainField::ReleasePatchBindings(RenderGraph& graph) {
    if (!detail)
        return;
    for (auto& f : detail->flights) {
        if (!f.input.empty())
            graph.FreeBuffer(f.input);
        if (!f.output.empty())
            graph.FreeBuffer(f.output);
        if (!f.shorelineOutput.empty())
            graph.FreeBuffer(f.shorelineOutput);
        f.shorelineOutput = {};
        f.input = {};
        f.output = {};
    }
}

void TerrainField::CullPatches(ResourceManager& ctx,
                               RenderGraph& graph,
                               tour::TerrainGeometry& geometry,
                               uint32_t flight,
                               LogicalBufferHandle hiz,
                               uint64_t address,
                               uint32_t info,
                               const glm::mat4& vp,
                               const glm::vec3& eye) {
    namespace lod = tour::terrain_lod;
    if (!detail || !info || !address || hiz.empty() || !geometry.count || !geometry.address ||
        geometry.input.empty() || cullProgram.shaderCount != 1 ||
        flight >= smvk::limits::MaxFramesInFlight)
        return;
    auto& dst = detail->flights[flight];
    if (dst.commands.empty()) {
        const size_t groups = (dst.capacity + 63) / 64;
        dst.commands = ctx.CreateBuffer(
            sizeof(uint32_t) * groups * (5 + 64), BufferType_Indirect, "terrain visible patches");
        if (dst.commands.empty())
            return;
        dst.output = graph.AddExternalBuffer(dst.commands, "terrain indirect and remap");
    }
    const auto output = ctx.GetBufferDeviceAddress(dst.commands);
    if (!output || dst.output.empty())
        return;
    geometry.draws = dst.commands;
    geometry.output = dst.output;
    geometry.drawAddress = output;
    auto& pass = graph.AddComputePass("TerrainPatchCull");
    BufferSyncRequest read{};
    read.barrierMasks.stageMask = PipelineStageBit_Compute;
    read.barrierMasks.accessMask = AccessFlags::ShaderRead;
    pass.AddBufferHint(hiz, read);
    pass.AddBufferHint(dst.input, read);
    BufferSyncRequest write = read;
    write.barrierMasks.accessMask = AccessFlags::ShaderWrite;
    pass.AddBufferHint(dst.output, write);
    auto& frame = graph.PassFrameData<lod::CullFrame>(pass);
    frame = {&cullProgram,
             {vp, eye, info, geometry.address, address, output, geometry.count, lod::PatchIndices}};
    pass.SetRecordFn(&lod::RecordCull);
}

void TerrainField::MarkMaskTiles(std::span<const uint32_t> tiles) {
    if (!detail || tiles.empty() || detail->maskSet.pages)
        return;
    auto& rt = *detail;
    rt.versions.resize(rt.coarse.size());
    const auto revision = ++rt.editSerial;
    for (auto tile : tiles)
        tour::terrain_lod::MarkMaskEdit(rt.versions, blocksPerAxis, tile, revision);
}

void TerrainField::PreparePatches(ResourceManager& ctx,
                                  const tour::TerrainSource& source,
                                  RenderGraph& graph,
                                  tour::TerrainGeometry& geometry,
                                  const glm::mat4& vp,
                                  const glm::vec3& eye,
                                  uint32_t height,
                                  uint32_t flight,
                                  const glm::mat4* warm,
                                  const tour::WaterSettings& water) {
    geometry.ocean =
        waterLevel && (water.plane == tour::WaterPlane::Ocean ||
                       (water.plane == tour::WaterPlane::Auto && perimeterHigh < *waterLevel));
    namespace lod = tour::terrain_lod;
    if (!detail || flight >= smvk::limits::MaxFramesInFlight)
        return;
    auto& rt = *detail;
    const auto& layers = surfaces ? *surfaces : DefaultSurfaces();
    if (!layers.Valid())
        throw std::runtime_error("invalid terrain procedural layers");
    if ((layers.foamCount || waveSpray) && geometry.ocean &&
        std::abs(eye.y - *waterLevel) < (.5f * lod::ShoreCells - 2.f) * 8.f &&
        shorelineProgram.shaderCount == 1 && waterProgram.shaderCount == 2) {
        auto& dst = rt.flights[flight];
        if (dst.shoreline.empty())
            dst.shoreline =
                ctx.CreateBuffer(lod::ShoreBytes, BufferType_Indirect, "shoreline ribbons");
        if (!dst.shoreline.empty() && dst.shorelineOutput.empty())
            dst.shorelineOutput = graph.AddExternalBuffer(dst.shoreline, "shoreline ribbons");
        if (!dst.shorelineOutput.empty()) {
            geometry.shorelineOutput = dst.shorelineOutput;
            geometry.shorelineDraw = dst.shoreline;
            geometry.shorelineAddress = ctx.GetBufferDeviceAddress(dst.shoreline);
            auto& pass = graph.AddComputePass("TerrainShoreline");
            BufferSyncRequest write{};
            write.barrierMasks.stageMask = PipelineStageBit_Compute;
            write.barrierMasks.accessMask = AccessFlags::ShaderRead | AccessFlags::ShaderWrite;
            pass.AddBufferHint(dst.shorelineOutput, write);
            const auto& meta = hfield.meta;
            auto& frame = graph.PassFrameData<lod::ShoreFrame>(pass);
            frame = {&shorelineProgram,
                     {geometry.shorelineAddress,
                      rt.shoreFirst,
                      0,
                      eye,
                      *waterLevel,
                      {meta.originX, meta.originZ},
                      1.f / meta.worldSize,
                      meta.baseY,
                      meta.range,
                      atlasSlot}};
            pass.SetRecordFn(&lod::RecordShoreline);
        }
    }
    using Candidate = std::pair<float, uint32_t>;
    std::vector<Candidate> candidates;
    for (unsigned l = 0; l < 3; ++l) {
        for (uint32_t bi : geometry.lodBlocks[l]) {
            const auto& b = blocks[bi];
            const auto d = glm::clamp(eye, b.min, b.max) - eye;
            candidates.emplace_back(glm::dot(d, d), bi);
        }
    }
    std::sort(candidates.begin(), candidates.end());
    std::vector<uint32_t> wanted;
    for (auto [distance, bi] : candidates) {
        if (wanted.size() >= lod::PageCount)
            break;
        wanted.push_back(bi);
    }
    // A cinematic warm view can fill unused slots. Live demand always wins.
    if (warm && wanted.size() < lod::PageCount) {
        glm::vec4 planes[6];
        ExtractFrustumPlanes(*warm, planes);
        candidates.clear();
        for (uint32_t i = 0; i < blocks.size(); ++i) {
            const auto& b = blocks[i];
            if (AabbInFrustum(b.min, b.max, planes)) {
                const float w = (*warm * glm::vec4((b.max + b.min) * 0.5f, 1)).w;
                candidates.emplace_back(w, i);
            }
        }
        std::sort(candidates.begin(), candidates.end());
        for (auto [distance, bi] : candidates) {
            if (wanted.size() >= lod::PageCount)
                break;
            if (std::find(wanted.begin(), wanted.end(), bi) == wanted.end())
                wanted.push_back(bi);
        }
    }
    rt.Update(ctx, flight, wanted);
    auto& dst = rt.flights[flight];
    const MaskSet live{&source.masks, blocksPerAxis, kMaskTileRes, {}};
    if (rt.editSerial)
        rt.UpdateRoots(ctx, dst, live);
    const auto& coarse = dst.edits ? dst.edits->patches : rt.coarse;
    const float focal = height * 0.5f * glm::length(glm::vec3(vp[0][1], vp[1][1], vp[2][1]));
    const float unit = hfield.meta.gBlock / lod::Cells;
    const float radius = reliefMode >= 3 && rt.reliefReady ? lod::RefinementRadius(unit) : 0.f;
    glm::vec4 planes[6];
    ExtractFrustumPlanes(vp, planes);
    std::vector<lod::Tree> trees;
    std::vector<lod::Slot*> resident;
    std::vector<lod::Patch> patches;
    const bool canopy = source.ecotopeCollections && !source.ecotopeCollections->canopy.empty();
    auto& surface = rt.surface;
    if (canopy)
        surface.Reset(blocks.size());
    const size_t lookupBytes =
        canopy ? sizeof(lod::Grounding) +
                     sizeof(uint32_t) * lod::SurfaceLookup::Capacity(blocks.size())
               : 0;
    std::vector<GrassBatch> grassBatches;
    uint32_t subcells = 0;
    std::fill(rt.lookup.begin(), rt.lookup.end(), radius > 0.f ? lod::Forest::Culled : -1);
    for (const auto& group : geometry.lodBlocks) {
        for (uint32_t bi : group) {
            auto it = std::find_if(rt.slots.begin(), rt.slots.end(), [&](auto& s) {
                return s.block == bi && !s.upload;
            });
            // Stop pinning an old page as soon as its root leaves the
            // working set, even if it is still visible in the distance.
            if (it == rt.slots.end() ||
                std::find(wanted.begin(), wanted.end(), bi) == wanted.end()) {
                rt.lookup[bi] = -1;
                if (canopy)
                    surface.entries[bi] = uint32_t(patches.size());
                patches.push_back(coarse[bi]);
                continue;
            }
            const auto& b = blocks[bi];
            rt.lookup[bi] = int(trees.size());
            resident.push_back(&*it);
            auto& t = trees.emplace_back();
            t.block = bi;
            t.Select([&](unsigned x, unsigned z, unsigned span) {
                const auto& node = it->metrics[lod::Index(x, z, span)];
                const glm::vec3 lo(b.min.x + x * unit, node.lo, b.min.z + z * unit);
                const glm::vec3 hi(lo.x + span * unit, node.hi, lo.z + span * unit);
                const float distance = std::max(1.0f, glm::length(glm::clamp(eye, lo, hi) - eye));
                // A modest minimum protects mask and shoreline detail on
                // flatter ground. Cap tessellation beyond useful texel pitch.
                const float step = unit * span / lod::Quads;
                const float pitch = hfield.meta.hTileSize / hfield.meta.hRes;
                const float error = std::max(std::min(node.error, step * 0.16f), step * 0.025f);
                const float pixels = step <= pitch ? 0.f : focal * error / distance;
                // Keep the finest parent stable before local relief fades in.
                // This feeds the usual morph and 2:1 balancing, even on flat ground.
                const auto offset = glm::clamp(eye, lo, hi) - eye;
                const float horizontal = glm::length(glm::vec2(offset.x, offset.z));
                return std::max(pixels,
                                lod::RefinementPixels(unit, span, radius, distance, horizontal));
            });
        }
    }
    lod::Forest forest{blocksPerAxis, trees, rt.lookup};
    forest.Balance();
    for (auto& t : trees) {
        auto& slot = *resident[rt.lookup[t.block]];
        auto address = rt.PageAddress(ctx, dst, slot, live);
        if (!address) {
            if (canopy)
                surface.entries[t.block] = uint32_t(patches.size());
            patches.push_back(coarse[t.block]);
            continue;
        }
        slot.flights |= 1u << flight;
        const auto& b = blocks[t.block];
        t.Leaves([&](unsigned x, unsigned z, unsigned span) {
            unsigned index = lod::Index(x, z, span);
            const auto& node = slot.metrics[index];
            const float size = unit * span;
            const bool atlasEdge =
                blocksPerAxis > 64 &&
                (x == 0 || z == 0 || x + span == lod::Cells || z + span == lod::Cells);
            const float pad = radius > 0.f && span == 1 ? lod::ReliefBound : 0.f;
            const glm::vec3 lo(b.min.x + x * unit,
                               (atlasEdge ? b.min.y : node.lo - kSkirtDepth) - pad,
                               b.min.z + z * unit);
            const glm::vec3 hi(lo.x + size, (atlasEdge ? b.max.y : node.hi) + pad, lo.z + size);
            if (!AabbInFrustum(lo, hi, planes))
                return;
            const unsigned edges = forest.Edges(t, x, z, span);
            const lod::Patch leaf{{lo.x, lo.z, size, t.morph[index]},
                                  address,
                                  (z * lod::Side + x) * lod::Quads,
                                  lod::Side | (span << 8) | (edges << 16),
                                  glm::vec4((lo + hi) * 0.5f, glm::length(hi - lo) * 0.5f)};
            const auto first = uint32_t(patches.size());
            const glm::vec3 delta = glm::clamp(eye, lo, hi) - eye;
            if (span == 1 && glm::dot(delta, delta) < radius * radius) {
                const float step = size / lod::Quads;
                for (unsigned j = 0; j < lod::Quads; ++j) {
                    for (unsigned i = 0; i < lod::Quads; ++i) {
                        // A collapsed odd boundary vertex can move one cell.
                        const float apron = edges ? step : 0.f;
                        const glm::vec3 a(lo.x + i * step - apron, lo.y, lo.z + j * step - apron);
                        const glm::vec3 bnd(lo.x + (i + 1) * step, hi.y, lo.z + (j + 1) * step);
                        if (!AabbInFrustum(a, bnd, planes))
                            continue;
                        ++subcells;
                        auto& child = patches.emplace_back(leaf);
                        child.grid = lod::RefinedGrid(leaf.grid, i, j);
                        child.sphere = glm::vec4((a + bnd) * 0.5f, glm::length(bnd - a) * 0.5f);
                    }
                }
            } else {
                patches.push_back(leaf);
            }
            if (canopy && first < patches.size())
                surface.Set(t.block, x, z, span, first);
            // Grass addresses the original leaf, even when the first visible
            // subcell is not (0,0). Never multiply blade batches by subdivision.
            if (first < patches.size() && grass && ecotopes && !grassVs.empty() &&
                (!waterLevel || hi.y > *waterLevel))
                AppendGrass(grassBatches, first, lo, hi, eye, planes);
        });
    }
    rt.peakSubcells = std::max(rt.peakSubcells, subcells);
    const auto rivers = water.riversEnabled && waterProgram.shaderCount == 2
                            ? water.Rivers()
                            : std::span<const tour::RiverSegment>{};
    if (patches.empty()) {
        for (auto& group : geometry.lodBlocks)
            group.clear();
        if (rivers.empty() && !geometry.shorelineAddress && windVolumes.Empty())
            return;
    }
    // Append the ribbon stream to this flight's patch allocation. Main
    // already declares its vertex read, and growing one flight never
    // changes the capacity or addresses still in use by another.
    if (dst.capacity < patches.size() || dst.riverCapacity < rivers.size() ||
        dst.lookupBytes != lookupBytes || (tracks && !dst.trackCache)) {
        size_t count = std::bit_ceil(std::max({size_t(512), patches.size(), dst.capacity}));
        const size_t riverCapacity = std::max(dst.riverCapacity, rivers.size());
        auto next = ctx.CreateBuffer(
            count * sizeof(lod::Patch) + GrassCapacity * sizeof(GrassBatch) +
                riverCapacity * sizeof(tour::RiverSegment) + SurfaceBytes + sizeof(windVolumes) +
                lookupBytes + (tracks ? tour::TerrainTracks::Bytes : 0),
            BufferType_Uniform,
            "terrain selected patches");
        if (next.empty())
            return;
        if (!dst.input.empty())
            graph.FreeBuffer(dst.input);
        if (!dst.output.empty())
            graph.FreeBuffer(dst.output);
        dst.output = {};
        dst.commands = {};
        dst.input = graph.AddExternalBuffer(next, "terrain selected patches");
        dst.patches = std::move(next);
        dst.capacity = count;
        dst.riverCapacity = riverCapacity;
        dst.lookupBytes = lookupBytes;
        dst.trackCache = tracks ? std::make_unique<tour::TerrainTracks::Cache>() : nullptr;
        dst.trackOwner = tracks;
    }
    if (!patches.empty())
        ctx.UploadDataToBuffer(dst.patches,
                               patches.data(),
                               sizeof(lod::Patch) * patches.size(),
                               PipelineStageBit_AllGraphics | PipelineStageBit_Compute,
                               AccessFlags::ShaderRead);
    geometry.input = dst.input;
    geometry.address = ctx.GetBufferDeviceAddress(dst.patches);
    geometry.count = uint32_t(patches.size());
    // Each flight owns the descriptor rows and optional inline mesh vertices.
    size_t cursor = dst.capacity * sizeof(lod::Patch) + GrassCapacity * sizeof(GrassBatch) +
                    dst.riverCapacity * sizeof(tour::RiverSegment);
    auto upload = [&](const void* data, size_t bytes) {
        const auto address = geometry.address + cursor;
        ctx.UploadDataToBuffer(dst.patches,
                               data,
                               bytes,
                               PipelineStageBit_Vertex | PipelineStageBit_Compute,
                               AccessFlags::ShaderRead,
                               0,
                               cursor);
        cursor += bytes;
        return address;
    };
    if (!windVolumes.Empty())
        geometry.windAddress = upload(&windVolumes, windVolumes.Bytes());
    if (geometry.shorelineAddress)
        for (size_t i = 0; i < layers.foamCount; ++i) {
            const auto& layer = layers.foam[i];
            if (layer.shape.w > 0 && layer.CandidatesPerBatch())
                geometry.foamDraws[geometry.foamCount++] = upload(&layer, sizeof(layer));
        }
    if (!grassBatches.empty())
        for (size_t i = 0; i < layers.meshCount; ++i) {
            const auto& mesh = layers.meshes[i];
            const auto count = mesh.layer.CandidatesPerBatch();
            if (!count)
                continue;
            const auto address = upload(&mesh.layer, sizeof(mesh.layer));
            if (mesh.geometry) {
                const auto& v = mesh.geometry->vertices;
                upload(v.data(), v.size() * sizeof(tour::SurfaceMesh::Vertex));
            }
            geometry.meshDraws[geometry.meshCount++] = {
                address, mesh.geometry ? uint32_t(mesh.geometry->vertices.size()) : 15u, count};
        }
    if (canopy && !patches.empty()) {
        const auto& meta = hfield.meta;
        const lod::Grounding header{geometry.address,
                                    blocksPerAxis,
                                    atlasSlot,
                                    {meta.originX, meta.originZ},
                                    meta.gBlock,
                                    1.f / meta.worldSize,
                                    meta.baseY,
                                    meta.range};
        geometry.surfaceLookup = upload(&header, sizeof(header));
        upload(surface.entries.data(), surface.entries.size() * sizeof(uint32_t));
    }
    if (tracks) {
        if (dst.trackOwner.lock() != tracks) {
            *dst.trackCache = {};
            dst.trackOwner = tracks;
        }
        const size_t base = dst.capacity * sizeof(lod::Patch) + GrassCapacity * sizeof(GrassBatch) +
                            dst.riverCapacity * sizeof(tour::RiverSegment) + SurfaceBytes +
                            sizeof(windVolumes) + lookupBytes;
        tracks->Publish(
            {eye.x, eye.z}, *dst.trackCache, [&](size_t offset, const void* src, size_t bytes) {
                ctx.UploadDataToBuffer(dst.patches,
                                       src,
                                       bytes,
                                       PipelineStageBit_AllGraphics,
                                       AccessFlags::ShaderRead,
                                       0,
                                       base + offset);
            });
        geometry.trackAddress = geometry.address + base;
    }
    if (!rivers.empty()) {
        const size_t offset =
            dst.capacity * sizeof(lod::Patch) + GrassCapacity * sizeof(GrassBatch);
        ctx.UploadDataToBuffer(dst.patches,
                               rivers.data(),
                               rivers.size_bytes(),
                               PipelineStageBit_Vertex,
                               AccessFlags::ShaderRead,
                               0,
                               offset);
        geometry.riverAddress = geometry.address + offset;
        geometry.riverCount = uint32_t(rivers.size());
    }
    if (!grassBatches.empty()) {
        const size_t offset = dst.capacity * sizeof(lod::Patch);
        ctx.UploadDataToBuffer(dst.patches,
                               grassBatches.data(),
                               grassBatches.size() * sizeof(GrassBatch),
                               PipelineStageBit_Vertex,
                               AccessFlags::ShaderRead,
                               0,
                               offset);
        geometry.grassAddress = geometry.address + offset;
        geometry.grassCount = uint32_t(grassBatches.size()) * 64;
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
    if (!valid || blocks.empty() || !detail || indexBuffer.empty())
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

    const auto& lodBlocks = geometry.lodBlocks;
    const auto& wetBlocks = geometry.wetBlocks;
    // The damp band uses the same waterline in Main and the G-buffer.
    // Depth-only passes also need the opaque surface, especially with
    // MSAA where Main's transient depth cannot feed fog and motion.
    // The G-buffer path keeps the terrain's normal and material.
    const bool shoreline = waterLevel && waterProgram.shaderCount == 2 && !wetBlocks.empty();
    const bool plane = waterLevel && (geometry.ocean || !wetBlocks.empty());
    const bool waterDepth = pass == tour::TerrainPass::Depth;
    const bool water = (pass == tour::TerrainPass::Main || waterDepth) &&
                       waterProgram.shaderCount == 2 && (plane || geometry.riverCount);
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
    tail.hfShadow = hfShadow;
    tail.hfSteps = hfSteps;
    tail.ecotopes = (ecotopes || detail->overviewSlot != UINT32_MAX) ? (basalt ? 2u : 1u) : 0u;
    tail.blockSize = hfield.meta.gBlock;
    tail.blocksPerAxis = blocksPerAxis;
    tail.invAtlasRes = 1.0f / static_cast<float>(atlasRes);
    if (shoreline || (water && plane)) {
        tail.waterLevel = *waterLevel;
        tail.waterReflection = waterReflection;
    }

    struct SurfacePush {
        uint64_t layer, wind;
        uint32_t candidates;
        float snow;
        glm::vec2 flow;
    };
    static_assert(sizeof(SurfacePush) == 32 && offsetof(SurfacePush, flow) == 24);
    const auto pushLayer = [&](uint64_t layer, uint32_t candidates) {
        SurfacePush params{
            layer, geometry.windAddress, candidates, tracks ? tracks->snowLine : 0.f, surfaceWind};
        cmd.PushConstants(32, sizeof(params), &params, ShaderStage::All);
    };
    uint32_t drawn = 0;
    // The scene pc rides every bind: pushed AFTER each pipeline bind so
    // the draws never depend on a prior push in the pass. The terrain
    // tail overlays bytes [192, 256) after it.
    const auto pushPcTail = [&cmd, &push, &tail]() {
        cmd.PushConstants(0, sizeof(tour::IRenderer::PushConstants), &push, ShaderStage::All);
        cmd.PushConstants(kTerrainPushOffset, sizeof(TerrainBlockPush), &tail, ShaderStage::All);
    };
    // SelectBlocks visits roots in row-major order. Both root shaders
    // use the instance ID directly, so a contiguous run needs one draw.
    const auto forEachRun = [](const auto& roots, const auto& draw) {
        for (size_t first = 0; first < roots.size();) {
            size_t end = first + 1;
            while (end < roots.size() && roots[end] == roots[end - 1] + 1)
                ++end;
            draw(roots[first], uint32_t(end - first));
            first = end;
        }
    };
    const auto drawWater = [&]() {
        ShaderProgram depthOnly{.shaders = {waterProgram.shaders[0]}, .shaderCount = 1};
        cmd.BindRenderPipeline(waterDepth ? depthOnly : waterProgram,
                               ::tour::Empty,
                               depth,
                               stencil,
                               blend,
                               msaa,
                               RasterSettings{.cullMode = CullMode::None});
        pushPcTail();
        struct WaterHeader {
            uint64_t roots, draws;
            uint32_t cells, model;
            uint64_t rivers;
        };
        static_assert(sizeof(WaterHeader) == 32 && offsetof(WaterHeader, rivers) == 24);
        const uint32_t cells = spatialWater ? detail->waterCells : 0u;
        // Ocean and contour draws do not overlap this push range.
        cmd.PushConstants(48, sizeof(waves), &waves, ShaderStage::All);
        WaterHeader waterHeader{detail->rootAddress, 0, cells, geometry.ocean ? 1u : 0u, 0};
        cmd.PushConstants(0, sizeof(waterHeader), &waterHeader, ShaderStage::All);
        if (cells)
            cmd.BindIndexBuffer(indexBuffer, 0);
        forEachRun(wetBlocks, [&](uint32_t base, uint32_t count) {
            if (cells)
                cmd.DrawIndexed(6 * cells * cells, count, detail->waterFirst, 0, base);
            else
                cmd.Draw(6, count, 0, base);
        });
        // One strip per boundary root and four corner quads. The strips
        // share boundary samples with the plane, including spatial palettes.
        if (geometry.ocean) {
            const uint32_t base = blocksPerAxis * blocksPerAxis;
            cmd.Draw(6 * std::max(1u, cells), 4 * blocksPerAxis, 0, base);
            cmd.Draw(6, 4, 0, base + 4 * blocksPerAxis);
        }
        if (geometry.riverCount) {
            waterHeader.model = 2;
            waterHeader.rivers = geometry.riverAddress;
            cmd.PushConstants(0, sizeof(waterHeader), &waterHeader, ShaderStage::All);
            cmd.Draw(6, geometry.riverCount, 0, 0);
        }
    };
    // With terrain depth loaded, the shoreline is already resolved. Draw
    // opaque water first so depth testing can reject covered ground shading.
    // Main clears its own depth with MSAA, so keep ground first there and
    // when the prepass is absent. Never drop a root or a depth receiver.
    const bool waterFirst = waterDepth || geometry.mainLoadsTerrainDepth;
    if (water && waterFirst)
        drawWater();
    if (geometry.HasGround()) {
        cmd.BindIndexBuffer(indexBuffer, 0);
        auto& shader = geometry.address ? *nearShader : *farShader;
        cmd.BindRenderPipeline(
            shader,
            ::tour::Empty,
            depth,
            stencil,
            blend,
            msaa,
            RasterSettings{.cullMode = reflection ? CullMode::Front : CullMode::Back});
        pushPcTail();
        const uint64_t address = geometry.address ? geometry.address : detail->rootAddress;
        const bool indirect = pass == tour::TerrainPass::Main && geometry.drawAddress != 0;
        const uint32_t groups = (geometry.count + 63u) / 64u;
        struct Header {
            uint64_t patches, draws;
            uint32_t firstVisible, surfaceMode;
            uint64_t batches;
            std::array<uint32_t, 4> reliefSlots{};
            uint32_t reliefMode = 0;
            uint32_t channelView = 0; // terrain_push.hlsli reliefSettings.y
            uint32_t overviewSlot = UINT32_MAX;
            uint32_t screenVisibility = UINT32_MAX;
        };
        static_assert(sizeof(Header) == 64 && offsetof(Header, batches) == 24 &&
                      offsetof(Header, reliefSlots) == 32 && offsetof(Header, reliefMode) == 48 &&
                      offsetof(Header, channelView) == 52);
        const Header header{address,
                            indirect ? geometry.drawAddress : 0,
                            indirect ? 5u * groups : 0u,
                            canopyArea,
                            geometry.trackAddress,
                            detail->reliefSlots,
                            detail->reliefReady ? reliefMode : 0u,
                            pass == tour::TerrainPass::Main ? uint32_t(channelView) : 0u,
                            detail->overviewSlot,
                            pass == tour::TerrainPass::Main ? geometry.screenVisibility
                                                            : UINT32_MAX};
        cmd.PushConstants(0, sizeof(header), &header, ShaderStage::All);
        if (geometry.address) {
            if (indirect)
                cmd.DrawIndexedIndirect(geometry.draws, 0, groups, 5 * sizeof(uint32_t));
            else
                cmd.DrawIndexed(tour::terrain_lod::PatchIndices, geometry.count, 0, 0, 0);
            ++drawn;
        } else {
            for (const auto& group : lodBlocks)
                forEachRun(group, [&](uint32_t base, uint32_t count) {
                    cmd.DrawIndexed(tour::terrain_lod::PatchIndices, count, 0, 0, base);
                    ++drawn;
                });
        }
        if (!reflection && geometry.grassCount && geometry.meshCount && !grassVs.empty()) {
            Shader vs{.module = grassVs, .entryPoint = "mainVS", .stage = ShaderStage::Vertex};
            ShaderProgram blades{.shaders = {vs, shader.shaders[1]}, .shaderCount = 2};
            cmd.BindRenderPipeline(blades,
                                   ::tour::Empty,
                                   depth,
                                   stencil,
                                   blend,
                                   msaa,
                                   RasterSettings{.cullMode = CullMode::None});
            pushPcTail();
            const Header bladeHeader{address, 0, 0, 1, geometry.grassAddress};
            cmd.PushConstants(0, sizeof(bladeHeader), &bladeHeader, ShaderStage::All);
            for (uint32_t i = 0; i < geometry.meshCount; ++i) {
                const auto& mesh = geometry.meshDraws[i];
                pushLayer(mesh.address, mesh.candidates);
                cmd.Draw(mesh.vertices, (geometry.grassCount / 64) * mesh.candidates, 0, 0);
                ++drawn;
            }
        }
    }
    if (water && !waterFirst)
        drawWater();
    // Local contact ribbons sit on top of opaque ocean. Draw only in
    // Main after both surfaces and preserve the original ocean depth.
    if (water && !waterDepth && geometry.foamCount) {
        auto overlay = depth;
        overlay.writeEnable = false;
        cmd.BindRenderPipeline(waterProgram,
                               ::tour::Empty,
                               overlay,
                               stencil,
                               BlendSettings::AlphaBlend(),
                               msaa,
                               RasterSettings{.cullMode = CullMode::None});
        pushPcTail();
        const uint32_t swash[] = {tour::terrain_lod::ShoreCells, 3};
        cmd.PushConstants(8, sizeof(uint64_t), &geometry.shorelineAddress, ShaderStage::All);
        cmd.PushConstants(16, sizeof(swash), swash, ShaderStage::All);
        cmd.BindIndexBuffer(indexBuffer, 0);
        cmd.PushConstants(0, sizeof(uint64_t), &detail->rootAddress, ShaderStage::All);
        for (uint32_t i = 0; i < geometry.foamCount; ++i) {
            pushLayer(geometry.foamDraws[i], 0);
            cmd.DrawIndexedIndirect(geometry.shorelineDraw, 0, 1, 5 * sizeof(uint32_t));
            ++drawn;
        }
    }
    return drawn;
}

} // namespace smvk::terrain
