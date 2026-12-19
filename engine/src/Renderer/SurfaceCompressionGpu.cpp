// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Renderer/SurfaceCompressionGpu.h>
#include <Engine/Renderer/vertex_layouts.h>
#include <Engine/Rendergraph/renderer.h>
#include <Engine/Utils/shader_library.h>
#include <cstring>

namespace tour {
namespace {
struct CompressPush {
    uint64_t history, destination, contacts;
    uint32_t side, count;
    float spacing;
    uint32_t clear;
};
struct VertexTail {
    uint64_t depths, previous;
    glm::vec4 originSpacing;
    uint32_t side, projection, velocity, reserved;
};
static_assert(sizeof(CompressPush) == 40 && offsetof(CompressPush, contacts) == 16 &&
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
    cmd.Dispatch(groups, groups, 1);
}
smvk::BufferSyncRequest Access(smvk::PipelineStage stage, smvk::AccessFlags access) {
    smvk::BufferSyncRequest r{};
    r.barrierMasks.stageMask = stage;
    r.barrierMasks.accessMask = access;
    return r;
}
} // namespace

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
    const smvk::ResourceManager* device = nullptr;

    bool Allocate(smvk::ResourceManager& ctx, uint32_t n) {
        for (auto& field : fields) {
            field = ctx.CreateBuffer(
                size_t(n) * n * sizeof(float), smvk::BufferType_Storage, "Surface compression");
            if (field.empty() || !ctx.GetBufferDeviceAddress(field))
                return false;
        }
        // Shared vertices at texel centres plus a zero-depth perimeter.
        const uint32_t stride = n + 2;
        indexCount = 6 * (n + 1) * (n + 1);
        std::vector<uint32_t> grid;
        grid.reserve(indexCount);
        for (uint32_t z = 0; z <= n; ++z) {
            for (uint32_t x = 0; x <= n; ++x) {
                const uint32_t i = z * stride + x;
                grid.insert(grid.end(), {i, i + stride, i + 1, i + 1, i + stride, i + stride + 1});
            }
        }
        const auto bytes = grid.size() * sizeof(uint32_t);
        indices = ctx.CreateBuffer(bytes, smvk::BufferType_Index, "Compression grid");
        if (indices.empty())
            return false;
        ctx.UploadDataToBuffer(indices,
                               grid.data(),
                               bytes,
                               smvk::PipelineStageBit_Vertex,
                               smvk::AccessFlags::IndexRead);
        device = &ctx;
        return true;
    }
};

