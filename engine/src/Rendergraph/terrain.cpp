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
#include <Engine/Rendergraph/terrain_rivers.h>
#include <Engine/Rendergraph/terrain_surfaces.h>
#include <Engine/Utils/shader_library.h> // the unified shader reader (dev trees + engine-shaders.pak)
#include <Engine/WorldPartition/EcotopeCollections.h>
#include <bit>
#include <condition_variable>
#include <span>
#include <thread>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>

namespace tour::terrain_lod {
using namespace ::smvk;

// Mirrored in terrain_patch.hlsli. For a fine patch the address names the
// whole page and first is the top-left sample. Coarse roots use first=0.
// While streaming, RootPaint keeps the fine coordinates
// for the height atlas and addresses paint through the resident root.
struct Patch {
    glm::vec4 region; // world x,z, size, parent morph weight
    uint64_t address;
    uint32_t first;
    uint32_t grid; // stride | step << 8 | edges << 16 | boundary << 20 | refined << 28 | root paint
                   // << 29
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
    uint32_t crownSlot;
    float crownRange;
};
static_assert(sizeof(Grounding) == 48 && offsetof(Grounding, baseY) == 32 &&
              offsetof(Grounding, crownSlot) == 40 && offsetof(Grounding, crownRange) == 44);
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
    // A CPU copy exists only for resident pages edited in this session.
    // Both fenced flights can consume it. Never write into an async upload.
    std::vector<Sample> painted;
    uint64_t revision = 0;
    HeightEdit dirtyHeights;
};
// Mutable heights and masks never enter the background page decoder. Each fenced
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
    size_t capacity = 0, riverCapacity = 0, lookupCapacityBytes = 0;
    std::weak_ptr<tour::TerrainTracks> trackOwner;
    std::unique_ptr<tour::TerrainTracks::Cache> trackCache;
};
struct Runtime {
    std::array<Holder<TextureHandle>, terrain_relief::Count> reliefMaps{};
    std::array<Holder<TextureHandle>, terrain_relief::Count> colorMaps{};
    Holder<TextureHandle> overview;
    Holder<TextureHandle> crownMap;
    uint32_t crownSlot = UINT32_MAX;
    float crownRange = 0.f;
    Holder<TextureHandle> snowColor, snowDetail, grassAtlas, grassAlphaAtlas, groundCards;
    Holder<TextureHandle> bankColor, bankDetail, riverHeight;
    Holder<TextureHandle> roadAtlas, roadSoil;
    uint32_t roadSlot = UINT16_MAX, soilSlot = UINT16_MAX;
    uint32_t bankSlots = UINT32_MAX;
    uint32_t riverHeightSlot = UINT32_MAX;
    uint32_t grassSlot = UINT32_MAX;
    uint32_t groundCardSlot = UINT32_MAX;
    uint32_t plantGrid = 0;
    tour::terrain_surfaces::PlantMargins plantMargins{};
    uint32_t tileSizes = 0;
    uint32_t snowSlots = UINT32_MAX;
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
    std::vector<uint64_t> versions, heightVersions, maskVersions;
    std::vector<uint16_t> atlasScratch;
    uint64_t rootAddress = 0;
    uint32_t waterFirst = 0, waterCells = 0, shoreFirst = 0, rapidFirst = 0;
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

    static uint32_t MaskAt(const smvk::terrain::MaskSet& masksIn,
                           const smvk::terrain::TerrainMeta& meta,
                           float x,
                           float z) {
        // Every root and detail vertex is on a source texel boundary.
        // Centre the RGB footprint there instead of snapping to one side.
        // Coverage remains categorical so filtering cannot reopen holes.
        const float h = meta.gBlock * (.5f / float(masksIn.res));
        const auto read = [&](float dx, float dz) {
            return smvk::terrain::SampleMaskBytes(masksIn, meta, meta.worldSize, x + dx, z + dz);
        };
        const auto anchor = read(h, h);
        const glm::uvec3 sum = glm::uvec3(anchor) + glm::uvec3(read(h, -h)) +
                               glm::uvec3(read(-h, h)) + glm::uvec3(read(-h, -h));
        glm::uvec4 c((sum + 2u) / 4u, anchor.a);
        c.b = std::min(c.b, 255u - c.r);
        return uint32_t(c[0]) | (uint32_t(c[1]) << 8) | (uint32_t(c[2]) << 16) |
               (uint32_t(c[3]) << 24);
    }

    void Fill(uint32_t block,
              unsigned cells,
              Sample* out,
              const smvk::terrain::MaskSet& masksIn,
              const smvk::terrain::TerrainHField& field) const {
        const auto& meta = field.meta;
        const unsigned n = maskSet.tilesPerAxis;
        const float spacing = meta.gBlock / float(cells);
        for (unsigned j = 0; j <= cells; ++j) {
            const float z = meta.originZ + float((block / n) * cells + j) * spacing;
            for (unsigned i = 0; i <= cells; ++i) {
                const float x = meta.originX + float((block % n) * cells + i) * spacing;
                *out++ = {smvk::terrain::SampleHeight(field, x, z), MaskAt(masksIn, meta, x, z)};
            }
        }
    }

    // The table is also consumed by spatial water and planar reflections.
    // Unedited entries keep pointing at the immutable original buffer.
    void UpdateRoots(ResourceManager& ctx,
                     Flight& dst,
                     const smvk::terrain::MaskSet& live,
                     const smvk::terrain::TerrainHField& field) {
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
        SMVK_PROFILE_SCOPE("Terrain_UpdateEditedRoots");
        std::array<Sample, (Quads + 1) * (Quads + 1) + 1> data{};
        bool tableChanged = !e.revision;
        for (uint32_t i = 0; i < versions.size(); ++i) {
            if (versions[i] <= e.revision)
                continue;
            const size_t offset = table + i * stride * sizeof(Sample);
            tableChanged |= e.patches[i].address != rootAddress + offset;
            e.patches[i].address = rootAddress + offset;
            if (!heightVersions.empty() && heightVersions[i] > e.revision) {
                e.patches[i].sphere = coarse[i].sphere;
                tableChanged = true;
            }
            Fill(i, waterCells, data.data(), live, field);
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
                                   PipelineStageBit_AllGraphics | PipelineStageBit_Compute,
                                   AccessFlags::ShaderRead);
        e.revision = editSerial;
    }

    void RefreshPage(Slot& slot,
                     const smvk::terrain::MaskSet& live,
                     const smvk::terrain::TerrainHField& field) {
        const auto block = slot.block;
        if (slot.revision == versions[block])
            return;
        SMVK_PROFILE_SCOPE("Terrain_UpdateEditedPage");
        auto& page = slot.painted;
        ChangedSamples dirty;
        if (!slot.revision) {
            page.resize(Side * Side);
            Fill(block, Side - 1, page.data(), live, field);
            dirty = {0, 0, Side, Side};
        } else {
            const auto& meta = field.meta;
            const auto n = maskSet.tilesPerAxis;
            const auto bx = block % n, bz = block / n;
            const float stride = meta.gBlock / (Side - 1);
            // Use the same positions and shared filter footprint as Fill.
            const auto refresh = [&](ChangedSamples region, bool masksOnly) {
                for (unsigned j = region.z0; j < region.z1; ++j) {
                    const float z = meta.originZ + float(bz * (Side - 1) + j) * stride;
                    for (unsigned i = region.x0; i < region.x1; ++i) {
                        const float x = meta.originX + float(bx * (Side - 1) + i) * stride;
                        auto& old = page[j * Side + i];
                        auto next = old;
                        if (masksOnly)
                            next.mask = MaskAt(live, meta, x, z);
                        else
                            next.height = smvk::terrain::SampleHeight(field, x, z);
                        dirty.update(old, next, i, j);
                    }
                }
            };
            if (!maskVersions.empty()) {
                const auto changed = [&](unsigned id) { return maskVersions[id] > slot.revision; };
                if (changed(block))
                    refresh({0, 0, Side, Side}, true);
                else {
                    for (int dz = -1; dz <= 1; ++dz)
                        for (int dx = -1; dx <= 1; ++dx) {
                            const int x = int(bx) + dx, z = int(bz) + dz;
                            if ((!dx && !dz) || x < 0 || z < 0 || x >= int(n) || z >= int(n) ||
                                !changed(unsigned(z) * n + unsigned(x)))
                                continue;
                            refresh({dx > 0 ? Side - 1 : 0,
                                     dz > 0 ? Side - 1 : 0,
                                     dx < 0 ? 1u : Side,
                                     dz < 0 ? 1u : Side},
                                    true);
                        }
                }
            }
            const auto& rect = slot.dirtyHeights;
            if (!rect.empty()) {
                // Invert the bilinear footprint. Include two source samples
                // of margin to cover rounding and non-integral tile pitches.
                const float ratio = (meta.hTileSize / float(meta.hRes)) / stride;
                const auto edge = [&](float p, unsigned b) {
                    return unsigned(
                        std::clamp(p * ratio - float(b * (Side - 1)), 0.f, float(Side)));
                };
                refresh({edge(float(rect.x0) - 2, bx),
                         edge(float(rect.z0) - 2, bz),
                         edge(float(rect.x1) + 2, bx),
                         edge(float(rect.z1) + 2, bz)},
                        false);
            }
        }
        Remeasure(slot.metrics, std::span<const Sample, Side * Side>{page}, dirty);
        slot.dirtyHeights = {};
        slot.revision = versions[block];
    }

