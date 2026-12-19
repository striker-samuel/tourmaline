// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/App/world.h>
#include <Engine/Renderer/SurfaceCompressionGpu.h>
#include <Engine/Renderer/geometry_upload.h>
#include <Engine/Renderer/vertex_layouts.h>
#include <Engine/Rendergraph/renderer.h>
#include <Engine/Rendergraph/terrain.h>
#include <Engine/Utils/shader_library.h>
#include <cstring>

namespace tour {
namespace {
struct CompressPush {
    uint64_t history, destination, contacts;
    uint32_t side, count;
    float spacing;
    uint32_t clear;
    uint64_t positions;
    uint32_t baseVertex, mapped;
    uint64_t atlas;
};
struct VertexTail {
    uint64_t depths, previous;
    glm::vec4 originSpacing;
    uint32_t side, projection, velocity, reserved;
};
static_assert(sizeof(CompressPush) == 64 && offsetof(CompressPush, atlas) == 56 &&
              offsetof(CompressPush, positions) == 40 && offsetof(CompressPush, contacts) == 16 &&
              offsetof(CompressPush, side) == 24 && offsetof(CompressPush, spacing) == 32);
static_assert(sizeof(VertexTail) == 48 && offsetof(VertexTail, originSpacing) == 16 &&
              offsetof(VertexTail, side) == 32 && offsetof(VertexTail, velocity) == 40);
static_assert(sizeof(glm::vec4) == 16);
static_assert(offsetof(IRenderer::PushConstants, prevModel) == 192);
static_assert(SurfaceCompression::MaxSide == 1024 && SurfaceCompression::MaxStamps == 64);

struct WriterFrame {
    smvk::ShaderProgram* program;
    CompressPush push;
};
void RecordWriter(smvk::CommandBuffer& cmd,
                  const smvk::FrameContext& fc,
                  const smvk::PassData& data) {
    const auto& f = fc.rg->FrameData().Get<WriterFrame>(data.frameSlot);
    cmd.BindComputePipeline(*f.program);
    cmd.PushConstants(0, sizeof(f.push), &f.push, smvk::ShaderStage::Compute);
    const auto groups = (f.push.side + 7) / 8;
    if (f.push.positions)
        cmd.BeginRayGeometryUpdate();
    cmd.Dispatch(groups, groups, 1);
    if (f.push.positions)
        cmd.RefitRayGeometry(f.push.baseVertex);
}
smvk::BufferSyncRequest Access(smvk::PipelineStage stage, smvk::AccessFlags access) {
    smvk::BufferSyncRequest r{};
    r.barrierMasks.stageMask = stage;
    r.barrierMasks.accessMask = access;
    return r;
}
} // namespace

// One immutable upload per palette revision across patches and camera views.
struct StampPaletteStorage {
    smvk::Holder<smvk::BufferHandle> pixels;
    const smvk::ResourceManager* device = nullptr;
    size_t bytes = 0;
    static std::shared_ptr<StampPaletteStorage> Acquire(smvk::ResourceManager& ctx,
                                                        const StampPalette& palette) {
        auto atlas = palette.storage_.lock();
        if (!atlas || atlas->bytes != palette.SizeBytes() || atlas->device != &ctx) {
            atlas = std::make_shared<StampPaletteStorage>();
            atlas->bytes = palette.SizeBytes();
            atlas->device = &ctx;
            atlas->pixels =
                ctx.CreateBuffer(atlas->bytes, smvk::BufferType_Storage, "Stamp palette");
            if (atlas->pixels.empty() || !ctx.GetBufferDeviceAddress(atlas->pixels))
                return {};
            ctx.UploadDataToBuffer(atlas->pixels,
                                   palette.atlas_.data(),
                                   atlas->bytes,
                                   smvk::PipelineStageBit_Compute | smvk::PipelineStageBit_Fragment,
                                   smvk::AccessFlags::ShaderRead);
            palette.storage_ = atlas;
        }
        return atlas;
    }
};

size_t StampDecalView::Append(smvk::ResourceManager& ctx,
                              smvk::RenderGraph& graph,
                              const StampDecals* layer,
                              std::span<smvk::ForwardPlusDecal> out) {
    auto atlas = layer && layer->Count() && !out.empty()
                     ? StampPaletteStorage::Acquire(ctx, *layer->palette_)
                     : nullptr;
    if (atlas_ != atlas) {
        if (!logical_.empty())
            graph.FreeBuffer(logical_);
        logical_ = {};
        atlas_ = atlas;
    }
    if (!atlas_)
        return 0;
    if (logical_.empty())
        logical_ = graph.AddExternalBuffer(atlas_->pixels, "Stamp decal palette");
    if (logical_.empty())
        return 0;
    const auto address = ctx.GetBufferDeviceAddress(atlas_->pixels);
    const size_t skip = layer->Count() > out.size() ? layer->Count() - out.size() : 0;
    size_t ordinal = 0, count = 0;
    layer->ForEach([&](const StampDecals::Entry& e) {
        if (ordinal++ < skip)
            return;
        const auto& map = layer->palette_->maps_[e.slot];
        const auto& style = e.style;
        const int flags = smvk::kDecalFlag_Pressure |
                          (style.relief == StampRelief::Parallax ? smvk::kDecalFlag_Parallax : 0);
        // Preserve the full address as integer bits. Pressure decals never
        // access the conventional albedo, normal or emissive channels.
        auto d = smvk::MakeDecal(e.centre,
                                 -e.normal,
                                 -e.forward,
                                 {e.size * .5f, style.reach},
                                 int32_t(address),
                                 int32_t(address >> 32),
                                 flags,
                                 std::min(style.opacity, 1.f),
                                 style.tint,
                                 0.f,
                                 glm::vec3(0),
                                 style.normalStrength,
                                 std::clamp(style.roughness, .04f, 1.f),
                                 0.f,
                                 .65f,
                                 0.f);
        if (e.mirror)
            d.xform0 = -d.xform0;
        d.material.w = int32_t(map.width | (map.height << 16));
        d.emissive = {float(map.first), e.depth, 0, 0};
        std::construct_at(out.data() + count++, d);
    });
    return count;
}

void StampDecalView::Hint(smvk::RenderPass& pass) const {
    if (!logical_.empty())
        pass.AddBufferHint(logical_,
                           Access(smvk::PipelineStageBit_Fragment, smvk::AccessFlags::ShaderRead));
}

// Both physical buffers live across flights. All writes and all vertex reads
// use the graphics queue. The imported buffer timeline orders each overwrite
// after its last readers, including the previous-position reader.
struct SurfaceCompressionStorage {
    smvk::Holder<smvk::BufferHandle> fields[2], indices;
    struct Publication {
        uint64_t version = 0, epoch = 0;
        uint32_t slot = 0;
    } published, pending;
    std::shared_ptr<const bool> receipt;
    uint32_t indexCount = 0;
    smvk::ResourceManager* device = nullptr;
    smvk::StaticMeshAllocation allocation{};
    uint64_t positions = 0;
    bool rayDirty = false;
    bool mesh = false;
    ~SurfaceCompressionStorage() {
        if (allocation.vertexAllocation)
            smvk::DeferFreeStaticMeshRanges(
                device, allocation.vertexAllocation, allocation.indexAllocation, 0);
    }