bool SurfaceCompressionGpu::InitPrograms(smvk::ResourceManager& ctx) {
    if (writer_.shaderCount)
        return true;
    cs_ = ctx.CreateShaderModule(tour::Read("content/shaders/surface_compress.cs.hlsl.spv"),
                                 "SurfaceCompress");
    vs_ = ctx.CreateShaderModule(tour::Read("content/shaders/surface_compression.vert.hlsl.spv"),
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

void SurfaceCompressionGpu::ReleaseImports(smvk::RenderGraph& graph) {
    for (auto& logical : depthLogical_) {
        if (!logical.empty())
            graph.FreeBuffer(logical);
        logical = {};
    }
    if (!indexLogical_.empty())
        graph.FreeBuffer(indexLogical_);
    indexLogical_ = {};
    storage_.reset();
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
    if (!compatible || lit.shaderCount != 2 || gbuffer.shaderCount != 2 || !InitPrograms(ctx)) {
        if (wasCaster)
            ++shadowRevision_;
        return false;
    }
    auto resident = field->resident_.lock();
    const bool replaced = !resident || storage_ != resident;
    if (replaced) {
        if (!resident) {
            resident = std::make_shared<SurfaceCompressionStorage>();
            if (!resident->Allocate(ctx, field->Surface().texels))
                return false;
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
        indexLogical_ = graph.AddExternalBuffer(resident->indices, "Compression grid");
        if (indexLogical_.empty()) {
            ReleaseImports(graph);
            return false;
        }
    }

    auto& r = *resident;
    if (r.receipt && *r.receipt) {
        r.published = r.pending;
        r.receipt.reset();
    }
    // A second view of this submission shares the frozen update. A different
    // unsubmitted recording was abandoned, so retry its original prefix.
    const bool shared = r.receipt && r.receipt == fb.submission;
    if (!shared)
        r.receipt.reset();
    desc_ = field->Surface();
    const auto batch = field->Pending(r.published.epoch);
    if (!shared && batch.Dirty()) {
        const auto flight = fb.frameIndex;
        auto& contacts = contacts_[flight];
        auto& logical = contactLogical_[flight];
        if (logical.empty()) {
            contacts = ctx.CreateBuffer(SurfaceCompression::MaxStamps * sizeof(glm::vec4),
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
        if (!fb.submission)
            fb.submission = std::make_shared<bool>(false);
        const uint32_t src = r.published.slot, dst = src ^ 1u;
        auto& pass = graph.AddComputePass("SurfaceCompress");
        const auto read = Access(smvk::PipelineStageBit_Compute, smvk::AccessFlags::ShaderRead);
        if (!batch.clear)
            pass.AddBufferHint(depthLogical_[src], read);
        if (batch.count)
            pass.AddBufferHint(logical, read);
        pass.AddBufferHint(depthLogical_[dst],
                           Access(smvk::PipelineStageBit_Compute, smvk::AccessFlags::ShaderWrite));
        auto& frame = graph.PassFrameData<WriterFrame>(pass);
        frame = {&writer_,
                 {address_[src],
                  address_[dst],
                  ctx.GetBufferDeviceAddress(contacts),
                  desc_.texels,
                  batch.count,
                  desc_.width / desc_.texels,
                  uint32_t(batch.clear)}};
        pass.SetRecordFn(&RecordWriter);
        r.pending = {r.published.version + 1, batch.epoch, dst};
        r.receipt = fb.submission;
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
    lit_ = lit;
    gbuffer_ = gbuffer;
    reflection_ = reflection;
    if (reflection_.shaderCount == 2)
        reflection_.shaders[0] = depth_.shaders[0];
    lit_.shaders[0] = gbuffer_.shaders[0] = depth_.shaders[0];
    casts_ = castShadows;
    active_ = true;
    visible_ = Intersects(mainView);
    return true;
}

bool SurfaceCompressionGpu::Intersects(const smvk::RenderView& view, bool shadow) const {
    if (!active_)
        return false;
    const glm::vec3 half = 0.5f * glm::vec3(desc_.width, desc_.maxDepth, desc_.width);
    const glm::vec3 center = glm::vec3(desc_.origin) + glm::vec3(half.x, -half.y, half.z);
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
    if (!active_ || (kind == Pass::Shadow && !casts_))
        return;
    const auto read = Access(smvk::PipelineStageBit_Vertex, smvk::AccessFlags::ShaderRead);
    pass.AddBufferHint(depthLogical_[current_], read);
    if (kind == Pass::Velocity && previousValid_ && current_ != previous_)
        pass.AddBufferHint(depthLogical_[previous_], read);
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
    const VertexTail tail{address_[current_],
                          address_[previous_],
                          {glm::vec3(desc_.origin), desc_.width / desc_.texels},
                          desc_.texels,
                          reflected ? 2u : uint32_t(shadow),
                          uint32_t(velocity && previousValid_),
                          0};
    std::memcpy(pc.prevModel, &tail, sizeof(tail));
    cmd.PushConstants(0, sizeof(pc), &pc, smvk::ShaderStage::All);
    cmd.BindIndexBuffer(storage_->indices, 0);
    cmd.DrawIndexed(storage_->indexCount, 1, 0, 0, 0);
}

bool SurfaceCompressionGpu::ReadDepths(smvk::ResourceManager& ctx, std::span<float> out) const {
    return active_ && out.size() == size_t(desc_.texels) * desc_.texels &&
           ctx.DownloadDataFromBuffer(storage_->fields[current_], out.data(), out.size_bytes());
}
} // namespace tour