    uint64_t PageAddress(ResourceManager& ctx,
                         Flight& dst,
                         Slot& slot,
                         const smvk::terrain::MaskSet& live,
                         const smvk::terrain::TerrainHField& field) {
        if (!dst.edits || !versions[slot.block])
            return ctx.GetBufferDeviceAddress(slot.gpu);
        auto& page = dst.edits->pages[&slot - slots.data()];
        const bool changed = page.block != slot.block || page.revision != versions[slot.block];
        // Rebuild metrics even if this flight still has an up-to-date GPU
        // buffer. The worker may have recycled the slot in the meantime.
        RefreshPage(slot, live, field);
        if (changed) {
            constexpr size_t bytes = Side * Side * sizeof(Sample);
            if (page.gpu.empty())
                page.gpu = ctx.CreateBuffer(bytes, BufferType_Storage, "terrain painted detail");
            if (page.gpu.empty())
                return 0;
            ctx.UploadDataToBuffer(page.gpu,
                                   slot.painted.data(),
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
                    Fill(block, Side - 1, d.samples.data(), maskSet, heights);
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
            it->revision = 0;
            it->dirtyHeights = {};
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
    uint32_t atlas, indexCount, reserved;
};
static_assert(sizeof(ShorePush) == 64 && offsetof(ShorePush, eye) == 16 &&
              offsetof(ShorePush, origin) == 32 && offsetof(ShorePush, atlas) == 52 &&
              offsetof(ShorePush, indexCount) == 56);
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
    std::array<uint32_t, 4> parents;
};
static_assert(sizeof(CullPush) == 128 && offsetof(CullPush, parents) == 112 &&
              offsetof(CullPush, info) == 76 && offsetof(CullPush, output) == 96);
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
static constexpr const char* kGrassTask = "content/shaders/terrain_grass.task.hlsl.spv";
static constexpr const char* kGrassMesh = "content/shaders/terrain_grass.mesh.hlsl.spv";

// Task and mesh exchange one payload. Only publish a complete pair. A
// reload failure keeps the last working pair, or the vertex fallback.
static bool LoadScatterPair(ResourceManager& ctx,
                            TerrainField& terrain,
                            std::vector<ShaderModuleHandle>* retired = nullptr) {
    if (!SupportsMeshShaders()) {
        std::fprintf(stderr, "[terrain] scatter=vertex-fallback (mesh shaders unavailable)\n");
        return false;
    }
    try {
        auto task = ctx.CreateShaderModule(tour::Read(kGrassTask), "terrainGrassTask");
        auto mesh = ctx.CreateShaderModule(tour::Read(kGrassMesh), "terrainGrassMesh");
        if (task.empty() || mesh.empty())
            return false;
        if (retired && !terrain.grassTask.empty() && !terrain.grassMesh.empty()) {
            retired->reserve(retired->size() + 2);
            retired->push_back(terrain.grassTask.release());
            retired->push_back(terrain.grassMesh.release());
        }
        terrain.grassTask = std::move(task);
        terrain.grassMesh = std::move(mesh);
        std::fprintf(stderr, "[terrain] scatter=task/mesh\n");
        return true;
    } catch (const std::exception& e) {
        std::fprintf(stderr, "[terrain] scatter pair unavailable: %s\n", e.what());
        return false;
    }
}

void TerrainField::SetScatterMesh(ResourceManager& ctx, bool enabled) {
    scatterMesh = enabled;
    if (ecotopes && grass && enabled && !grassVs.empty() && !ScatterMeshReady())
        LoadScatterPair(ctx, *this);
}

static constexpr const char* kTerrainCull = "content/shaders/terrain_cull.cs.hlsl.spv";

static constexpr const char* kTerrainDepthPs = "content/shaders/terrain_depth.frag.hlsl.spv";

static constexpr const char* kTerrainGbufferPs = "content/shaders/terrain_gbuffer.frag.hlsl.spv";

static constexpr const char* kScatterLitPs = "content/shaders/terrain_scatter.frag.hlsl.spv";
static constexpr const char* kScatterGbufferPs =
    "content/shaders/terrain_scatter_gbuffer.frag.hlsl.spv";

static constexpr const char* kTerrainSolidPs = "content/shaders/terrain_solid.frag.hlsl.spv";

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
    SetScatterMesh(ctx, scatterMesh);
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
    if (ecotopes && grass) {
        try {
            if (scatterGbufferPs.empty())
                scatterGbufferPs =
                    ctx.CreateShaderModule(tour::Read(kScatterGbufferPs), "scatterGbuffer");
            if (scatterLitPs.empty())
                scatterLitPs = ctx.CreateShaderModule(tour::Read(kScatterLitPs), "scatterLit");
        } catch (const std::exception& e) {
            std::fprintf(stderr, "[terrain] scatter shader unavailable: %s\n", e.what());
            return false;
        }
        if (scatterGbufferPs.empty() || scatterLitPs.empty())
            return false;
    }
    ensurePair(kTerrainSolidPs, "terrainSolid", solidPsModule, solidProgram, farSolidProgram);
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
    grassTask = {};
    grassMesh = {};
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
    solidProgram = ShaderProgram();
    farSolidProgram = ShaderProgram();
    vsModule = {};
    psModule = {};
    farVsModule = {};
    depthPsModule = {};
    gbufferPsModule = {};
    scatterGbufferPs = {};
    scatterLitPs = {};
    solidPsModule = {};
}

bool TerrainField::ReloadShaders(ResourceManager& ctx, std::vector<ShaderModuleHandle>& retired) {
    bool any = false;
    if (ecotopes && grass) {
        any |=
            SwapShaderModule(ctx, kScatterGbufferPs, "scatterGbuffer", scatterGbufferPs, retired);
        any |= SwapShaderModule(ctx, kScatterLitPs, "scatterLit", scatterLitPs, retired);
        any |= SwapShaderModule(ctx, kGrassVs, "terrainGrass", grassVs, retired);
        if (!grassTask.empty() && !grassMesh.empty())
            any |= LoadScatterPair(ctx, *this, &retired);
    }
    any |= SwapShaderModule(ctx, kTerrainCull, "terrainCull", cullModule, retired);
    any |= SwapShaderModule(ctx, kTerrainVsPath, "terrainVert", vsModule, retired);
    any |= SwapShaderModule(ctx, kTerrainPsPath, "terrainFrag", psModule, retired);
    any |= SwapShaderModule(ctx, kTerrainFarVsPath, "terrainFarVert", farVsModule, retired);
    any |= SwapShaderModule(ctx, kTerrainDepthPs, "terrainDepth", depthPsModule, retired);
    any |= SwapShaderModule(ctx, kTerrainGbufferPs, "terrainGbuffer", gbufferPsModule, retired);
    any |= SwapShaderModule(ctx, kTerrainSolidPs, "terrainSolid", solidPsModule, retired);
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
    solidProgram = ShaderProgram();
    farSolidProgram = ShaderProgram();
    EnsureShaders(ctx);
    return true;
}

// Worst-case upward displacement beyond the baked max height, used by the
// coarse-root bounding spheres built before the track table exists: relief
// (ReliefBound) + track bank (1.28 m) + the snow bump ceiling (2.55 m).
// The 1.28 m mirrors TerrainTracks::Raster's 127 cm track cap
// (Engine/Scene/terrain_tracks.h) and the 2.55 m mirrors the snowBumpsCm
// ceiling in Engine/Graph/world_effects.h - keep all three in sync.
inline constexpr float kMaxTerrainUpDisplacement = tour::terrain_lod::ReliefBound + 1.28f + 2.55f;

// Shared by initial construction and incremental sculpt. Include the same
// filtering footprint in both paths so picking, coast and LOD agree at seams.
static void MeasureBlock(TerrainBlockInfo& info,
                         const TerrainHField& hf,
                         uint32_t gx,
                         uint32_t gz,
                         unsigned cells,
                         int halo) {
    const auto& meta = hf.meta;
    const float pitch = meta.hTileSize / float(meta.hRes);
    const float x = meta.originX + gx * meta.gBlock, z = meta.originZ + gz * meta.gBlock;
    // Include the bilinear footprint. No streamed peak can escape the
    // root AABB even while its detail page is absent.
    float lo = 1e30f, hi = -1e30f;
    const float texels = meta.gBlock / pitch;
    info.waterMin.fill(std::numeric_limits<float>::infinity());
    // A low sample can contribute to the next root-grid vertex and
    // to the entire adjacent triangle, including at the coarsest LOD.
    info.waterPad = pitch * halo + meta.gBlock / cells + 1.f;
    for (int tz = int(std::floor(gz * texels)) - halo;
         tz <= int(std::ceil((gz + 1) * texels)) + halo;
         ++tz)
        for (int tx = int(std::floor(gx * texels)) - halo;
             tx <= int(std::ceil((gx + 1) * texels)) + halo;
             ++tx) {
            const float y = meta.baseY + GlobalH01At(hf, tx, tz) * meta.range;
            lo = std::min(lo, y);
            hi = std::max(hi, y);
            const auto quarter = [&](float t) {
                return std::clamp(int((t + .5f) * (4.f / texels)), 0, 3);
            };
            auto& waterMin =
                info.waterMin[4 * quarter(tz - gz * texels) + quarter(tx - gx * texels)];
            waterMin = std::min(waterMin, y - kSkirtDepth);
        }
    info.min = {x, lo - kSkirtDepth, z};
    info.max = {x + meta.gBlock, hi, z + meta.gBlock};
}

static glm::vec4 BlockSphere(const TerrainBlockInfo& info) {
    const glm::vec3 up(0, kMaxTerrainUpDisplacement, 0);
    return {(info.max + info.min + up) * .5f, glm::length(info.max - info.min + up) * .5f};
}

bool TerrainField::UpdateHeights(ResourceManager& ctx,
                                 const tour::TerrainSource& source,
                                 tour::terrain_lod::HeightEdit rect) {
    // Only owned, unpaged source terrain has a one-to-one editable atlas.
    // Never edit a cooked occlusion pyramid or a baked mesh shadow atlas.
    if (!valid || !detail || !source.hasTerrain || source.maskPages || !shadowHeightAtlas.empty() ||
        !occlusionAtlas.empty() || heightAtlas.empty() ||
        atlasRes != hfield.tilesPerAxis() * hfield.meta.hRes)
        return false;
    auto& rt = *detail;
    const auto image = ctx.GetTextureImageHandle(heightAtlas);
    if (image.empty() ||
        !tour::terrain_lod::CopyHeightEdit(source.hfield, hfield, rect, rt.atlasScratch))
        return false;
    SMVK_PROFILE_SCOPE("Terrain_EditHeights");
    ImageRegion3D region{};
    region.offset = {int32_t(rect.x0), int32_t(rect.z0), 0};
    region.extent = {rect.x1 - rect.x0, rect.z1 - rect.z0, 1};
    ctx.UploadDataToImage3DRegion(image,
                                  region,
                                  rt.atlasScratch.data(),
                                  rt.atlasScratch.size() * sizeof(uint16_t),
                                  PipelineStageBit_AllGraphics | PipelineStageBit_Compute,
                                  AccessFlags::ShaderRead);

    rt.versions.resize(blocks.size());
    rt.heightVersions.resize(blocks.size());
    const uint64_t revision = ++rt.editSerial;
    const auto& meta = hfield.meta;
    const float texels = meta.gBlock / (meta.hTileSize / float(meta.hRes));
    constexpr int halo = 2; // full-resolution atlas, same as BuildFromSource
    boundsMin.y = std::numeric_limits<float>::infinity();
    boundsMax.y = perimeterHigh = -boundsMin.y;
    for (uint32_t i = 0; i < blocks.size(); ++i) {
        auto& info = blocks[i];
        const uint32_t gx = i % blocksPerAxis, gz = i / blocksPerAxis;
        if (rect.touches(gx, gz, texels, halo)) {
            MeasureBlock(info, hfield, gx, gz, rt.waterCells, halo);
            rt.coarse[i].sphere = BlockSphere(info);
            rt.versions[i] = rt.heightVersions[i] = revision;
        }
        // Reduce over cached bounds, including decreases to old extrema.
        boundsMin.y = std::min(boundsMin.y, info.min.y);
        boundsMax.y = std::max(boundsMax.y, info.max.y);
        if (!gx || !gz || gx + 1 == blocksPerAxis || gz + 1 == blocksPerAxis)
            perimeterHigh = std::max(perimeterHigh, info.max.y);
    }
    // A page outside the view may miss several edits before coming back.
    // A newly streamed slot will be sampled in full on first use.
    for (auto& slot : rt.slots) {
        if (!slot.revision || slot.block >= rt.heightVersions.size() ||
            rt.heightVersions[slot.block] != revision)
            continue;
        slot.dirtyHeights.include(rect.x0, rect.z0);
        slot.dirtyHeights.include(rect.x1 - 1, rect.z1 - 1);
    }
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
    BuildSurfaceIndices(lod::Quads, indices);
    // Spatial water shares the resident root samples and index buffer.
    rt.waterCells = cells;
    if (cells != lod::Quads) {
        rt.waterFirst = uint32_t(indices.size());
        std::vector<uint32_t> reduced;
        BuildSurfaceIndices(cells, reduced);
        indices.insert(indices.end(), reduced.begin(), reduced.end());
    }
    // Reuse the terrain index buffer for the near river surface.
    rt.rapidFirst = uint32_t(indices.size());
    tour::terrain_rivers::AppendRapidIndices(indices);
    rt.shoreFirst = uint32_t(indices.size());
    tour::terrain_rivers::AppendShoreIndices(indices);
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
    const int halo =
        1 + int(std::ceil(float(meta.hRes) / std::min(meta.hRes, 4096u / tilesPerAxis)));
    for (uint32_t i = 0; i < blocks.size(); ++i) {
        auto& info = blocks[i];
        const uint32_t gx = i % blocksPerAxis, gz = i / blocksPerAxis;
        const float x = meta.originX + gx * meta.gBlock, z = meta.originZ + gz * meta.gBlock;
        rt.Fill(i, cells, samples.data() + size_t(i) * stride, rt.maskSet, hf);
        MeasureBlock(info, hf, gx, gz, cells, halo);
        // Coverage can be interleaved or planar, at its own resolution.
        // Query its byte stride once per mask, never in the frame loop.
        const auto& mask = src.maskPages ? src.maskPages->Sample<1>(i) : src.masks[i];
        const auto& res = meta.resolution;
        const auto width = res.Cells(tour::worldchannels::Surface::Coverage, kMaskTileRes);
        const auto first = res.MaskOffsets(0, 0, kMaskTileRes)[3];
        const auto last = res.MaskOffsets(kMaskTileRes - 1, kMaskTileRes - 1, kMaskTileRes)[3];
        const auto skip = width > 1 ? (last - first) / (width * width - 1) : 1;
        info.solid = last < mask.size() && skip;
        for (size_t j = first; info.solid && j <= last; j += skip)
            info.solid = mask[j] >= 128;
        globalMinY = std::min(globalMinY, info.min.y);
        globalMaxY = std::max(globalMaxY, info.max.y);
        if (!gx || !gz || gx + 1 == blocksPerAxis || gz + 1 == blocksPerAxis)
            perimeterHigh = std::max(perimeterHigh, info.max.y);
        rt.coarse.push_back({{x, z, meta.gBlock, 0},
                             address + sizeof(lod::Sample) * stride * i,
                             0,
                             row,
                             BlockSphere(info)});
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
        // The editor updates this same atlas on the transfer queue between frames.
        ci.concurrentCompute = !hf.pages && hf.meta.heightR16 && tileRes == hRes;
        ci.name = "terrain/height-atlas";
        heightAtlas = ctx.CreateTexture(ci, atlasPixels.data());
        if (heightAtlas.empty()) {
            smvk::OnResourceExhaustion("terrain/height-atlas");
            Destroy();
            return false;
        }
        ci.concurrentCompute = false;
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
    UpdateCanopyCover(ctx, src, {});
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
                           PipelineStageBit_AllGraphics | PipelineStageBit_Compute,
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
        ts::SurfaceLayout layout;
        if (!ts::Valid(src.surfaceMaps, layout))
            return false;
        const auto* cursor = src.surfaceMaps.data() + layout.header;
        rt.tileSizes = layout.sizes;
        if (layout.sizes)
            std::fprintf(stderr,
                         "[terrain] layer edges %u %u %u %u %u px, surface data %.1f MiB\n",
                         layout.Edge(0),
                         layout.Edge(1),
                         layout.Edge(2),
                         layout.Edge(3),
                         layout.Edge(4),
                         double(src.surfaceMaps.size()) / 1048576.);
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
        if (rt.overviewSlot >= UINT16_MAX)
            return false;
        for (unsigned i = 0; i < ts::Layers; ++i) {
            auto color =
                upload(layout.Edge(i), Format::RGBA8_SRGB, "terrain color", rt.colorMaps[i]);
            auto detail =
                upload(layout.Edge(i), Format::RGBA8_UNorm, "terrain relief", rt.reliefMaps[i]);
            // One pair of bindless indices per layer fits the existing push block.
            if (color > UINT16_MAX || detail > UINT16_MAX)
                return false;
            rt.reliefSlots[i] = detail | (color << 16);
        }
        const unsigned roadHeight = layout.roadHeight;
        const bool riparian = roadHeight || src.surfaceMaps.size() == ts::RiparianBytes;
        if (src.surfaceMaps.size() == ts::AlpineBytes ||
            src.surfaceMaps.size() == ts::WoodlandBytes || riparian) {
            auto color =
                upload(layout.Edge(ts::Layers), Format::RGBA8_SRGB, "powder color", rt.snowColor);
            auto detail = upload(
                layout.Edge(ts::Layers), Format::RGBA8_UNorm, "powder relief", rt.snowDetail);
            if (color >= UINT16_MAX || detail >= UINT16_MAX)
                return false;
            rt.snowSlots = detail | (color << 16);
            const bool woodland = src.surfaceMaps.size() == ts::WoodlandBytes || riparian;
            rt.plantGrid = woodland ? 4u : 2u;
            const unsigned atlasSize = woodland ? ts::WoodlandAtlas : ts::Tile;
            rt.plantMargins =
                ts::FitPlantCards({cursor, size_t(atlasSize) * atlasSize * 4}, rt.plantGrid);
            const auto* plantBytes = cursor;
            const auto rgbaSlot =
                upload(atlasSize, Format::RGBA8_SRGB, "ground cover", rt.grassAtlas);
            if (rgbaSlot >= UINT16_MAX)
                return false;
            uint32_t alphaSlot = UINT16_MAX;
            if (grass && grassAlphaSize) {
                const auto alpha = ts::PlantAlpha(
                    {plantBytes, ts::ImageBytes(atlasSize)}, atlasSize, grassAlphaSize);
                if (!alpha.empty()) {
                    ImageCreateInfo info;
                    info.type = ImageType::Image2D;
                    info.extent = Extent3D{grassAlphaSize, grassAlphaSize, 1};
                    info.format = Format::R8_UNorm;
                    info.mipLevels = std::bit_width(grassAlphaSize);
                    info.name = "ground cover alpha";
                    rt.grassAlphaAtlas = ctx.CreateTexture(info, alpha.data());
                    if (!rt.grassAlphaAtlas.empty()) {
                        const auto slot = ctx.GetTextureBindlessIndex(rt.grassAlphaAtlas);
                        if (slot < UINT16_MAX)
                            alphaSlot = slot;
                    }
                }
                if (alphaSlot == UINT16_MAX)
                    std::fprintf(stderr, "[terrain] compact grass mask unavailable, using RGBA\n");
                else
                    std::fprintf(stderr,
                                 "[terrain] grass alpha %ux%u R8 (%zu bytes with mips)\n",
                                 grassAlphaSize,
                                 grassAlphaSize,
                                 alpha.size());
            }
            rt.grassSlot = rgbaSlot | (alphaSlot << 16);
        }
        if (riparian) {
            auto color = upload(ts::Tile, Format::RGBA8_SRGB, "bank color", rt.bankColor);
            auto detail = upload(ts::Tile, Format::RGBA8_UNorm, "bank relief", rt.bankDetail);
            if (color >= UINT16_MAX || detail >= UINT16_MAX)
                return false;
            rt.bankSlots = detail | (color << 16);
            ImageCreateInfo info;
            info.type = ImageType::Image2D;
            info.extent = Extent3D{ts::RiverAtlas, ts::RiverAtlas, 1};
            info.format = Format::R16_UNorm;
            info.mipLevels = 1;
            info.name = "river height";
            rt.riverHeight = ctx.CreateTexture(info, cursor);
            if (rt.riverHeight.empty())
                return false;
            rt.riverHeightSlot = ctx.GetTextureBindlessIndex(rt.riverHeight);
            if (rt.riverHeightSlot == UINT32_MAX)
                return false;
            if (roadHeight) {
                cursor += 2 * ts::RiverAtlas * ts::RiverAtlas;
                rt.soilSlot = upload(ts::Tile, Format::RGBA8_UNorm, "road soil", rt.roadSoil);
                if (rt.soilSlot >= UINT16_MAX)
                    return false;
                if (layout.groundCards) {
                    rt.groundCardSlot = upload(ts::GroundCardEdge,
                                               Format::RGBA8_SRGB,
                                               "ground card atlas",
                                               rt.groundCards);
                    if (rt.groundCardSlot >= UINT16_MAX)
                        return false;
                    std::fprintf(stderr,
                                 "[terrain] ground card atlas %ux%u RGBA\n",
                                 ts::GroundCardEdge,
                                 ts::GroundCardEdge);
                }
                info.extent = Extent3D{ts::RoadWidth, roadHeight, 1};
                info.format = Format::RG8_UNorm;
                info.name = "road pages";
                rt.roadAtlas = ctx.CreateTexture(info, cursor);
                if (rt.roadAtlas.empty())
                    return false;
                rt.roadSlot = ctx.GetTextureBindlessIndex(rt.roadAtlas);
                if (rt.roadSlot >= UINT16_MAX)
                    return false;
                std::fprintf(
                    stderr, "[terrain] road pages %u x %u RG8\n", ts::RoadWidth, roadHeight);
            }
        }
        rt.reliefReady = true;
        std::fprintf(stderr,
                     "[terrain] authored overview and %u material layers loaded\n",
                     ts::Layers + unsigned(rt.snowSlots != UINT32_MAX) + unsigned(riparian));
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
        std::fprintf(
            stderr,
            "[terrain] detail uploads %llu, replacements %llu, peak candidate subcells %u\n",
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

// The vertex shader displaces the surface beyond the baked height samples by
// TerrainBedOffset: a signed track rut/bank (a centimetre field, magnitude
// capped at 127 cm) plus the snow bump (up to bumpHeight, upward only). This
// runs for EVERY vertex, near and far, so the CPU cull bounds must contain it
// too - otherwise a displaced crest near a frustum plane is rejected while its
// surface is still on screen. Returns {padDown, padUp} beyond the baked
// min/max. The relief displacement (TerrainDisplacement, <= ReliefBound) is
// handled separately because it only affects refined subcells.
inline glm::vec2 TerrainTrackBumpPad(const std::shared_ptr<tour::TerrainTracks>& tracks) {
    if (!tracks)
        return {0.f, 0.f};
    // 1.28 m is the 127 cm track cap (TerrainTracks::Raster in
    // Engine/Scene/terrain_tracks.h) rounded up to a safe pad; bumpHeight
    // already carries the snowBumpsCm ceiling from Engine/Graph/world_effects.h.
    const float track = 1.28f;
    return {track, track + tracks->bumpHeight};
}

// Each batch contributes a prefix of a repeatable point sequence on a
// single terrain quad. The vertex shader reconstructs the exact triangle.
// No persistent per-blade buffer or CPU copy of the detailed heights.
struct GrassBatch {
    uint32_t patch, cell, first, seed;
};
static_assert(sizeof(GrassBatch) == 16);
constexpr size_t GrassCapacity = tour::terrain_surfaces::GrassCapacity;
// Match TerrainGrassBatches. Reuse the same surface displacement as the
// ground vertex stage, including the track address of the current flight.
struct GrassGround {
    std::array<uint32_t, 4> layers;
    uint32_t snowSlots, plantGrid;
    uint64_t tracks;
    tour::terrain_surfaces::PlantMargins plantMargins;
};
static_assert(sizeof(GrassGround) == 96 && offsetof(GrassGround, plantGrid) == 20 &&
              offsetof(GrassGround, tracks) == 24 && offsetof(GrassGround, plantMargins) == 32);
constexpr size_t GrassBytes = sizeof(GrassGround) + GrassCapacity * sizeof(GrassBatch);
constexpr size_t SurfaceBytes =
    sizeof(tour::terrain_lod::ShoreSpray) +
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
// The same radius drives the vertex fade and CPU batch rejection.
void AppendGrass(std::vector<GrassBatch>& nearBatches,
                 std::vector<GrassBatch>& farBatches,
                 uint32_t patch,
                 float ceiling,
                 float radius,
                 const glm::vec3& lo,
                 const glm::vec3& hi,
                 const glm::vec3& eye,
                 const glm::vec4 planes[6]) {
    const glm::vec3 delta = glm::clamp(eye, lo, hi) - eye;
    if (glm::dot(delta, delta) > radius * radius || lo.y >= ceiling)
        return;
    const float step = (hi.x - lo.x) / tour::terrain_lod::Quads;
    const float dy = delta.y * delta.y;
    const float groundRadius = tour::terrain_surfaces::GroundCardRadius(radius);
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
            const float demand = tour::terrain_surfaces::ScatterDemand(step, d2);
            const float rigidDemand = tour::terrain_surfaces::ScatterDemand(step, d2, true);
            const uint32_t batches = uint32_t(std::ceil(demand));
            const uint32_t seed = std::bit_cast<uint32_t>(a.x) * 0x9e3779b9u ^
                                  std::bit_cast<uint32_t>(a.z) * 0x85ebca6bu;
            // Partition on the conservative cell distance, never the center.
            // Neither stream changes the cell seed or the site ordinal.
            auto& out = d2 <= groundRadius * groundRadius ? nearBatches : farBatches;
            for (uint32_t i = 0; i < batches && out.size() < GrassCapacity; ++i)
                out.push_back({patch,
                               tour::terrain_surfaces::ScatterCell(x, z, i, demand),
                               tour::terrain_surfaces::ScatterFirst(i, rigidDemand),
                               seed});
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

// Cover the four sides of a square around the camera with angular intervals.
// A descending ray to the sea must cross one interval. Reject the mirror
// only if every possible interval crosses solid ground higher than the eye.
// Sampling fewer distances can miss an occluder, never a gap between rays.
static bool LocalRidge(const TerrainField& terrain,
                       const glm::vec3& eye,
                       float level,
                       const glm::vec4 planes[6],
                       float pitch) {
    const auto& blocks = terrain.blocks;
    const int n = int(terrain.blocksPerAxis);
    const float step = pitch * .25f;
    const float reach = step * 6.f;
    const glm::vec2 p(eye.x - blocks.front().min.x, eye.z - blocks.front().min.z);
    const glm::vec2 low = p - (reach + step), high = p + (reach + step);
    if (glm::any(glm::lessThan(low, glm::vec2(0.f))) ||
        glm::any(glm::greaterThanEqual(high, glm::vec2(n * pitch))))
        return false;
    // The entire square must be dry. Include one quarter block for the
    // vertex/filter footprint, the 2.8 m tidal reach and track displacement.
    float pad = 0.f;
    for (int z = int(low.y / pitch); z <= int(high.y / pitch); ++z)
        for (int x = int(low.x / pitch); x <= int(high.x / pitch); ++x) {
            const auto& b = blocks[z * n + x];
            if (!b.solid || !(b.waterPad > 0.f) || !(b.min.y > level + 8.f))
                return false;
            pad = std::max(pad, b.waterPad);
        }
    if (pad >= step || eye.y <= level + 3.f || reach <= 64.f)
        return false;
    const auto above = [&](glm::vec2 a, glm::vec2 b) {
        const glm::ivec2 lo((glm::min(a, b) - pad) / step);
        const glm::ivec2 hi((glm::max(a, b) + pad) / step);
        for (int z = lo.y; z <= hi.y; ++z)
            for (int x = lo.x; x <= hi.x; ++x) {
                const auto& root = blocks[(z / 4) * n + x / 4];
                if (!(root.waterMin[(z % 4) * 4 + x % 4] > eye.y + 16.f))
                    return false;
            }
        return true;
    };
    constexpr int intervals = 32;
    const float drop = (eye.y - level + 4.f) / reach;
    for (int side = 0; side < 4; ++side) {
        const float sign = (side & 1) ? -1.f : 1.f;
        const auto dir = [&](int i) {
            const float s = 2.f * i / intervals - 1.f;
            return side < 2 ? glm::vec2(s, sign) : glm::vec2(sign, s);
        };
        for (int i = 0; i < intervals; ++i) {
            const auto a = dir(i), b = dir(i + 1);
            // Bound the entire wedge against each side plane. Include
            // the eye-plane tolerance used by the perspective guard.
            bool outside = false;
            for (int j = 0; j < 4; ++j) {
                const glm::vec2 h(planes[j].x, planes[j].z);
                const float support =
                    std::max(glm::dot(h, a), glm::dot(h, b)) + std::max(0.f, -planes[j].y * drop);
                outside |= support < -1.f / reach;
            }
            if (outside)
                continue;
            bool blocked = false;
            for (int k = 1; k < 48; ++k) {
                const float d = k * (step / 8.f);
                if (d > 48.f && above(p + d * a, p + d * b)) {
                    blocked = true;
                    break;
                }
            }
            if (!blocked)
                return false;
        }
    }
    return true;
}

// A ray to the plane stays between the eye and water elevations. Walk
// a conservative superset of those rays through neighbouring root blocks.
// Only a continuous ridge above the eye can close the search. Reaching
// the edge (including the offshore extensions) always keeps the capture.
bool WaterBehindRidge(const TerrainField& terrain,
                      const glm::vec3& eye,
                      float level,
                      const glm::vec4 planes[6]) {
    const auto& blocks = terrain.blocks;
    const int count = int(terrain.blocksPerAxis);
    if (eye.y <= level || count < 3 || blocks.size() != size_t(count) * count)
        return false;
    const float pitch = blocks[0].max.x - blocks[0].min.x;
    if (!(pitch > 0) || !(eye.x > blocks.front().min.x && eye.x < blocks.back().max.x &&
                          eye.z > blocks.front().min.z && eye.z < blocks.back().max.z))
        return false;
    // Perspective views only. Keep the guard independent of the depth
    // convention by using just the four side planes, through the eye.
    for (unsigned i = 0; i < 4; ++i)
        if (std::abs(glm::dot(eye, glm::vec3(planes[i])) + planes[i].w) > .25f)
            return false;
    if (LocalRidge(terrain, eye, level, planes, pitch))
        return true;
    const int startX = int((eye.x - blocks[0].min.x) / pitch);
    const int startZ = int((eye.z - blocks[0].min.z) / pitch);
    constexpr int radius = 7, side = 2 * radius + 1;
    std::array<uint8_t, side * side> queue{}, seen{};
    queue[0] = radius * side + radius;
    seen[queue[0]] = 1;
    int end = 1;
    for (int i = 0; i < end; ++i) {
        const int index = queue[i], dx = index % side - radius, dz = index / side - radius;
        const int x = startX + dx, z = startZ + dz;
        if (x < 0 || z < 0 || x >= count || z >= count)
            return false;
        const auto& b = blocks[z * count + x];
        // Source bounds include a filtering halo and skirt depth. Leave
        // substantial headroom for deformation and near-plane clipping.
        if (i && b.solid && b.min.y > eye.y + 16.f &&
            glm::distance(eye, glm::clamp(eye, b.min, b.max)) > 48.f)
            continue;
        const glm::vec3 lo(b.min.x - 1.f, level - 1.f, b.min.z - 1.f);
        const glm::vec3 hi(b.max.x + 1.f, eye.y + 1.f, b.max.z + 1.f);
        bool outside = false;
        for (int j = 0; j < 4; ++j) {
            const glm::vec3 n(planes[j]);
            outside |=
                glm::dot(n, glm::mix(lo, hi, glm::greaterThan(n, glm::vec3(0)))) + planes[j].w <
                0.f;
        }
        if (outside)
            continue;
        // A wet block on this connected path or an incomplete search
        // leaves the mirror eligible, even if a finer test could cull it.
        if (std::abs(dx) == radius || std::abs(dz) == radius)
            return false;
        if (b.min.y <= level &&
            VisibleWaterBlock(b, level, eye, std::numeric_limits<float>::infinity(), planes)) {
            if (!(b.waterPad > 0.f))
                return false;
            const float size = pitch * .25f;
            for (int k = 0; k < 16; ++k) {
                if (b.waterMin[k] > level)
                    continue;
                const float u = b.min.x + size * (k % 4);
                const float v = b.min.z + size * (k / 4);
                const float pad = b.waterPad;
                if (AabbInFrustum(
                        {u - pad, level, v - pad}, {u + size + pad, level, v + size + pad}, planes))
                    return false;
            }
        }
        for (int step : {-side, -1, 1, side}) {
            if (!seen[index + step]) {
                seen[index + step] = 1;
                queue[end++] = uint8_t(index + step);
            }
        }
    }
    return true;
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
    geometry.refinements = {};
    geometry.address = 0;
    geometry.surfaceLookup = 0;
    geometry.driftRiverAtlas = UINT32_MAX;
    geometry.ocean = false;
    geometry.shorelineOutput = {};
    geometry.shorelineDraw = {};
    geometry.shorelineAddress = 0;
    geometry.shoreSprayAddress = 0;
    geometry.windAddress = geometry.trackAddress = 0;
    geometry.powderContact = UINT32_MAX;
    geometry.meshCount = geometry.foamCount = 0;
    geometry.mainLoadsTerrainDepth = false;
    geometry.riverAddress = 0;
    geometry.rapidAddress = 0;
    geometry.riverCount = 0;
    geometry.lakeMirrorLevel = geometry.lakeMirrorWeight = 0.f;
    geometry.rapidSegments.clear();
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
        const float relief = reliefMode >= 3 ? tour::terrain_lod::ReliefBound : 0.f;
        const glm::vec2 tb = TerrainTrackBumpPad(tracks);
        const glm::vec3 pad(0, relief + tb.y, 0);
        if (!AabbInFrustum(b.min - glm::vec3(0, relief + tb.x, 0), b.max + pad, planes))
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
    geometry.waterBehindRidge = water && !wetBlocks.empty() && std::isinf(maxD) &&
                                maxBlocks == UINT32_MAX &&
                                WaterBehindRidge(*this, eye, *waterLevel, planes);
}

bool TerrainField::ReliefReady() const {
    return detail && detail->reliefReady;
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

bool TerrainField::CanCullPatches(const tour::TerrainGeometry& geometry, uint32_t flight) const {
    return detail && geometry.count && geometry.address && !geometry.input.empty() &&
           cullProgram.shaderCount == 1 && flight < smvk::limits::MaxFramesInFlight;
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
    if (!info || !address || hiz.empty() || !CanCullPatches(geometry, flight))
        return;
    auto& dst = detail->flights[flight];
    if (dst.commands.empty()) {
        // Reserve the worst case even if this flight first sees no refinement.
        const size_t extra = geometry.refinements.parents.size() * (lod::Refinements::Children - 1);
        const size_t groups = (dst.capacity + extra + 63) / 64;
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
             {vp,
              eye,
              info,
              geometry.address,
              address,
              output,
              geometry.refinements.Instances(geometry.count),
              lod::PatchIndices,
              geometry.refinements.parents}};
    pass.SetRecordFn(&lod::RecordCull);
}

void TerrainField::UpdateCanopyCover(ResourceManager& ctx,
                                     const tour::TerrainSource& src,
                                     std::span<const uint32_t> tiles) {
    if (!detail || !src.ecotopeCollections || !canopyArea)
        return;
    auto& rt = *detail;
    if (rt.crownMap.empty()) {
        const auto map = canopyProjection.Bake(*src.ecotopeCollections, blocksPerAxis);
        if (!map.rg.empty()) {
            ImageCreateInfo ci{};
            ci.type = ImageType::Image2D;
            ci.extent = {map.width, map.width, 1};
            ci.format = Format::RG8_UNorm;
            ci.mipLevels = 1;
            ci.name = "terrain/stand_cover";
            rt.crownMap = ctx.CreateTexture(ci, map.rg.data());
            if (!rt.crownMap.empty()) {
                rt.crownSlot = ctx.GetTextureBindlessIndex(rt.crownMap);
                rt.crownRange = map.range;
                std::fprintf(stderr,
                             "[terrain] canopy cover %ux%u RG8, range %.3f\n",
                             map.width,
                             map.width,
                             map.range);
            } else {
                std::fprintf(stderr, "[terrain] canopy cover unavailable, using palette mean\n");
            }
        }
        return;
    }
    const auto image = ctx.GetTextureImageHandle(rt.crownMap);
    if (image.empty())
        return;
    for (auto tile : tiles) {
        if (tile >= src.ecotopeCollections->tiles.size())
            continue;
        const auto map = canopyProjection.Bake(*src.ecotopeCollections, blocksPerAxis, tile);
        if (map.rg.empty() || map.range != rt.crownRange)
            continue;
        ImageRegion3D region{};
        region.offset = {int32_t((tile % blocksPerAxis) * map.width),
                         int32_t((tile / blocksPerAxis) * map.width),
                         0};
        region.extent = {map.width, map.width, 1};
        ctx.UploadDataToImage3DRegion(image,
                                      region,
                                      map.rg.data(),
                                      map.rg.size(),
                                      PipelineStageBit_AllGraphics | PipelineStageBit_Compute,
                                      AccessFlags::ShaderRead);
    }
}

void TerrainField::MarkMaskTiles(std::span<const uint32_t> tiles) {
    if (!detail || tiles.empty() || detail->maskSet.pages)
        return;
    auto& rt = *detail;
    rt.versions.resize(rt.coarse.size());
    rt.maskVersions.resize(rt.coarse.size());
    const auto revision = ++rt.editSerial;
    for (auto tile : tiles) {
        if (tile >= rt.maskVersions.size())
            continue;
        // An edited mask can open a hole. Keep the mirror until rebuild.
        blocks[tile].solid = false;
        rt.maskVersions[tile] = revision;
        tour::terrain_lod::MarkMaskEdit(rt.versions, blocksPerAxis, tile, revision);
    }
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
                                  const tour::WaterSettings& water,
                                  uint64_t frameUniforms,
                                  bool showDetail) {
    const bool showWater = ShowWater(showDetail);
    geometry.ocean = showWater && waterLevel &&
                     (water.plane == tour::WaterPlane::Ocean ||
                      (water.plane == tour::WaterPlane::Auto && perimeterHigh < *waterLevel));
    namespace lod = tour::terrain_lod;
    if (!detail || flight >= smvk::limits::MaxFramesInFlight)
        return;
    auto& rt = *detail;
    const auto& layers = surfaces ? *surfaces : DefaultSurfaces();
    if (!layers.Valid())
        throw std::runtime_error("invalid terrain procedural layers");
    float scatterCeiling = 0.f;
    for (size_t i = 0; i < layers.meshCount; ++i)
        scatterCeiling = std::max(scatterCeiling, layers.meshes[i].layer.shape.w);
    if (showDetail && (layers.foamCount || waveSpray) && geometry.ocean &&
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
                      atlasSlot,
                      tour::terrain_rivers::ShoreIndexCount,
                      0}};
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
        rt.UpdateRoots(ctx, dst, live, hfield);
    const auto& coarse = dst.edits ? dst.edits->patches : rt.coarse;
    const float focal = height * 0.5f * glm::length(glm::vec3(vp[0][1], vp[1][1], vp[2][1]));
    const float unit = hfield.meta.gBlock / lod::Cells;
    const float radius =
        reliefMode >= 3 && ReliefReady() ? lod::RefinementRadius(unit, desc.refinementRadius) : 0.f;
    glm::vec4 planes[6];
    ExtractFrustumPlanes(vp, planes);
    std::vector<lod::Tree> trees;
    std::vector<std::pair<lod::Slot*, uint64_t>> resident;
    std::vector<lod::Patch> patches;
    const bool needGround =
        showDetail && (terrainDrift ||
                       (source.ecotopeCollections && !source.ecotopeCollections->canopy.empty()) ||
                       (riverSpray && water.riversEnabled && !water.Rivers().empty()));
    auto& surface = rt.surface;
    if (needGround)
        surface.Reset(blocks.size());
    const size_t lookupBytes =
        needGround ? sizeof(lod::Grounding) +
                         sizeof(uint32_t) * lod::SurfaceLookup::Capacity(blocks.size())
                   : 0;
    std::vector<GrassBatch> grassBatches, farBatches;
    auto& refinements = geometry.refinements;
    refinements = {};
    // Mark demand in the existing block lookup before replacing it with tree indices.
    // Only the requested pages (at most PageCount) need a resident slot search.
    constexpr int requested = -3;
    // A culled neighbour has no edge to stitch, in every relief mode.
    // Treating it as a coarse root collapses a visible quadrant when
    // switching off displacement and moves grounded trees with it.
    constexpr int unseen = lod::Forest::Culled;
    std::fill(rt.lookup.begin(), rt.lookup.end(), unseen);
    for (uint32_t bi : wanted)
        rt.lookup[bi] = requested;
    // A changed leaf span reshuffles every scatter seed in a quadrant.
    // Hold its 16x16 parent grid through the last visible root. Actual
    // displaced subcells still use only the independent relief radius.
    const float parentRadius = showDetail && grass && ecotopes && !grassVs.empty()
                                   ? std::max(radius, desc.scatterRadius)
                                   : radius;
    const float reach = lod::AtlasPatchReach(unit, parentRadius);
    const bool atlasMatches = blocksPerAxis > 64 || hfield.meta.hRes * hfield.meta.worldSize <=
                                                        atlasRes * hfield.meta.hTileSize;
    for (size_t band = 0; band < geometry.lodBlocks.size(); ++band) {
        for (uint32_t bi : geometry.lodBlocks[band]) {
            const auto& b = blocks[bi];
            auto it = rt.slots.end();
            bool bridge = false;
            if (band < desc.pixelBudget.size() && rt.lookup[bi] == requested) {
                it = std::find_if(rt.slots.begin(), rt.slots.end(), [&](auto& s) {
                    return s.block == bi && !s.upload;
                });
                // After a cut, use the height atlas near the eye until the page arrives.
                if (it == rt.slots.end() && atlasMatches) {
                    const auto gap = glm::clamp(eye, b.min, b.max) - eye;
                    bridge = gap.x * gap.x + gap.z * gap.z < reach * reach;
                }
            }
            if (it == rt.slots.end() && !bridge) {
                rt.lookup[bi] = -1;
                if (needGround)
                    surface.entries[bi] = uint32_t(patches.size());
                patches.push_back(coarse[bi]);
                continue;
            }
            rt.lookup[bi] = int(trees.size());
            const auto address =
                bridge ? coarse[bi].address : rt.PageAddress(ctx, dst, *it, live, hfield);
            resident.emplace_back(bridge ? nullptr : &*it, address);
            auto& t = trees.emplace_back();
            t.block = bi;
            t.Select([&](unsigned x, unsigned z, unsigned span) {
                if (bridge) {
                    const glm::vec2 lo(b.min.x + x * unit, b.min.z + z * unit);
                    const glm::vec2 p(eye.x, eye.z);
                    float dist = glm::length(glm::clamp(p, lo, lo + span * unit) - p);
                    return lod::AtlasPatchPixels(unit, span, dist);
                }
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
                return std::max(
                    lod::BudgetedError(pixels, desc.pixelBudget[band]),
                    lod::RefinementPixels(unit, span, parentRadius, distance, horizontal));
            });
        }
    }
    // Warm-view requests outside the live frustum have no tree.
    if (warm)
        for (uint32_t bi : wanted)
            if (rt.lookup[bi] == requested)
                rt.lookup[bi] = unseen;
    lod::Forest forest{blocksPerAxis, trees, rt.lookup};
    forest.Balance();
    for (auto& t : trees) {
        const auto [slot, address] = resident[rt.lookup[t.block]];
        const auto& root = coarse[t.block];
        if (!address) {
            if (needGround)
                surface.entries[t.block] = uint32_t(patches.size());
            patches.push_back(coarse[t.block]);
            continue;
        }
        if (slot)
            slot->flights |= 1u << flight;
        const auto& b = blocks[t.block];
        t.Leaves([&](unsigned x, unsigned z, unsigned span) {
            unsigned index = lod::Index(x, z, span);
            const auto node = slot ? slot->metrics[index] : lod::Node{b.min.y, b.max.y, 0.f};
            const float size = unit * span;
            const bool atlasEdge =
                blocksPerAxis > 64 &&
                (x == 0 || z == 0 || x + span == lod::Cells || z + span == lod::Cells);
            const float reliefPad = radius > 0.f && span == 1 ? lod::ReliefBound : 0.f;
            const glm::vec2 tb = TerrainTrackBumpPad(tracks);
            const glm::vec3 lo(b.min.x + x * unit,
                               (atlasEdge ? b.min.y : node.lo - kSkirtDepth) - reliefPad - tb.x,
                               b.min.z + z * unit);
            const glm::vec3 hi(
                lo.x + size, (atlasEdge ? b.max.y : node.hi) + reliefPad + tb.y, lo.z + size);
            if (!AabbInFrustum(lo, hi, planes))
                return;
            const unsigned edges = forest.Edges(t, x, z, span);
            const lod::Patch leaf{{lo.x, lo.z, size, slot ? t.morph[index] : 0.f},
                                  address,
                                  (z * lod::Side + x) * lod::Quads,
                                  (slot ? lod::Side : (root.grid | lod::RootPaint)) | (span << 8) |
                                      (edges << 16),
                                  glm::vec4((lo + hi) * 0.5f, glm::length(hi - lo) * 0.5f)};
            const auto first = uint32_t(patches.size());
            const glm::vec3 delta = glm::clamp(eye, lo, hi) - eye;
            patches.push_back(leaf);
            if (span == 1 && glm::dot(delta, delta) < radius * radius &&
                refinements.Add(first,
                                (t.block % blocksPerAxis) * lod::Cells + x,
                                (t.block / blocksPerAxis) * lod::Cells + z)) {
                // A refined record reconstructs child XZ bounds from region.
                // Reuse the unused X component for the actual displacement
                // radius, shared by depth, Main and grounded scatter.
                patches.back().grid |= lod::Refined;
                patches.back().sphere.x = radius;
                patches.back().sphere.w = (hi.y - lo.y) * 0.5f;
            }
            if (needGround)
                surface.Set(t.block, x, z, span, first);
            // Grass addresses the original leaf, even when the first visible
            // subcell is not (0,0). Never multiply blade batches by subdivision.
            if (showDetail && first < patches.size() && grass && ecotopes && !grassVs.empty() &&
                (!waterLevel || hi.y > *waterLevel))
                AppendGrass(grassBatches,
                            farBatches,
                            first,
                            scatterCeiling,
                            desc.scatterRadius,
                            lo,
                            hi,
                            eye,
                            planes);
        });
    }
    for (unsigned i = 0; i < refinements.count; ++i)
        patches[refinements.parents[i]].grid |= refinements.Boundary(i) << 20;
    rt.peakSubcells = std::max(rt.peakSubcells, refinements.count * lod::Refinements::Children);
    // Front-to-back near scatter. Each record carries the cell seed and
    // site ordinal, so sorting changes neither placement nor layer budgets.
    // Keep the fine-only prefix and far suffix separate.
    if (grassBatches.size() > 1) {
        std::array<uint32_t, 64> offsets{};
        const auto band = [&](const GrassBatch& b) {
            const auto& r = patches[b.patch].region;
            const float dx = r.x + (float(b.cell & 15u) + .5f) * (r.z / 16.f) - eye.x;
            const float dz = r.y + (float((b.cell >> 4) & 15u) + .5f) * (r.z / 16.f) - eye.z;
            return uint32_t(std::min(63.f, std::sqrt(dx * dx + dz * dz) * .5f));
        };
        for (const auto& b : grassBatches)
            ++offsets[band(b)];
        uint32_t start = 0;
        for (auto& count : offsets) {
            const uint32_t size = count;
            count = start;
            start += size;
        }
        std::vector<GrassBatch> sorted(grassBatches.size());
        for (const auto& b : grassBatches)
            sorted[offsets[band(b)]++] = b;
        grassBatches.swap(sorted);
    }
    const auto groundBatches = uint32_t(grassBatches.size());
    const auto tail = std::min(farBatches.size(), GrassCapacity - grassBatches.size());
    grassBatches.insert(grassBatches.end(), farBatches.begin(), farBatches.begin() + tail);
    const auto rivers =
        showWater && water.riversEnabled ? water.Rivers() : std::span<const tour::RiverSegment>{};
    if (patches.empty()) {
        for (auto& group : geometry.lodBlocks)
            group.clear();
        if (rivers.empty() && !geometry.shorelineAddress && windVolumes.Empty())
            return;
    }
    // Append the ribbon stream to this flight's patch allocation. Main
    // already declares its vertex read, and growing one flight never
    // changes the capacity or addresses still in use by another.
    // Keep an aligned, compact list for GPU spray after the full ribbon
    // stream. Only the active IDs are copied, even on a large river network.
    auto riverBytes = [](size_t count) {
        return count * sizeof(tour::RiverSegment) + ((count * sizeof(uint32_t) + 15) & ~size_t(15));
    };
    // A view with procedural detail disabled publishes a null lookup.
    // Keep this flight's capacity and the track offset stable across that
    // switch. Shrinking here would retire both patch and indirect buffers.
    if (dst.capacity < patches.size() || dst.riverCapacity < rivers.size() ||
        dst.lookupCapacityBytes < lookupBytes || (tracks && !dst.trackCache)) {
        size_t count = std::bit_ceil(std::max({size_t(512), patches.size(), dst.capacity}));
        const size_t riverCapacity = std::max(dst.riverCapacity, rivers.size());
        const size_t lookupCapacity = std::max(dst.lookupCapacityBytes, lookupBytes);
        auto next = ctx.CreateBuffer(
            count * sizeof(lod::Patch) + GrassBytes + riverBytes(riverCapacity) + SurfaceBytes +
                sizeof(windVolumes) + lookupCapacity + (tracks ? tour::TerrainTracks::Bytes : 0),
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
        dst.lookupCapacityBytes = lookupCapacity;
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
    size_t cursor = dst.capacity * sizeof(lod::Patch) + GrassBytes + riverBytes(dst.riverCapacity);
    auto upload = [&](const void* data, size_t bytes) {
        const auto address = geometry.address + cursor;
        ctx.UploadDataToBuffer(dst.patches,
                               data,
                               bytes,
                               GroundStages() | PipelineStageBit_Compute,
                               AccessFlags::ShaderRead,
                               0,
                               cursor);
        cursor += bytes;
        return address;
    };
    if (!windVolumes.Empty())
        geometry.windAddress = upload(&windVolumes, windVolumes.Bytes());
    if (geometry.shorelineAddress) {
        // Keep active layers contiguous. Both the ribbon draw and spray
        // consume these exact evaluated rows, including live graph edits.
        for (size_t i = 0; i < layers.foamCount; ++i) {
            const auto& layer = layers.foam[i];
            if (layer.shape.w > 0 && layer.CandidatesPerBatch())
                geometry.foamDraws[geometry.foamCount++] = upload(&layer, sizeof(layer));
        }
        // Standalone WaveSpray keeps its original contour emitter. An
        // authored ribbon with all layers muted must remain silent.
        if (waveSpray &&
            (!layers.foamCount || (geometry.foamCount && frameUniforms && rt.rootAddress))) {
            const auto& meta = hfield.meta;
            const lod::ShoreSpray spray{geometry.shorelineAddress,
                                        rt.rootAddress,
                                        geometry.foamCount ? geometry.foamDraws[0] : 0,
                                        frameUniforms,
                                        geometry.foamCount,
                                        blocksPerAxis,
                                        atlasSlot,
                                        rivers.empty() ? UINT32_MAX : rt.riverHeightSlot,
                                        {meta.originX, meta.originZ},
                                        1.f / meta.worldSize,
                                        meta.baseY,
                                        meta.range,
                                        tracks ? tracks->snowLine : 0.f,
                                        surfaceWind};
            geometry.shoreSprayAddress = upload(&spray, sizeof(spray));
        }
    }
    // A conservative bound avoids paying extra scatter strata across
    // the whole island. The shader samples the actual bank at each root.
    const bool nearRiver =
        !grassBatches.empty() && rt.riverHeightSlot != UINT32_MAX &&
        std::any_of(rivers.begin(), rivers.end(), [&](const auto& segment) {
            const auto& a = segment.start;
            const auto& b = segment.end;
            const float margin =
                desc.scatterRadius + hfield.meta.worldSize / tour::terrain_surfaces::RiverAtlas;
            const float dx = std::max(std::abs(a.acrossX), std::abs(b.acrossX)) + margin;
            const float dz = std::max(std::abs(a.acrossZ), std::abs(b.acrossZ)) + margin;
            return eye.x >= std::min(a.x, b.x) - dx && eye.x <= std::max(a.x, b.x) + dx &&
                   eye.z >= std::min(a.z, b.z) - dz && eye.z <= std::max(a.z, b.z) + dz;
        });
    if (!grassBatches.empty())
        for (size_t i = 0; i < layers.meshCount; ++i) {
            const auto& mesh = layers.meshes[i];
            auto layerData = mesh.layer;
            if (mesh.geometry && !nearRiver)
                layerData.shape.z = 0.f;
            // The tidal band ends 4.4 m above the ocean. Outside the
            // scatter radius its extra strata would all be rejected.
            if (mesh.geometry &&
                (!geometry.ocean || std::abs(eye.y - *waterLevel) > desc.scatterRadius + 5.f))
                layerData.ClearShoreBoost();
            const bool folded = layerData.GroundCards();
            const bool grassCards = !mesh.geometry && !folded && rt.grassSlot != UINT32_MAX;
            const auto count =
                grassCards ? mesh.PrepareGrassCards(layerData) : layerData.CandidatesPerBatch();
            if (!count)
                continue;
            if (folded && (!groundBatches || rt.groundCardSlot == UINT32_MAX ||
                           eye.y < mesh.floor - desc.scatterRadius ||
                           eye.y > layerData.shape.w + desc.scatterRadius))
                continue;
            const auto address = upload(&layerData, sizeof(layerData));
            if (folded) {
                const glm::vec4 settings{mesh.patchiness, mesh.floor, 0.f, 0.f};
                upload(&settings, sizeof(settings));
            }
            if (mesh.geometry) {
                const auto& v = mesh.geometry->vertices;
                upload(v.data(), v.size() * sizeof(tour::SurfaceMesh::Vertex));
            }
            const bool cards = folded || grassCards;
            uint32_t surfaceTexture = cards ? rt.grassSlot : UINT32_MAX;
            if (folded)
                surfaceTexture = rt.groundCardSlot | 0xffff0000u; // RGBA includes coverage mips
            if (mesh.geometry && rt.overviewSlot != UINT32_MAX) {
                const int layer = mesh.geometry->terrainMaterial;
                if (layer >= 0 && size_t(layer) < rt.reliefSlots.size())
                    surfaceTexture = rt.reliefSlots[layer];
            }
            geometry.meshDraws[geometry.meshCount++] = {
                address,
                mesh.geometry ? uint32_t(mesh.geometry->vertices.size())
                : cards       ? 12u
                              : 15u,
                folded ? (count + 1u) / 2u : count,
                surfaceTexture,
                mesh.siteSeed,
                folded ? groundBatches : uint32_t(grassBatches.size())};
        }
    if (needGround && !patches.empty()) {
        const auto& meta = hfield.meta;
        const lod::Grounding header{geometry.address,
                                    blocksPerAxis,
                                    atlasSlot,
                                    {meta.originX, meta.originZ},
                                    meta.gBlock,
                                    1.f / meta.worldSize,
                                    meta.baseY,
                                    meta.range,
                                    rt.crownSlot,
                                    rt.crownRange};
        geometry.surfaceLookup = upload(&header, sizeof(header));
        if (terrainDrift && !rivers.empty())
            geometry.driftRiverAtlas = rt.riverHeightSlot;
        upload(surface.entries.data(), surface.entries.size() * sizeof(uint32_t));
    }
    if (tracks) {
        if (dst.trackOwner.lock() != tracks) {
            *dst.trackCache = {};
            dst.trackOwner = tracks;
        }
        const size_t base = dst.capacity * sizeof(lod::Patch) + GrassBytes +
                            riverBytes(dst.riverCapacity) + SurfaceBytes + sizeof(windVolumes) +
                            dst.lookupCapacityBytes;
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
        if (rt.snowSlots != UINT32_MAX && tracks->snowLine > 0.f)
            geometry.powderContact = (rt.snowSlots & 65535u) | (((rt.tileSizes >> 8u) & 3u) << 16u);
    }
    if (!rivers.empty()) {
        const size_t offset = dst.capacity * sizeof(lod::Patch) + GrassBytes;
        ctx.UploadDataToBuffer(dst.patches,
                               water.RiverUploads().data(),
                               water.RiverUploads().size_bytes(),
                               PipelineStageBit_Vertex | PipelineStageBit_Compute,
                               AccessFlags::ShaderRead,
                               0,
                               offset);
        geometry.riverAddress = geometry.address + offset;
        geometry.riverCount = uint32_t(rivers.size());
        tour::terrain_rivers::LakeReceiver lake;
        const bool available = geometry.wetBlocks.empty() || geometry.waterBehindRidge;
        for (uint32_t i = 0; i < geometry.riverCount; ++i) {
            if (tour::terrain_rivers::NearRapid(rivers[i], eye.x, eye.y, eye.z))
                geometry.rapidSegments.push_back(i);
            // A glimpse of distant sea between peaks must not steal
            // the lake's reflection as the camera turns on a high bank.
            const float y = rivers[i].start.y;
            if (available || !waterLevel ||
                y - *waterLevel >= tour::terrain_rivers::LakeReceiver::Radius) {
                lake.Consider(
                    rivers[i], eye.x, eye.y, eye.z, [&](float x0, float z0, float x1, float z1) {
                        return AabbInFrustum({x0, y, z0}, {x1, y, z1}, planes);
                    });
            }
        }
        if (riverSpray && geometry.surfaceLookup && !geometry.rapidSegments.empty()) {
            const size_t start = offset + dst.riverCapacity * sizeof(tour::RiverSegment);
            geometry.rapidAddress = geometry.address + start;
            ctx.UploadDataToBuffer(dst.patches,
                                   geometry.rapidSegments.data(),
                                   sizeof(uint32_t) * geometry.rapidSegments.size(),
                                   PipelineStageBit_Compute,
                                   AccessFlags::ShaderRead,
                                   0,
                                   start);
        }
        geometry.lakeMirrorLevel = lake.level;
        geometry.lakeMirrorWeight = lake.weight;
    }
    if (!grassBatches.empty()) {
        const size_t offset = dst.capacity * sizeof(lod::Patch);
        const GrassGround ground{rt.reliefSlots,
                                 rt.snowSlots,
                                 rt.plantGrid | (rt.roadSlot << 16u),
                                 geometry.trackAddress,
                                 rt.plantMargins};
        ctx.UploadDataToBuffer(dst.patches,
                               &ground,
                               sizeof(ground),
                               GroundStages(),
                               AccessFlags::ShaderRead,
                               0,
                               offset);
        ctx.UploadDataToBuffer(dst.patches,
                               grassBatches.data(),
                               grassBatches.size() * sizeof(GrassBatch),
                               GroundStages(),
                               AccessFlags::ShaderRead,
                               0,
                               offset + sizeof(ground));
        geometry.grassAddress = geometry.address + offset;
        geometry.grassCount = uint32_t(grassBatches.size()) * 64;
    }
}

bool TerrainField::UsesScatterMesh(const tour::TerrainGeometry& geometry) const {
    // All layers share a pipeline in both camera passes. A single oversized
    // dispatch sends the complete stream through the vertex shader.
    if (!ScatterMeshReady() || !geometry.meshCount)
        return false;
    const auto layers = std::span(geometry.meshDraws).first(geometry.meshCount);
    const auto& limits = GetMeshShaderLimits();
    return std::ranges::all_of(layers, [&](const auto& layer) { return layer.Fits(limits); });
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
                                    uint32_t waterReflection,
                                    const smvk::Shader* wireFragment) {
    if (!valid || blocks.empty() || !detail || indexBuffer.empty())
        return 0;
    const bool reflection = pass == tour::TerrainPass::Reflection;
    ShaderProgram* nearShader = &program;
    ShaderProgram* farShader = &farProgram;
    switch (pass) {
    case tour::TerrainPass::Main:
        if (!ShadersValid())
            return 0;
        // Solid-color debug (TOURMALINE_TERRAIN_SOLID=1): uniform gray,
        // same VS/displacement, no shading — reveals culling holes.
        if (solid && solidProgram.shaderCount == 2 && farSolidProgram.shaderCount == 2) {
            nearShader = &solidProgram;
            farShader = &farSolidProgram;
        }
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
    // Visibility only controls drawing water. With an ocean but no wet
    // tiles in view, Main draws a plane while the G-buffer does not.
    // Using that decision for displacement breaks the equal-depth replay.
    const bool plane = waterLevel && (geometry.ocean || !wetBlocks.empty());
    const bool waterDepth = pass == tour::TerrainPass::Depth;
    const bool water = (pass == tour::TerrainPass::Main || waterDepth) &&
                       waterProgram.shaderCount == 2 && (plane || geometry.riverCount);
    if (!geometry.HasGround() && !water)
        return 0;

    // Shared tail words (atlas + world mapping + shadow mode).
    TerrainBlockPush tail(waterLevel);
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
    tail.ecotopes = ((ecotopes || detail->overviewSlot != UINT32_MAX) ? (basalt ? 2u : 1u) : 0u) |
                    (detail->tileSizes << 8u);
    tail.blockSize = hfield.meta.gBlock;
    tail.blocksPerAxis = blocksPerAxis;
    tail.invAtlasRes = 1.0f / static_cast<float>(atlasRes);
    // The pixel shader routes this slot to either the level ribbon or the
    // main plane. A ribbon can have a mirror even without a water plane.
    if (water)
        tail.waterReflection = waterReflection;

    struct SurfacePush {
        uint64_t layer, wind;
        uint32_t candidatesAndSeed;
        float snow;
        glm::vec2 flow;
    };
    static_assert(sizeof(SurfacePush) == 32 && offsetof(SurfacePush, flow) == 24);
    const auto pushLayer = [&](uint64_t layer, uint32_t candidatesAndSeed) {
        SurfacePush params{layer,
                           geometry.windAddress,
                           candidatesAndSeed,
                           tracks ? tracks->snowLine : 0.f,
                           surfaceWind};
        cmd.PushConstants(32, sizeof(params), &params, ShaderStage::All);
    };
    // All surface programs share the frame address, including task/mesh grass.
    // Replace only the color stage so patch selection and vertex positions match Z.
    const bool wire = pass == tour::TerrainPass::Main && wireFragment;
    ShaderProgram lineProgram;
    const auto surface = [&](ShaderProgram& program) -> ShaderProgram& {
        if (!wire)
            return program;
        lineProgram = program;
        lineProgram.shaders[lineProgram.shaderCount - 1] = *wireFragment;
        return lineProgram;
    };
    const auto rasterFor = [&](CullMode cull) {
        return RasterSettings{.polygonMode = wire ? PolygonMode::Line : PolygonMode::Fill,
                              .cullMode = wire ? CullMode::None : cull};
    };
    uint32_t drawn = 0;
    // The scene pc rides every bind: pushed AFTER each pipeline bind so
    // the draws never depend on a prior push in the pass. The terrain
    // tail overlays bytes [192, 256) after it.
    // Opaque terrain does not use the transparency word. Water shares
    // that gravel pair for refraction, but only its draws need the mirror.
    auto terrainPush = push;
    terrainPush.pad_pc = detail->bankSlots;
    auto groundTail = tail;
    groundTail.waterReflection = geometry.riverCount ? detail->riverHeightSlot : UINT32_MAX;
    const auto pushPcTail = [&](bool waterDraw) {
        cmd.PushConstants(0, sizeof(terrainPush), &terrainPush, ShaderStage::All);
        cmd.PushConstants(kTerrainPushOffset,
                          sizeof(TerrainBlockPush),
                          waterDraw ? &tail : &groundTail,
                          ShaderStage::All);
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
        cmd.BindRenderPipeline(waterDepth ? depthOnly : surface(waterProgram),
                               ::tour::Empty,
                               depth,
                               stencil,
                               blend,
                               msaa,
                               rasterFor(CullMode::None));
        pushPcTail(true);
        struct WaterHeader {
            uint64_t roots;
            float mirrorLevel;
            uint32_t mirrorWeightAndOcean;
            uint32_t cells, model;
            uint64_t rivers;
        };
        static_assert(sizeof(WaterHeader) == 32 && offsetof(WaterHeader, mirrorLevel) == 8 &&
                      offsetof(WaterHeader, cells) == 16 && offsetof(WaterHeader, rivers) == 24);
        const uint32_t cells = spatialWater ? detail->waterCells : 0u;
        // The contour draw overwrites bytes 32..47 with its own addresses.
        static_assert(sizeof(alpineWater) == 16);
        cmd.PushConstants(32, sizeof(alpineWater), &alpineWater, ShaderStage::All);
        cmd.PushConstants(48, sizeof(waves), &waves, ShaderStage::All);
        // Plane and ribbon keep identical wave controls. Their pixel shader
        // reads the otherwise unused draw pointer lane as two scalar words.
        // Weight is non-negative, so its sign bit can mark an ocean outlet.
        const uint32_t mirrorBits =
            (glm::floatBitsToUint(geometry.lakeMirrorWeight) & 0x7fffffffu) |
            (plane && geometry.ocean ? 0x80000000u : 0u);
        WaterHeader waterHeader{detail->rootAddress,
                                geometry.lakeMirrorLevel,
                                mirrorBits,
                                cells,
                                geometry.ocean ? 1u : 0u,
                                0};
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
            waterHeader.cells |= (tour::terrain_rivers::RapidAcross << 16) |
                                 (tour::terrain_rivers::RapidAlong << 24);
            cmd.PushConstants(0, sizeof(waterHeader), &waterHeader, ShaderStage::All);
            // Both depth and colour see the same ordered runs. Reserve
            // vertex IDs 0..5 for the simple two-triangle ribbon.
            if (!cells && !geometry.rapidSegments.empty())
                cmd.BindIndexBuffer(indexBuffer, 0);
            uint32_t next = 0;
            forEachRun(geometry.rapidSegments, [&](uint32_t base, uint32_t count) {
                if (base > next)
                    cmd.Draw(6, base - next, 0, next);
                cmd.DrawIndexed(
                    tour::terrain_rivers::RapidIndexCount, count, detail->rapidFirst, 6, base);
                next = base + count;
            });
            if (next < geometry.riverCount)
                cmd.Draw(6, geometry.riverCount - next, 0, next);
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
        const auto groundDepth = wire ? depth : geometry.GroundDepth(pass, solid, depth);
        const uint64_t address = geometry.address ? geometry.address : detail->rootAddress;
        const bool indirect = pass == tour::TerrainPass::Main && geometry.drawAddress != 0;
        const uint32_t groups = (geometry.refinements.Instances(geometry.count) + 63u) / 64u;
        struct Header {
            uint64_t patches, draws;
            uint32_t firstVisible, surfaceMode;
            uint64_t batches;
            std::array<uint32_t, 4> reliefSlots{};
            uint32_t reliefModeAndView = 0; // mode, editor overlay, uint16 soil
            uint32_t snowSlots = UINT32_MAX;
            uint32_t overviewSlot = UINT32_MAX;
            uint32_t screenVisibility = UINT32_MAX;
        };
        static_assert(sizeof(Header) == 64 && offsetof(Header, batches) == 24 &&
                      offsetof(Header, reliefSlots) == 32 &&
                      offsetof(Header, reliefModeAndView) == 48 &&
                      offsetof(Header, snowSlots) == 52);
        const Header header{
            address,
            indirect ? geometry.drawAddress : 0,
            indirect ? 5u * groups : 0u,
            pass == tour::TerrainPass::Main || reflection ? canopyArea : 0u,
            geometry.trackAddress,
            detail->reliefSlots,
            (detail->reliefReady ? reliefMode : 0u) | (detail->soilSlot << 16u) |
                (pass == tour::TerrainPass::Main ? uint32_t(channelView) << 8u : 0u),
            detail->snowSlots,
            detail->overviewSlot | (detail->roadSlot << 16u),
            // The MatCap inspection branch exits before lighting. Reuse its
            // screen visibility word without changing the push constant ABI.
            pass != tour::TerrainPass::Main                   ? UINT32_MAX
            : channelView == tour::TerrainChannelView::MatCap ? matCap.Pack()
                                                              : geometry.screenVisibility};
        const bool profile = geometry.profileDraws && !reflection;
        const bool main = pass == tour::TerrainPass::Main;
        const auto scatterTimer = main ? kGpuStageScatterMain : kGpuStageScatterDepth;
        const auto groundTimer = main ? kGpuStageGroundMain : kGpuStageGroundDepth;
        const auto drawScatter = [&] {
            if (!reflection && geometry.grassCount && geometry.meshCount && !grassVs.empty()) {
                if (profile)
                    cmd.WriteStageTimestamp(scatterTimer, true);
                const auto layers = std::span(geometry.meshDraws).first(geometry.meshCount);
                const bool tasks = UsesScatterMesh(geometry);
                ShaderProgram blades{};
                if (tasks) {
                    blades.shaders[0] = {
                        .module = grassTask, .entryPoint = "mainAS", .stage = ShaderStage::Task};
                    blades.shaders[1] = {
                        .module = grassMesh, .entryPoint = "mainMS", .stage = ShaderStage::Mesh};
                    blades.shaderCount = 2;
                } else {
                    blades.shaders[0] = {
                        .module = grassVs, .entryPoint = "mainVS", .stage = ShaderStage::Vertex};
                    blades.shaderCount = 1;
                }
                auto fragment = shader.shaders[1];
                if (pass == tour::TerrainPass::Gbuffer)
                    fragment.module = scatterGbufferPs;
                if (pass == tour::TerrainPass::Main && !solid)
                    fragment.module = scatterLitPs;
                blades.shaders[blades.shaderCount++] = fragment;
                cmd.BindRenderPipeline(surface(blades),
                                       ::tour::Empty,
                                       groundDepth,
                                       stencil,
                                       blend,
                                       msaa,
                                       rasterFor(CullMode::None));
                pushPcTail(false);
                const Header bladeHeader{address, 0, 0, 1, geometry.grassAddress};
                cmd.PushConstants(0, sizeof(bladeHeader), &bladeHeader, ShaderStage::All);
                for (const auto& mesh : layers) {
                    if (!mesh.Sites())
                        continue;
                    if (tasks) {
                        // The terrain draw pointer is unused for scatter. Pass
                        // exact tail bounds beside the unchanged texture slot.
                        const uint32_t stream[] = {
                            mesh.Sites(), mesh.vertices, mesh.surfaceTexture};
                        static_assert(offsetof(Header, draws) == 8 &&
                                      offsetof(Header, firstVisible) == 16);
                        cmd.PushConstants(
                            offsetof(Header, draws), sizeof(stream), stream, ShaderStage::All);
                    } else {
                        cmd.PushConstants(offsetof(Header, firstVisible),
                                          sizeof(mesh.surfaceTexture),
                                          &mesh.surfaceTexture,
                                          ShaderStage::All);
                    }
                    // At most 64 lanes. The upper 24 bits hold the graph seed.
                    pushLayer(mesh.address, mesh.candidates | (mesh.siteSeed << 8u));
                    if (tasks)
                        cmd.DrawMeshTasks(mesh.TaskGroups(), 1, 1);
                    else
                        cmd.Draw(mesh.vertices, mesh.Sites(), 0, 0);
                    ++drawn;
                }
                if (profile)
                    cmd.WriteStageTimestamp(scatterTimer, false);
            }
        };
        // Resolve front-to-back cutouts before evaluating expensive ground
        // parallax behind them. Main tests against the same primed depth.
        const bool scatterFirst = pass == tour::TerrainPass::Gbuffer;
        if (scatterFirst)
            drawScatter();
        if (profile)
            cmd.WriteStageTimestamp(groundTimer, true);
        cmd.BindRenderPipeline(surface(shader),
                               ::tour::Empty,
                               groundDepth,
                               stencil,
                               blend,
                               msaa,
                               rasterFor(reflection ? CullMode::Front : CullMode::Back));
        pushPcTail(false);
        cmd.PushConstants(0, sizeof(header), &header, ShaderStage::All);
        if (geometry.address) {
            if (indirect) {
                cmd.DrawIndexedIndirect(geometry.draws, 0, groups, 5 * sizeof(uint32_t));
                ++drawn;
            } else {
                geometry.refinements.DrawRanges(geometry.count, [&](uint32_t base, uint32_t count) {
                    cmd.DrawIndexed(tour::terrain_lod::PatchIndices, count, 0, 0, base);
                    ++drawn;
                });
            }
        } else {
            for (const auto& group : lodBlocks)
                forEachRun(group, [&](uint32_t base, uint32_t count) {
                    cmd.DrawIndexed(tour::terrain_lod::PatchIndices, count, 0, 0, base);
                    ++drawn;
                });
        }
        if (profile)
            cmd.WriteStageTimestamp(groundTimer, false);
        if (!scatterFirst)
            drawScatter();
    }
    if (water && !waterFirst)
        drawWater();
    // Local contact ribbons sit on top of opaque ocean. Draw only in
    // Main after both surfaces and preserve the original ocean depth.
    if (water && !waterDepth && geometry.foamCount) {
        auto overlay = depth;
        overlay.writeEnable = false;
        cmd.BindRenderPipeline(surface(waterProgram),
                               ::tour::Empty,
                               overlay,
                               stencil,
                               BlendSettings::AlphaBlend(),
                               msaa,
                               rasterFor(CullMode::None));
        pushPcTail(true);
        constexpr uint32_t grid = tour::terrain_lod::ShoreCells |
                                  (tour::terrain_rivers::ShoreAlong << 16u) |
                                  (tour::terrain_rivers::ShoreAcross << 24u);
        const uint32_t swash[] = {grid, 3};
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