    static std::vector<uint32_t> Grid(uint32_t n) {
        const uint32_t stride = n + 2;
        std::vector<uint32_t> grid;
        grid.reserve(6 * (n + 1) * (n + 1));
        for (uint32_t z = 0; z <= n; ++z)
            for (uint32_t x = 0; x <= n; ++x) {
                const uint32_t i = z * stride + x;
                grid.insert(grid.end(), {i, i + stride, i + 1, i + 1, i + stride, i + stride + 1});
            }
        return grid;
    }
    bool AllocateRay(const SurfaceCompression& patch) {
        if (positions)
            return true;
        auto& heap = smvk::staticVertexFmtHeap;
        if (!heap.m_staticVertexBlock.Valid() || !heap.m_staticIndexBlock.Valid())
            return false;
        const auto n = patch.Surface().texels;
        const auto count = (n + 2) * (n + 2);
        const auto addr = device->GetBufferDeviceAddress(heap.m_staticVertexPosBuffer);
        if (!addr)
            return false;
        std::vector<glm::vec3> vertices;
        static_assert(sizeof(glm::vec3) == 12);
        vertices.reserve(count);
        for (uint32_t z = 0; z <= n + 1; ++z)
            for (uint32_t x = 0; x <= n + 1; ++x)
                vertices.push_back(patch.LocalVertex(x, z));
        const auto grid = Grid(n);
        auto& a = allocation;
        a.vertexAllocation = heap.m_staticVertexBlock.Allocate(count, 4, a.vertexBase);
        if (!a.vertexAllocation)
            return false;
        a.indexAllocation = heap.m_staticIndexBlock.Allocate(grid.size() * 4, 4, a.indexByteOffset);
        if (!a.indexAllocation) {
            smvk::FreeStaticMeshRangesNow(a.vertexAllocation, 0, 0);
            a = {};
            return false;
        }
        device->UploadDataToBuffer(heap.m_staticVertexPosBuffer,
                                   vertices.data(),
                                   vertices.size() * 12,
                                   smvk::PipelineStageBit_Compute,
                                   smvk::AccessFlags::ShaderRead,
                                   0,
                                   a.vertexBase * 12);
        device->UploadDataToBuffer(heap.m_staticIndexBuffer,
                                   grid.data(),
                                   grid.size() * 4,
                                   smvk::PipelineStageBit_Compute,
                                   smvk::AccessFlags::ShaderRead,
                                   0,
                                   a.indexByteOffset);
        positions = addr + a.vertexBase * 12;
        rayDirty = true;
        return true;
    }

