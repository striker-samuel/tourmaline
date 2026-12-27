// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Particles/frozen_frame.h>
#include <Engine/Renderer/vertex_layouts.h>
#include <Engine/Rendergraph/tonemap.h>

namespace tour::motion {
using namespace smvk;
struct CaptureBudget::Ledger {
    uint64_t ceiling{}, high{};
    std::atomic_uint64_t charged{}, retired{};
};
CaptureBudget::CaptureBudget(uint64_t bytes) : ledger(std::make_shared<Ledger>()) {
    ledger->ceiling = bytes;
}
uint64_t CaptureBudget::limit() const {
    return ledger->ceiling;
}
uint64_t CaptureBudget::used() const {
    return ledger->charged.load();
}
uint64_t CaptureBudget::peak() const {
    return ledger->high;
}
uint64_t CaptureBudget::retiring() const {
    return ledger->retired.load();
}

namespace {
struct alignas(16) Push {
    uint64_t mesh;
    uint32_t imageIndex;
    float seconds;
    glm::vec2 extent;
    float impulse, opacity;
};
struct alignas(16) Slate {
    glm::vec2 extent;
    uint32_t tick, variant;
};
static_assert(sizeof(Push) == 32 && offsetof(Push, extent) == 16 && offsetof(Push, opacity) == 28);
static_assert(sizeof(Slate) == 16 && offsetof(Slate, tick) == 8);
template <class Params> struct Draw {
    ShaderProgram* shader;
    Params constants;
    uint32_t instances;
    static void record(CommandBuffer& cmd, const FrameContext& fc, const PassData& pd) {
        const auto& d = fc.rg->FrameData().Get<Draw<Params>>(pd.frameSlot);
        constexpr bool mesh = std::is_same_v<Params, Push>;
        cmd.BindRenderPipeline(*d.shader,
                               tour::Empty,
                               DepthSettings::Disabled(),
                               StencilSettings::DefaultDisabled(),
                               mesh ? BlendSettings::Mixed() : BlendSettings::Opaque(),
                               MSAASettings::Count1(),
                               RasterSettings{.cullMode = CullMode::None});
        cmd.PushConstants(0, sizeof(Params), &d.constants, ShaderStage::All);
        cmd.Draw(mesh ? 6 : 3, d.instances, 0, 0);
    }
};
bool shaders(ResourceManager& ctx,
             Holder<ShaderModuleHandle>& vs,
             Holder<ShaderModuleHandle>& ps,
             ShaderProgram& program,
             const char* vert,
             const char* frag) {
    if (program.shaderCount == 2)
        return true;
    try {
        if (vs.empty())
            vs = ctx.CreateShaderModule(readFile(vert), vert);
        if (ps.empty())
            ps = ctx.CreateShaderModule(readFile(frag), frag);
    } catch (...) {
        return false;
    }
    if (vs.empty() || ps.empty())
        return false;
    Shader v{.module = vs, .entryPoint = "mainVS", .stage = ShaderStage::Vertex};
    Shader f{.module = ps, .entryPoint = "mainPS", .stage = ShaderStage::Fragment};
    program = {.shaders = {v, f}, .shaderCount = 2};
    return true;
}
bool sdr(Format f) {
    return f == Format::RGBA8_SRGB || f == Format::BGRA8_SRGB || f == Format::RGBA8_UNorm ||
           f == Format::BGRA8_UNorm;
}
bool match(const View& a, const View& b) {
    return a.world == b.world && a.generation == b.generation && a.format == b.format &&
           a.x == b.x && a.y == b.y && a.extent.width == b.extent.width &&
           a.extent.height == b.extent.height;
}
} // namespace

struct FrozenFrame::State {
    std::shared_ptr<CaptureBudget::Ledger> charge;
    Holder<ImageHandle> image;
    Holder<ImageViewHandle> view;
    Holder<BindlessImageHandle> descriptor;
    LogicalImageViewHandle logical{}, output{};
    Holder<BufferHandle> geometry;
    LogicalBufferHandle mesh{};
    View surface{};
    Push push{};
    uint64_t last{};
    bool first{true};
};
FrozenFrame::FrozenFrame() = default;
FrozenFrame::~FrozenFrame() = default;
Phase FrozenFrame::phase() const {
    if (active)
        return Phase::Active;
    if (source)
        return Phase::Pending;
    if (retiring && retiring->load())
        return Phase::Retiring;
    return Phase::Idle;
}
bool FrozenFrame::reject(std::string why) {
    ++report.dropped;
    report.warning = std::move(why);
    return false;
}
bool FrozenFrame::request(const Event& e,
                          uint64_t viewGeneration,
                          std::shared_ptr<const Binding> binding) {
    if (source || active)
        return reject("view already has a capture");
    if (!viewGeneration || !e.world || !e.generation || !e.instance || !binding ||
        binding->plan.kernel != Kernel::Fracture || e.sink != binding->plan.sink)
        return reject("invalid capture event");
    if (event.world == e.world && generation == viewGeneration && event.instance == e.instance &&
        event.generation == e.generation && event.sink == e.sink &&
        std::tie(event.tick, event.sequence) >= std::tie(e.tick, e.sequence))
        return reject("replayed capture event");
    if (auto error = binding->validate(); !error.empty())
        return reject(error);
    event = e;
    generation = viewGeneration;
    source = std::move(binding);
    report.warning.clear();
    report.revision = source->plan.key;
    report.pieces = source->plan.params.count;
    return true;
}
void FrozenFrame::cancel(ResourceManager& ctx, RenderGraph& rg) {
    source.reset();
    if (!active)
        return;
    if (!active->logical.empty())
        rg.FreeImageView(active->logical);
    if (!active->mesh.empty())
        rg.FreeBuffer(active->mesh);
    auto charge = active->charge;
    active.reset(); // queue descriptor, view and image retirement first
    if (!charge)
        return;
    const auto bytes = std::exchange(report.bytes, 0);
    charge->retired += bytes;
    if (!retiring)
        retiring = std::make_shared<std::atomic_uint32_t>(0);
    ++*retiring;
    ctx.DeferDestroyTask(std::packaged_task<void()>([charge, bytes, pending = retiring] {
        charge->retired -= bytes;
        charge->charged -= bytes;
        --*pending;
    }));
}

FrameRoute FrozenFrame::route(ResourceManager& ctx,
                              RenderGraph& rg,
                              CaptureBudget& budget,
                              const View& view,
                              uint64_t tick,
                              LogicalImageViewHandle output) {
    const FrameRoute live{output, view.x, view.y, false};
    if (!source)
        return live;
    auto fail = [&](const char* reason) {
        cancel(ctx, rg);
        reject(reason);
        return live;
    };
    if (view.world != event.world || view.generation != generation || output.empty() ||
        !view.extent.width || !view.extent.height)
        return fail("invalidated capture view");
    if (!sdr(view.format))
        return fail("screen break needs an SDR8 target");
    const auto& p = source->plan.params;
    if (active) {
        if (!match(active->surface, view) || tick < active->last)
            return fail("capture resized or rewound");
        if (tick - report.started >= p.lifeTicks) {
            report.expired += p.count;
            cancel(ctx, rg);
            return live;
        }
    } else {
        if (tick < event.tick)
            return live;
        const auto available = budget.limit() - budget.used();
        if (uint64_t(view.extent.width) * view.extent.height > available / 4)
            return fail("capture budget exceeded");
        active = std::make_unique<State>();
        auto& g = *active;
        g.surface = view;
        ImageCreateInfo ci{};
        ci.extent = {view.extent.width, view.extent.height, 1};
        ci.format = view.format;
        ci.usage = ImageUsage::ColorAttachment | ImageUsage::Sampled;
        ci.mipLevels = ci.arrayLayers = 1;
        ci.name = "frozen frame";
        g.image = ctx.TryCreateImage(ci, available, report.bytes);
        if (g.image.empty())
            return fail("capture allocation denied");
        g.charge = budget.ledger;
        auto& l = *g.charge;
        l.high = std::max(l.high, l.charged.fetch_add(report.bytes) + report.bytes);
        ImageViewCreateInfo vci{.viewType = ImageViewType::View2D,
                                .format = ci.format,
                                .subresourceRange = {ImageAspect::Color, 0, 1, 0, 1},
                                .name = ci.name};
        g.view = ctx.CreateImageView(g.image, vci);
        if (g.view.empty())
            return fail("capture view unavailable");
        g.descriptor = ctx.CreateBindlessImage(g.view, ImageLayout::ShaderReadOnlyOptimal);
        if (g.descriptor.empty())
            return fail("capture descriptor unavailable");
        g.logical = rg.AddExternalImageView(g.view, ci.format, ci.name);
        if (g.logical.empty())
            return fail("capture target unavailable");
        if (!shaders(ctx,
                     vs,
                     ps,
                     shader,
                     "content/shaders/particle_shard.vert.hlsl.spv",
                     "content/shaders/particle_shard.frag.hlsl.spv"))
            return fail("missing fracture shaders");
        const auto size = source->shards.size() * sizeof(Shard);
        g.geometry = ctx.CreateBuffer(size, BufferType_Storage, "fracture mesh");
        if (g.geometry.empty())
            return fail("fracture mesh allocation denied");
        ctx.UploadDataToBuffer(g.geometry,
                               source->shards.data(),
                               size,
                               PipelineStageBit_Vertex,
                               AccessFlags::ShaderRead);
        g.mesh = rg.AddExternalBuffer(g.geometry, "fracture mesh");
        if (g.mesh.empty())
            return fail("fracture mesh unavailable");
        g.push = {ctx.GetBufferDeviceAddress(g.geometry),
                  ctx.GetBindlessIndex(g.descriptor),
                  0,
                  {view.extent.width, view.extent.height},
                  p.strength,
                  1};
        report.started = tick;
    }
    auto& g = *active;
    g.output = output;
    g.last = tick;
    g.push.seconds = float(tick - report.started) / hz;
    g.push.opacity = std::min(
        1.f, float(p.lifeTicks - (tick - report.started)) / std::max(1.f, p.lifeTicks * .18f));
    return g.first ? FrameRoute{g.logical, 0, 0, true} : live;
}
void FrozenFrame::composite(RenderGraph& rg) {
    if (!active || active->output.empty())
        return;
    auto& g = *active;
    auto& draw = rg.AddPass("FrozenShards");
    draw.SetExtent(g.surface.extent)
        .SetOffset(g.surface.x, g.surface.y)
        .SetInputImages({g.logical})
        .SetColor({g.output},
                  g.first ? AttachmentLoadOp::Clear : AttachmentLoadOp::Load,
                  AttachmentStoreOp::Store,
                  ClearColor(0, 0, 0, 1));
    BufferSyncRequest read{};
    read.barrierMasks.stageMask = PipelineStageBit_Vertex;
    read.barrierMasks.accessMask = AccessFlags::ShaderRead;
    draw.AddBufferHint(g.mesh, read);
    rg.PassFrameData<Draw<Push>>(draw) = {&shader, g.push, report.pieces};
    draw.SetRecordFn(&Draw<Push>::record);
    if (g.first)
        ++report.captures;
    g.first = false;
    g.output = {};
}
bool CalibrationPlate::draw(ResourceManager& ctx,
                            RenderGraph& rg,
                            LogicalImageViewHandle output,
                            Extent2D extent,
                            uint32_t tick,
                            uint32_t variant) {
    if (!shaders(ctx,
                 vs,
                 ps,
                 shader,
                 "content/shaders/tonemap.vert.hlsl.spv",
                 "content/shaders/particle_slate.frag.hlsl.spv"))
        return false;
    auto& pass = rg.AddPass("ParticleSlate");
    pass.SetExtent(extent).SetColor(
        {output}, AttachmentLoadOp::Clear, AttachmentStoreOp::Store, ClearColor(0, 0, 0, 1));
    rg.PassFrameData<Draw<Slate>>(pass) = {
        &shader, {{extent.width, extent.height}, tick, variant}, 1};
    pass.SetRecordFn(&Draw<Slate>::record);
    return true;
}
} // namespace tour::motion