    bool Allocate(smvk::ResourceManager& ctx, const SurfaceCompressionDesc& desc) {
        const auto n = desc.texels;
        const auto tiles = (n + 7u) / 8u;
        for (auto& field : fields) {
            field = ctx.CreateBuffer((size_t(n) * n + tiles * tiles) * sizeof(float),
                                     smvk::BufferType_Storage,
                                     "Surface compression");
            if (field.empty() || !ctx.GetBufferDeviceAddress(field))
                return false;
        }
        device = &ctx;
        if (desc.tessellation == SurfaceTessellation::Terrain)
            return true;
        mesh =
            desc.tessellation == SurfaceTessellation::AdaptiveMesh && smvk::SupportsMeshShaders();
        if (mesh)
            return true;
        // Shared vertices at texel centres plus a zero-depth perimeter.
        auto grid = Grid(n);
        indexCount = uint32_t(grid.size());
        const auto bytes = grid.size() * sizeof(uint32_t);
        indices = ctx.CreateBuffer(bytes, smvk::BufferType_Index, "Compression grid");
        if (indices.empty())
            return false;
        ctx.UploadDataToBuffer(indices,
                               grid.data(),
                               bytes,
                               smvk::PipelineStageBit_Vertex,
                               smvk::AccessFlags::IndexRead);
        return true;
    }
};

struct CompressionPrograms {
    smvk::Holder<smvk::ShaderModuleHandle> vs_, ms_, cs_, motion_, mirror_;
    smvk::ShaderProgram writer_, depth_, velocity_;
    bool InitPrograms(smvk::ResourceManager& ctx) {
        if (writer_.shaderCount)
            return true;
        cs_ = ctx.CreateShaderModule(tour::Read("content/shaders/surface_compress.cs.hlsl.spv"),
                                     "SurfaceCompress");
        vs_ =
            ctx.CreateShaderModule(tour::Read("content/shaders/surface_compression.vert.hlsl.spv"),
                                   "SurfaceCompressionVS");
        motion_ = ctx.CreateShaderModule(tour::Read("content/shaders/surface_motion.frag.hlsl.spv"),
                                         "SurfaceMotionFS");
        if (cs_.empty() || vs_.empty() || motion_.empty())
            return false;
        const smvk::Shader cs{
            .module = cs_, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        const smvk::Shader vs{
            .module = vs_, .entryPoint = "mainVS", .stage = smvk::ShaderStage::Vertex};
        const smvk::Shader ps{
            .module = motion_, .entryPoint = "mainPS", .stage = smvk::ShaderStage::Fragment};
        writer_ = {.shaders = {cs}, .shaderCount = 1};
        depth_ = {.shaders = {vs}, .shaderCount = 1};
        velocity_ = {.shaders = {vs, ps}, .shaderCount = 2};
        return true;
    }
};

void SurfaceCompressionGpu::ReleaseImports(smvk::RenderGraph& graph) {
    for (auto& logical : depthLogical_) {
        if (!logical.empty())
            graph.FreeBuffer(logical);
        logical = {};
    }
    if (!indexLogical_.empty())
        graph.FreeBuffer(indexLogical_);
    indexLogical_ = {};
    if (!positionsLogical_.empty())
        graph.FreeBuffer(positionsLogical_);
    positionsLogical_ = {};
    if (!atlasLogical_.empty())
        graph.FreeBuffer(atlasLogical_);
    atlasLogical_ = {};
    atlas_.reset();
    storage_.reset();
}

bool SurfaceCompressionGpu::Attach(smvk::ResourceManager& ctx,
                                   smvk::RenderGraph& graph,
                                   SurfaceCompression& surface,
                                   bool ray) {
    auto* field = &surface;
    auto resident = field->resident_.lock();
    replaced_ = !resident || storage_ != resident;
    if (replaced_) {
        if (!resident) {
            resident = std::make_shared<SurfaceCompressionStorage>();
            if (!resident->Allocate(ctx, field->Surface()))
                return false;
            if (field->Surface().tessellation == SurfaceTessellation::AdaptiveMesh)
                std::fprintf(stderr,
                             "[Compression] tessellation=%s side=%u\n",
                             resident->mesh ? "adaptive-mesh" : "indexed-fallback",
                             field->Surface().texels);
            // A collision-enabled channel survives detaching the last renderer.
            // Rehydrate from its current grid. Reapplying any queued contacts
            // is idempotent under the maximum-depth rule.
            field->RetirePrefix();
            if (!field->collision_.empty() && field->first_ != 0) {
                ctx.UploadDataToBuffer(resident->fields[0],
                                       field->collision_.data(),
                                       field->collision_.size() * sizeof(float),
                                       smvk::PipelineStageBit_Compute |
                                           smvk::PipelineStageBit_Vertex,
                                       smvk::AccessFlags::ShaderRead);
                resident->published = {0, field->epoch_, 0};
            }
            field->resident_ = resident;
        }
        if (resident->device != &ctx)
            return false;
        ReleaseImports(graph);
        storage_ = resident;
        for (uint32_t i = 0; i < 2; ++i) {
            depthLogical_[i] = graph.AddExternalBuffer(resident->fields[i], "Compression depth");
            if (depthLogical_[i].empty()) {
                ReleaseImports(graph);
                return false;
            }
            address_[i] = ctx.GetBufferDeviceAddress(resident->fields[i]);
        }
        if (!resident->mesh && surface.Surface().tessellation != SurfaceTessellation::Terrain) {
            indexLogical_ = graph.AddExternalBuffer(resident->indices, "Compression grid");
            if (indexLogical_.empty()) {
                ReleaseImports(graph);
                return false;
            }
        }
    }

    ray_ = ray && resident->AllocateRay(surface);
    if (ray && !ray_)
        std::fprintf(stderr, "[Compression] ray geometry allocation failed\n");
    if (ray_ && positionsLogical_.empty())
        positionsLogical_ = graph.AddExternalBuffer(
            smvk::staticVertexFmtHeap.m_staticVertexPosBuffer, "Deformable positions");
    return !ray_ || !positionsLogical_.empty();
}

bool SurfaceCompressionGpu::Prepare(smvk::ResourceManager& ctx,
                                    smvk::RenderGraph& graph,
                                    smvk::Framebuffer& fb,
                                    SurfaceCompression* field,
                                    const smvk::ShaderProgram& lit,
                                    const smvk::ShaderProgram& gbuffer,
                                    const smvk::ShaderProgram& reflection,
                                    const smvk::RenderView& mainView,
                                    bool compatible,
                                    bool historyValid,
                                    bool castShadows) {
    const bool wasActive = active_, wasCaster = casts_, wasVisible = visible_;
    const bool abandoned = lastWrite_ && !*lastWrite_ && lastWrite_ != fb.submission;
    lastWrite_.reset();
    active_ = visible_ = casts_ = false;
    changed_ = wasActive;
    shadowChanged_ = wasCaster;
    if (!field) {
        if (storage_)
            ReleaseImports(graph);
        if (wasCaster)
            ++shadowRevision_;
        return true;
    }
    // Keep an existing field alive when a view temporarily lacks a matching
    // raster variant. Its next compatible frame consumes any queued contacts.
    const bool terrain = field->Surface().tessellation == SurfaceTessellation::Terrain;
    if (!compatible || (!terrain && (lit.shaderCount != 2 || gbuffer.shaderCount != 2)) ||
        !programs_->InitPrograms(ctx)) {
        if (wasCaster)
            ++shadowRevision_;
        return false;
    }
    const bool replaced = replaced_;
    auto resident = storage_;
    auto& r = *resident;
    depth_ = programs_->depth_;
    velocity_ = programs_->velocity_;
    if (r.mesh) {
        if (programs_->ms_.empty())
            programs_->ms_ = ctx.CreateShaderModule(
                tour::Read("content/shaders/surface_compression.mesh.hlsl.spv"),
                "SurfaceTessellation");
        if (programs_->ms_.empty())
            return false;
        depth_.shaders[0] = velocity_.shaders[0] = smvk::Shader{
            .module = programs_->ms_, .entryPoint = "mainMS", .stage = smvk::ShaderStage::Mesh};
    }
    if (r.receipt && *r.receipt) {
        r.published = r.pending;
        r.receipt.reset();
    }
    // A second view of this submission shares the frozen update. A different
    // unsubmitted recording was abandoned, so retry its original prefix.
    const bool shared = r.receipt && r.receipt == fb.submission;
    if (!shared && r.receipt) {
        r.rayDirty = true;
        r.receipt.reset();
    }
    desc_ = field->Surface();
    const auto batch = field->Pending(r.published.epoch);
    // A rehydrated CPU grid has no occupancy words until its first writer.
    if (!shared && (batch.Dirty() || (ray_ && r.rayDirty) || (r.mesh && !r.published.version))) {
        const auto flight = fb.frameIndex;
        auto& contacts = contacts_[flight];
        auto& logical = contactLogical_[flight];
        const auto& palette = desc_.palette;
        const bool mapped = palette && std::any_of(field->stampMaps_.begin(),
                                                   field->stampMaps_.begin() + batch.count,
                                                   [](const auto& map) { return map.width != 0; });
        if (mapped) {
            auto atlas = StampPaletteStorage::Acquire(ctx, *palette);
            if (!atlas)
                return false;
            if (atlas != atlas_ || atlasLogical_.empty()) {
                if (!atlasLogical_.empty())
                    graph.FreeBuffer(atlasLogical_);
                atlas_ = atlas;
                atlasLogical_ = graph.AddExternalBuffer(atlas->pixels, "Stamp palette");
                if (atlasLogical_.empty())
                    return false;
            }
        }
        constexpr size_t contactBytes = SurfaceCompression::MaxStamps * sizeof(glm::vec4);
        if (logical.empty()) {
            contacts = ctx.CreateBuffer(contactBytes + sizeof(field->stampMaps_),
                                        smvk::BufferType_Storage,
                                        "Surface contacts");
            if (contacts.empty())
                return false;
            logical = graph.AddExternalBuffer(contacts, "Surface contacts");
            if (logical.empty() || !ctx.GetBufferDeviceAddress(contacts))
                return false;
        }
        if (batch.count)
            ctx.UploadDataToBuffer(contacts,
                                   field->Contacts().data(),
                                   field->Contacts().size_bytes(),
                                   smvk::PipelineStageBit_Compute,
                                   smvk::AccessFlags::ShaderRead);
        if (mapped)
            ctx.UploadDataToBuffer(contacts,
                                   field->stampMaps_.data(),
                                   batch.count * sizeof(StampPalette::Map),
                                   smvk::PipelineStageBit_Compute,
                                   smvk::AccessFlags::ShaderRead,
                                   0,
                                   contactBytes);
        if (!fb.submission)
            fb.submission = std::make_shared<bool>(false);
        const uint32_t src = r.published.slot, dst = src ^ 1u;
        auto& pass = graph.AddComputePass("SurfaceCompress");
        const auto read = Access(smvk::PipelineStageBit_Compute, smvk::AccessFlags::ShaderRead);
        if (!batch.clear)
            pass.AddBufferHint(depthLogical_[src], read);
        if (batch.count)
            pass.AddBufferHint(logical, read);
        if (mapped)
            pass.AddBufferHint(atlasLogical_, read);
        pass.AddBufferHint(depthLogical_[dst],
                           Access(smvk::PipelineStageBit_Compute, smvk::AccessFlags::ShaderWrite));
        if (ray_)
            pass.AddBufferHint(
                positionsLogical_,
                Access(smvk::PipelineStageBit_Compute, smvk::AccessFlags::ShaderWrite));
        auto& frame = graph.PassFrameData<WriterFrame>(pass);
        frame = {&programs_->writer_,
                 {address_[src],
                  address_[dst],
                  ctx.GetBufferDeviceAddress(contacts),
                  desc_.texels,
                  batch.count,
                  desc_.width / desc_.texels,
                  uint32_t(batch.clear),
                  ray_ ? r.positions : 0,
                  ray_ ? uint32_t(r.allocation.vertexBase) : UINT32_MAX,
                  uint32_t(mapped),
                  mapped ? ctx.GetBufferDeviceAddress(atlas_->pixels) : 0}};
        pass.SetRecordFn(&RecordWriter);
        r.pending = {r.published.version + 1, batch.epoch, dst};
        r.receipt = fb.submission;
        r.rayDirty = !ray_;
        field->TrackSubmission(batch, fb.submission);
    }
    const auto view = r.receipt ? r.pending : r.published;
    lastWrite_ = r.receipt;
    // The old slot is valid only for a contiguous version and reset epoch.
    // A view that missed multiple writes cannot infer prior geometry.
    changed_ =
        !wasActive || replaced || abandoned || view.version != version_ || view.epoch != epoch_;
    shadowChanged_ = castShadows != wasCaster || (castShadows && changed_);
    if (shadowChanged_)
        ++shadowRevision_;
    previousValid_ = historyValid && wasVisible && !replaced && !abandoned &&
                     view.epoch == epoch_ &&
                     (view.version == version_ || view.version == version_ + 1);
    previous_ = previousValid_ ? current_ : view.slot;
    current_ = view.slot;
    epoch_ = view.epoch;
    version_ = view.version;
    if (terrain) {
        active_ = true;
        return true;
    }
    lit_ = lit;
    gbuffer_ = gbuffer;
    reflection_ = reflection;
    if (reflection_.shaderCount == 2) {
        if (programs_->mirror_.empty())
            programs_->mirror_ = ctx.CreateShaderModule(
                tour::Read("content/shaders/surface_reflection.frag.hlsl.spv"),
                "SurfaceReflection");
        if (programs_->mirror_.empty())
            return false;
        reflection_.shaders[0] = depth_.shaders[0];
        reflection_.shaders[1].module = programs_->mirror_;
    }
    lit_.shaders[0] = gbuffer_.shaders[0] = depth_.shaders[0];
    casts_ = castShadows;
    active_ = true;
    visible_ = Intersects(mainView);
    return true;
}

bool SurfaceCompressionGpu::Intersects(const smvk::RenderView& view, bool shadow) const {
    if (!active_ || desc_.tessellation == SurfaceTessellation::Terrain)
        return false;
    const auto basis = glm::mat3_cast(desc_.rotation);
    const auto h = .5f * glm::vec3(desc_.width, desc_.maxDepth + desc_.maxRise, desc_.width);
    const auto center = glm::vec3(desc_.origin) + basis * glm::vec3(h.x, desc_.maxRise - h.y, h.z);
    const auto half =
        glm::abs(basis[0]) * h.x + glm::abs(basis[1]) * h.y + glm::abs(basis[2]) * h.z;
    // Shadow vertices squash against the near plane. Reject only against
    // the four side planes so an upstream caster can still shadow a receiver.
    for (unsigned i = 0; i < (shadow ? 4u : 6u); ++i) {
        const auto& p = view.m_viewPlanes[i];
        const auto n = glm::vec3(p);
        if (glm::dot(n, center) + p.w < -glm::dot(glm::abs(n), half))
            return false;
    }
    return true;
}

void SurfaceCompressionGpu::Hint(smvk::RenderPass& pass, Pass kind) const {
    if (!active_ || desc_.tessellation == SurfaceTessellation::Terrain ||
        (kind == Pass::Shadow && !casts_))
        return;
    const auto read =
        Access(storage_->mesh ? smvk::PipelineStageBit_Mesh : smvk::PipelineStageBit_Vertex,
               smvk::AccessFlags::ShaderRead);
    pass.AddBufferHint(depthLogical_[current_], read);
    if (kind == Pass::Velocity && previousValid_ && current_ != previous_)
        pass.AddBufferHint(depthLogical_[previous_], read);
    if (!storage_->mesh)
        pass.AddBufferHint(indexLogical_,
                           Access(smvk::PipelineStageBit_Vertex, smvk::AccessFlags::IndexRead));
}

void SurfaceCompressionGpu::Draw(smvk::CommandBuffer& cmd,
                                 const IRenderer::PushConstants& base,
                                 Pass pass,
                                 smvk::MSAASettings msaa) {
    if (!active_ || (pass == Pass::Shadow && (!casts_ || base.renderViewIndex == UINT32_MAX)))
        return;
    const bool shadow = pass == Pass::Shadow;
    const bool velocity = pass == Pass::Velocity;
    const bool reflected = pass == Pass::Reflection;
    auto& program = velocity                ? velocity_
                    : reflected             ? reflection_
                    : pass == Pass::Main    ? lit_
                    : pass == Pass::Gbuffer ? gbuffer_
                                            : depth_;
    if (reflected && program.shaderCount != 2)
        return;
    const smvk::DepthSettings depth{.depthFunc = shadow ? smvk::CompareOp::LessEqual
                                                        : smvk::CompareOp::GreaterEqual,
                                    .writeEnable = !velocity,
                                    .depthTestEnable = true};
    cmd.BindRenderPipeline(program,
                           tour::Empty,
                           depth,
                           smvk::StencilSettings{},
                           shadow ? smvk::BlendSettings{} : smvk::BlendSettings::Opaque(),
                           msaa,
                           smvk::RasterSettings{.cullMode = smvk::CullMode::None});
    auto pc = base;
    pc.materialId = desc_.material;
    const auto rotation = glm::mat4_cast(desc_.rotation);
    std::memcpy(pc.model, &rotation, sizeof(rotation));
    const VertexTail tail{address_[current_],
                          address_[previous_],
                          {glm::vec3(desc_.origin), desc_.width / desc_.texels},
                          desc_.texels,
                          reflected ? 2u : uint32_t(shadow),
                          uint32_t(velocity && previousValid_),
                          0};
    std::memcpy(pc.prevModel, &tail, sizeof(tail));
    cmd.PushConstants(0, sizeof(pc), &pc, smvk::ShaderStage::All);
    if (storage_->mesh) {
        const uint32_t groups = (desc_.texels + 8u) / 8u;
        cmd.DrawMeshTasks(groups, groups, 1);
    } else {
        cmd.BindIndexBuffer(storage_->indices, 0);
        cmd.DrawIndexed(storage_->indexCount, 1, 0, 0, 0);
    }
}

bool SurfaceCompressionGpu::ReadDepths(smvk::ResourceManager& ctx, std::span<float> out) const {
    return active_ && out.size() == size_t(desc_.texels) * desc_.texels &&
           ctx.DownloadDataFromBuffer(storage_->fields[current_], out.data(), out.size_bytes());
}
void CompressionViews::Sync(smvk::ResourceManager& ctx,
                            smvk::RenderGraph& graph,
                            const World* world,
                            bool eligible,
                            bool ray) {
    visible_ = needsMotion_ = shadowChanged_ = false;
    for (auto& [id, e] : views_)
        e.field = nullptr;
    if (world && world->channels)
        world->channels->ForEach<SurfaceCompression>([&](SurfaceCompression& patch) {
            const auto& d = patch.Surface();
            const bool terrain = d.tessellation == SurfaceTessellation::Terrain;
            const auto* mat = terrain ? nullptr : world->GetMaterial(d.material);
            auto& e = views_[d.id];
            if (!programs_)
                programs_ = std::make_shared<CompressionPrograms>();
            e.gpu.programs_ = programs_;
            e.field = &patch;
            e.material = d.material;
            e.casts = mat && mat->castsShadows;
            const bool ok = eligible && mat && mat->alphaMode == AlphaMode::Opaque &&
                            mat->shadingModel == ShadingModel::DefaultLit &&
                            world->ShaderFamilyOf(d.material) == MaterialShaderFamily::StandardLit;
            e.attached = (terrain || ok) && e.gpu.Attach(ctx, graph, patch, ray && e.casts);
            bool hasRay = e.attached && e.gpu.ray_;
            if (hasRay != e.hasRay || (hasRay && e.gpu.replaced_))
                ++rayRevision_;
            e.hasRay = hasRay;
            if (hasRay) {
                const auto& storage = *e.gpu.storage_;
                const auto& a = storage.allocation;
                auto& inst = e.ray;
                inst.firstIndex = uint32_t(a.indexByteOffset / 4);
                inst.indexCount = 6u * (d.texels + 1u) * (d.texels + 1u);
                inst.baseVertex = int32_t(a.vertexBase);
                inst.vertexCount = (d.texels + 2) * (d.texels + 2);
                inst.updatable = 1;
                const auto basis = glm::mat3_cast(d.rotation);
                for (int i = 0; i < 3; ++i) {
                    for (int j = 0; j < 3; ++j)
                        inst.transform[i * 4 + j] = basis[j][i];
                    inst.transform[i * 4 + 3] = float(d.origin[i]);
                }
            }
        });
    std::erase_if(views_, [&](auto& kv) {
        auto& e = kv.second;
        if (e.field)
            return false;
        if (e.hasRay)
            ++rayRevision_;
        if (e.gpu.casts_) {
            shadowChanged_ = true;
            ++shadowRevision_;
        }
        e.gpu.ReleaseImports(graph);
        for (auto& l : e.gpu.contactLogical_)
            if (!l.empty())
                graph.FreeBuffer(l);
        return true;
    });
}
bool CompressionViews::Prepare(smvk::ResourceManager& ctx,
                               smvk::RenderGraph& graph,
                               smvk::Framebuffer& fb,
                               const smvk::ShaderProgram& lit,
                               const smvk::ShaderProgram& gbuffer,
                               const smvk::ShaderProgram& reflection,
                               const smvk::RenderView& view,
                               bool compatible,
                               bool historyValid) {
    bool ok = true;
    for (auto& [id, e] : views_) {
        ok &= e.gpu.Prepare(
            ctx,
            graph,
            fb,
            e.field,
            lit,
            gbuffer,
            reflection,
            view,
            (compatible || e.field->Surface().tessellation == SurfaceTessellation::Terrain) &&
                e.attached,
            historyValid,
            e.casts);
        visible_ |= e.gpu.Visible();
        needsMotion_ |= e.gpu.Visible() && e.gpu.NeedsMotion();
        if (e.gpu.ShadowChanged()) {
            ++shadowRevision_;
            shadowChanged_ = true;
        }
    }
    return ok;
}
// Only fields overlapping the refinement disc need to be visible to the
// terrain shader. Keep the table per flight and import every transitive BDA.
void CompressionViews::BindTerrain(smvk::ResourceManager& ctx,
                                   smvk::RenderGraph& graph,
                                   uint32_t flight,
                                   TerrainGeometry& geometry) {
    terrainReads_.clear();
    geometry.deformationAddress = 0;
    if (!geometry.deformationFocus || flight >= terrainTables_.size())
        return;
    struct Row {
        glm::vec2 origin;
        float width;
        uint32_t side;
        uint64_t depths, padding;
    };
    struct Header {
        glm::vec4 focus;
        uint32_t count, padding[3];
    };
    static_assert(sizeof(Row) == 32 && offsetof(Row, depths) == 16 && sizeof(Header) == 32 &&
                  offsetof(Header, count) == 16);
    Header header{};
    header.focus = *geometry.deformationFocus;
    const glm::vec2 centre(header.focus.x, header.focus.z);
    terrainBytes_.resize(sizeof(Header));
    for (const auto& [id, e] : views_) {
        const auto& g = e.gpu;
        if (!g.Active() || g.desc_.tessellation != SurfaceTessellation::Terrain)
            continue;
        const auto& d = g.desc_;
        const glm::vec2 origin(d.origin.x, d.origin.z);
        const auto delta = glm::clamp(centre, origin, origin + d.width) - centre;
        if (glm::dot(delta, delta) > 58.f * 58.f)
            continue;
        const Row row{origin, d.width, d.texels, g.address_[g.current_], 0};
        const auto offset = terrainBytes_.size();
        terrainBytes_.resize(offset + sizeof(row));
        std::memcpy(terrainBytes_.data() + offset, &row, sizeof(row));
        ++header.count;
        terrainReads_.push_back(g.depthLogical_[g.current_]);
    }
    std::memcpy(terrainBytes_.data(), &header, sizeof(header));
    auto& dst = terrainTables_[flight];
    if (dst.logical.empty() || dst.capacity < terrainBytes_.size()) {
        if (!dst.logical.empty()) {
            graph.FreeBuffer(dst.logical);
            dst.logical = {};
        }
        dst.capacity = sizeof(Header) + views_.size() * sizeof(Row);
        dst.gpu =
            ctx.CreateBuffer(dst.capacity, smvk::BufferType_Storage, "Terrain deformation table");
        if (dst.gpu.empty())
            return;
        dst.logical = graph.AddExternalBuffer(dst.gpu, "Terrain deformation table");
        if (dst.logical.empty())
            return;
    }
    ctx.UploadDataToBuffer(dst.gpu,
                           terrainBytes_.data(),
                           terrainBytes_.size(),
                           smvk::PipelineStageBit_Vertex,
                           smvk::AccessFlags::ShaderRead);
    geometry.deformationAddress = ctx.GetBufferDeviceAddress(dst.gpu);
    terrainReads_.push_back(dst.logical);
}

void CompressionViews::HintTerrain(smvk::RenderPass& pass) const {
    const auto read = Access(smvk::PipelineStageBit_Vertex, smvk::AccessFlags::ShaderRead);
    for (auto handle : terrainReads_)
        pass.AddBufferHint(handle, read);
}

void CompressionViews::Hint(smvk::RenderPass& pass, Pass kind) const {
    for (auto& [id, e] : views_)
        if (kind == Pass::Shadow || kind == Pass::Reflection || e.gpu.Visible())
            e.gpu.Hint(pass, kind);
}
void CompressionViews::Draw(smvk::CommandBuffer& cmd,
                            const IRenderer::PushConstants& pc,
                            Pass pass,
                            smvk::MSAASettings msaa,
                            const smvk::RenderView* view) {
    for (auto& [id, e] : views_)
        if (view ? e.gpu.Intersects(*view, pass == Pass::Shadow) : e.gpu.Visible())
            e.gpu.Draw(cmd, pc, pass, msaa);
}
bool CompressionViews::ReadDepths(smvk::ResourceManager& ctx, std::span<float> out) const {
    auto it = views_.find(SurfaceCompression::Id);
    return it != views_.end() && it->second.gpu.ReadDepths(ctx, out);
}
void CompressionViews::AuditRay(smvk::ResourceManager& ctx, smvk::RenderGraph& graph) {
    auto it = views_.find(SurfaceCompression::Id);
    if (it == views_.end() || !it->second.hasRay || !ctx.RayTracingWorldReady())
        return;
    if (auditLogical_.empty()) {
        auditCs_ = ctx.CreateShaderModule(tour::Read("content/shaders/surface_audit.cs.hlsl.spv"),
                                          "SurfaceAudit");
        auditResult_ =
            ctx.CreateBuffer(sizeof(float), smvk::BufferType_Storage, "Surface ray depth");
        if (auditCs_.empty() || auditResult_.empty())
            return;
        auditLogical_ = graph.AddExternalBuffer(auditResult_, "Surface ray depth");
        const smvk::Shader cs{
            .module = auditCs_, .entryPoint = "mainCS", .stage = smvk::ShaderStage::Compute};
        auditProgram_ = {.shaders = {cs}, .shaderCount = 1};
    }
    if (auditLogical_.empty())
        return;
    struct Push {
        uint64_t output;
        float x, y, z;
        uint32_t pad;
    };
    static_assert(sizeof(Push) == 24 && offsetof(Push, x) == 8);
    struct Frame {
        smvk::ShaderProgram* program;
        Push push;
    };
    auto& pass = graph.AddComputePass("SurfaceAudit");
    pass.AddBufferHint(it->second.gpu.positionsLogical_,
                       Access(smvk::PipelineStageBit_Compute, smvk::AccessFlags::ShaderRead));
    pass.AddBufferHint(auditLogical_,
                       Access(smvk::PipelineStageBit_Compute, smvk::AccessFlags::ShaderWrite));
    const auto& d = it->second.field->Surface();
    const float centre = (d.texels / 2 + .5f) * d.width / d.texels;
    graph.PassFrameData<Frame>(pass) = {&auditProgram_,
                                        {ctx.GetBufferDeviceAddress(auditResult_),
                                         float(d.origin.x) + centre,
                                         float(d.origin.y),
                                         float(d.origin.z) + centre,
                                         0}};
    pass.SetRecordFn(
        [](smvk::CommandBuffer& cmd, const smvk::FrameContext& fc, const smvk::PassData& pd) {
            const auto& f = fc.rg->FrameData().Get<Frame>(pd.frameSlot);
            cmd.BindComputePipeline(*f.program);
            cmd.PushConstants(0, sizeof(f.push), &f.push, smvk::ShaderStage::Compute);
            cmd.Dispatch(1, 1, 1);
        });
}
std::optional<float> CompressionViews::ReadRay(smvk::ResourceManager& ctx) const {
    float depth = 0;
    if (auditLogical_.empty() || !ctx.DownloadDataFromBuffer(auditResult_, &depth, sizeof(depth)))
        return {};
    return depth;
}
} // namespace tour
