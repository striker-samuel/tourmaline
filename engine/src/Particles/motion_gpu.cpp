// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/Particles/motion_gpu.h>
#include <Engine/Renderer/renderview.h>
#include <Engine/Renderer/vertex_layouts.h>
#include <glm/gtc/quaternion.hpp>
#include <tuple>

namespace tour::motion {
namespace {
using namespace smvk;
// The culler reads the leading RenderView. Piece rasterization
// consumes the same address plus the lighting for this presentation.
struct alignas(16) PieceView {
    RenderView camera;
    PieceLighting light;
};
static_assert(offsetof(PieceView, light) == 256 && sizeof(PieceView) == 304);
struct alignas(16) Step {
    uint64_t freeList{}, counters{};
    glm::uvec4 event{}, range{};
    glm::vec4 controls{}, surface{}, color{}, rotation{};
    glm::mat4 model{1};
    glm::uvec4 delta{};
    uint64_t positions{}, reserved{};
};
static_assert(sizeof(Step) == 208 && offsetof(Step, positions) == 192 &&
              offsetof(Step, model) == 112 && offsetof(Step, delta) == 176);
static_assert(sizeof(Counters) == 16);
struct alignas(16) Push {
    uint64_t particle{}, aux{}, resource{}, data{};
};
static_assert(sizeof(Push) == 32 && offsetof(Push, data) == 24);
constexpr uint32_t maxSteps = 8;
struct Buffer {
    Holder<BufferHandle> handle;
    LogicalBufferHandle logical{};
    bool create(ResourceManager& ctx,
                RenderGraph& rg,
                size_t bytes,
                const char* name,
                const void* data = nullptr,
                BufferType type = BufferType_Storage) {
        handle = ctx.CreateBuffer(bytes, type, name);
        if (handle.empty())
            return false;
        if (data)
            ctx.UploadDataToBuffer(
                handle,
                data,
                bytes,
                type == BufferType_Index ? PipelineStageBit_Vertex
                                         : (PipelineStageBit_Compute | PipelineStageBit_Vertex),
                type == BufferType_Index ? AccessFlags::IndexRead : AccessFlags::ShaderRead);
        logical = rg.AddExternalBuffer(handle, name);
        return !logical.empty();
    }
    void free(RenderGraph& rg) {
        if (!logical.empty())
            rg.FreeBuffer(logical);
        logical = {};
        handle = {};
    }
};
void hint(RenderPass& pass, LogicalBufferHandle buffer, PipelineStage stage, AccessFlags access) {
    BufferSyncRequest sync{};
    sync.barrierMasks.stageMask = stage;
    sync.barrierMasks.accessMask = access;
    pass.AddBufferHint(buffer, sync);
}
struct MotionFrame {
    ShaderProgram* program;
    Push push;
    uint32_t count;
    bool countersWritten;
};
void simulate(CommandBuffer& cmd, const FrameContext& fc, const PassData& pd) {
    auto& d = fc.rg->FrameData().Get<MotionFrame>(pd.frameSlot);
    cmd.BindComputePipeline(*d.program);
    cmd.PushConstants(0, sizeof(d.push), &d.push, ShaderStage::All);
    cmd.Dispatch((d.count + 63) / 64, 1, 1);
    if (d.countersWritten)
        cmd.PublishComputeToHost();
}
template <class T> struct Args {
    ShaderProgram* program;
    T value;
};
template <class T, auto Fn>
void run(CommandBuffer& cmd, const FrameContext& fc, const PassData& pd) {
    auto& d = fc.rg->FrameData().Get<Args<T>>(pd.frameSlot);
    Fn(cmd, *d.program, d.value);
}
template <auto Fn, class T>
void chain(RenderGraph& rg, RenderPass& pass, ShaderProgram& program, const T& push) {
    rg.PassFrameData<Args<T>>(pass) = {&program, push};
    pass.SetRecordFn(&run<T, Fn>);
}
struct DrawFrame {
    ShaderProgram* program;
    Push push;
    BufferHandle indices, indirect;
    bool depth;
};
void recordDraw(CommandBuffer& cmd, const FrameContext& fc, const PassData& pd) {
    auto& d = fc.rg->FrameData().Get<DrawFrame>(pd.frameSlot);
    auto depth = DepthSettings::Disabled();
    depth.depthTestEnable = d.depth;
    if (d.depth)
        depth = {.depthFunc = CompareOp::GreaterEqual};
    cmd.BindRenderPipeline(*d.program,
                           tour::Empty,
                           depth,
                           StencilSettings::DefaultDisabled(),
                           BlendSettings::Opaque(),
                           MSAASettings::Count1(),
                           RasterSettings{.cullMode = CullMode::None});
    cmd.BindIndexBuffer(d.indices);
    cmd.PushConstants(0, sizeof(d.push), &d.push, ShaderStage::All);
    cmd.DrawIndexedIndirect(d.indirect, 0, 1, kPlacementIndirectStride);
}
} // namespace
struct Burst::State {
    smvk::MeshParticles pool;
    Buffer ids, resource, parameters, views, vertices, indices, positions;
    uint32_t surfaceVertices{};
    bool hadProvider{};
    // Each flight owns a distinct allocation, including its non-coherent
    // atom. Only spawn and expiry write the counters.
    struct Readback {
        Buffer buffer;
        uint64_t tick{}, frame{};
        bool pending{};
    };
    std::vector<Readback> counters;
    uint64_t presentation{};
    uint32_t latest{};
    smvk::Holder<smvk::ShaderModuleHandle> compute, vs, ps;
    smvk::ShaderProgram simulation, raster;
    Plan plan;
    Event event;
    uint64_t topology{};
    uint32_t slots{}, rows{}, age{}, flights{};
    float radius{}, size{};
    glm::vec4 color{};
    Push drawArgs;
    bool pending{}, started{}, ready{};
    void visibility(smvk::ResourceManager&, smvk::RenderGraph&, uint64_t camera);
};
Burst::Burst() = default;
Burst::~Burst() = default;
const smvk::MeshParticles* Burst::mesh() const {
    return gpu ? &gpu->pool : nullptr;
}
smvk::BufferHandle Burst::identities() const {
    return gpu ? smvk::BufferHandle(gpu->ids.handle) : smvk::BufferHandle{};
}
smvk::BufferHandle Burst::counters() const {
    return gpu ? smvk::BufferHandle(gpu->counters[gpu->latest].buffer.handle)
               : smvk::BufferHandle{};
}

bool Burst::create(smvk::ResourceManager& ctx,
                   smvk::RenderGraph& rg,
                   uint32_t flights,
                   const Binding& binding,
                   Budget& budget,
                   bool strict,
                   uint32_t surfaceVertices) {
    if (gpu)
        return false;
    report = {};
    const auto& plan = binding.plan;
    report.warning = binding.validate();
    if (!report.warning.empty())
        return false;
    if (!flights || flights > 16 || plan.kernel == Kernel::Fracture) {
        report.warning = "Requires mesh motion and 1-16 flights";
        return false;
    }
    const auto count = plan.params.count;
    auto capacity = std::min(count, budget.available());
    report.counts = {count, capacity, 0, count - capacity};
    if (!capacity || (strict && count != capacity)) {
        report.warning = "Insufficient world mesh-particle budget";
        return false;
    }
    if (plan.kernel == Kernel::Surface && plan.target == skinnedPanel && !surfaceVertices)
        surfaceVertices = panelVertices;
    if (surfaceVertices) {
        if (plan.kernel != Kernel::Surface || surfaceVertices > maxSlots) {
            report.warning = "Invalid simulation mesh size";
            return false;
        }
        for (const auto& t : binding.source.triangles)
            if (std::max({t.indices.x, t.indices.y, t.indices.z}) >= surfaceVertices) {
                report.warning = "Simulation vertex outside pose stream";
                return false;
            }
        const size_t bytes = sizeof(glm::vec4) * maxSteps * flights * surfaceVertices;
        if (bytes > budget.poseLimitBytes - std::min(budget.poseBytes, budget.poseLimitBytes)) {
            report.warning = "Insufficient surface pose budget";
            return false;
        }
    }
    gpu = std::make_unique<State>();
    State& g = *gpu;
    auto fail = [&]() {
        destroy(rg, budget);
        report.warning = "Particle GPU resources unavailable";
        return false;
    };
    g.flights = flights;
    g.surfaceVertices = surfaceVertices;
    const size_t poseBytes = sizeof(glm::vec4) * maxSteps * flights * surfaceVertices;
    g.plan = plan;
    g.topology = binding.source.topology;
    g.color = binding.color;
    g.size = binding.size;
    for (auto& v : binding.vertices)
        g.radius = std::max(g.radius, glm::length(glm::vec3(v.position)));
    bool wall = plan.kernel == Kernel::Wall;
    g.rows = uint32_t(wall ? binding.targets.size() : binding.source.triangles.size());
    const size_t resourceBytes = g.rows * (wall ? sizeof(Target) : sizeof(Triangle));
    const void* data =
        wall ? static_cast<const void*>(binding.targets.data()) : binding.source.triangles.data();
    const size_t paramsBytes = sizeof(Step) * maxSteps * flights;
    const size_t vertexBytes = binding.vertices.size() * sizeof(PieceVertex);
    const size_t indexBytes = binding.indices.size() * sizeof(uint32_t);
    try {
        using namespace smvk;
        g.counters.resize(flights);
        for (auto& slot : g.counters)
            if (!slot.buffer.create(
                    ctx, rg, sizeof(Counters), "motion counters", nullptr, BufferType_Uniform))
                return fail();
        if (!g.pool.Create(ctx, rg, flights, {.maxParticles = capacity, .maxEmitters = 1}) ||
            !g.ids.create(ctx, rg, sizeof(Identity) * capacity, "motion owners") ||
            !g.resource.create(ctx, rg, resourceBytes, "motion targets", data) ||
            !g.parameters.create(ctx, rg, paramsBytes, "motion parameters") ||
            (poseBytes && !g.positions.create(ctx, rg, poseBytes, "motion positions")) ||
            !g.views.create(ctx, rg, sizeof(PieceView) * flights, "motion views") ||
            !g.vertices.create(ctx, rg, vertexBytes, "piece vertices", binding.vertices.data()) ||
            !g.indices.create(
                ctx, rg, indexBytes, "piece indices", binding.indices.data(), BufferType_Index))
            return fail();
        PlacementIndirectCmd seed{};
        seed.indexCount = uint32_t(binding.indices.size());
        if (!g.pool.SeedIndirect(ctx, rg, &seed, 1))
            return fail();
        g.compute =
            ctx.CreateShaderModule(readFile(wall ? "content/shaders/particle_wall.cs.hlsl.spv"
                                                 : "content/shaders/particle_surface.cs.hlsl.spv"),
                                   wall ? "motion wall" : "motion surface");
        g.vs = ctx.CreateShaderModule(readFile("content/shaders/particle_piece.vert.hlsl.spv"),
                                      "piece vertex");
        g.ps = ctx.CreateShaderModule(readFile("content/shaders/particle_piece.frag.hlsl.spv"),
                                      "piece color");
        if (g.compute.empty() || g.vs.empty() || g.ps.empty())
            return fail();
        g.simulation.shaders[0] = {
            .module = g.compute, .entryPoint = "mainCS", .stage = ShaderStage::Compute};
        g.simulation.shaderCount = 1;
        g.raster.shaders[0] = {
            .module = g.vs, .entryPoint = "mainVS", .stage = ShaderStage::Vertex};
        g.raster.shaders[1] = {
            .module = g.ps, .entryPoint = "mainPS", .stage = ShaderStage::Fragment};
        g.raster.shaderCount = 2;
        // Logical bytes, before device allocator padding. Include the
        // reusable mesh chain even though continuous emitters stay idle.
        report.bytes = capacity * (sizeof(MeshParticleGpu) + sizeof(Identity) + 8) + 8 +
                       sizeof(MeshParticleEmitterGpu) * flights + 4 * ((capacity + 31) / 32) +
                       sizeof(PlacementBinsGpu) + kPlacementIndirectStride * kMeshParticlesMaxBins +
                       sizeof(PlacementProtoRow) + sizeof(Counters) * flights + paramsBytes +
                       resourceBytes + vertexBytes + indexBytes + sizeof(PieceView) * flights;
    } catch (...) {
        return fail();
    }
    report.poseBytes = poseBytes;
    report.bytes += poseBytes;
    budget.poseBytes += poseBytes;
    g.slots = capacity;
    budget.reserved += capacity;
    report.key = plan.key;
    if (capacity < count)
        report.warning = "Partial burst: " + std::to_string(count - capacity) + " targets omitted";
    return true;
}
void Burst::destroy(smvk::RenderGraph& rg, Budget& budget) {
    if (!gpu)
        return;
    auto& g = *gpu;
    g.pool.Destroy(rg);
    for (auto& slot : g.counters)
        slot.buffer.free(rg);
    for (auto* b :
         {&g.ids, &g.resource, &g.parameters, &g.views, &g.vertices, &g.indices, &g.positions})
        b->free(rg);
    assert(budget.reserved >= g.slots);
    budget.reserved -= g.slots;
    assert(budget.poseBytes >= report.poseBytes);
    budget.poseBytes -= report.poseBytes;
    gpu.reset();
    report = {};
}
bool Burst::trigger(const Event& e) {
    if (!gpu || !e.generation || e.sink != gpu->plan.sink)
        return false;
    State& g = *gpu;
    if (g.started || g.pending) {
        auto& old = g.event;
        if (e.world != old.world || e.instance != old.instance || e.generation < old.generation ||
            (e.generation == old.generation &&
             (!report.expired || std::tie(e.tick, e.sequence) <= std::tie(old.tick, old.sequence))))
            return false;
    }
    for (auto& slot : g.counters)
        slot.pending = false;
    report.measurementAge = 0;
    report.hasMeasurement = false;
    report.measured = {};
    report.measuredTick = 0;
    g.pending = true;
    g.started = g.ready = false;
    g.age = 0;
    g.hadProvider = false;
    report.counts.granted = g.slots;
    report.counts.dropped = report.counts.requested - g.slots;
    if (!report.counts.dropped)
        report.warning.clear();
    g.event = e;
    report.expired = report.released = false;
    report.counts.expired = 0;
    return true;
}

bool Burst::retune(const Plan& plan, glm::vec4 color, float size, const Event& event) {
    if (!gpu || !validPlan(plan) || plan.key != gpu->plan.key || plan.sink != gpu->plan.sink ||
        plan.target != gpu->plan.target || plan.prototype != gpu->plan.prototype ||
        plan.params.count != gpu->plan.params.count || !(size > 0 && size <= 1000) ||
        !std::isfinite(glm::dot(color, color)) || !trigger(event))
        return false;
    gpu->plan = plan;
    gpu->color = color;
    gpu->size = size;
    return true;
}
void Burst::collect(smvk::ResourceManager& ctx, uint32_t flight) {
    if (!gpu || flight >= gpu->flights)
        return;
    ++gpu->presentation;
    if (report.hasMeasurement)
        ++report.measurementAge;
    auto& slot = gpu->counters[flight];
    if (!slot.pending)
        return;
    slot.pending = false;
    if (slot.tick < report.measuredTick)
        return;
    if (ctx.ReadRetiredBuffer(slot.buffer.handle, &report.measured, sizeof(Counters))) {
        report.hasMeasurement = true;
        report.measuredTick = slot.tick;
        report.measurementAge = gpu->presentation - slot.frame;
    }
}
bool Burst::prepare(smvk::ResourceManager& ctx,
                    smvk::RenderGraph& rg,
                    uint32_t flight,
                    uint64_t tick,
                    const glm::mat4& vp,
                    const PoseProvider& source,
                    const PieceLighting& light) {
    using namespace smvk;
    if (!gpu)
        return false;
    auto& g = *gpu;
    g.ready = false;
    collect(ctx, flight);
    if (flight >= g.flights || (!g.started && !g.pending) || tick < g.event.tick || report.expired)
        return false;
    const auto& p = g.plan.params;
    uint32_t end = uint32_t(std::min<uint64_t>(tick - g.event.tick, p.lifeTicks));
    if (end < g.age)
        return false;
    bool surface = g.plan.kernel == Kernel::Surface;
    const uint32_t releaseTick = uint32_t(std::ceil(p.releaseSeconds * hz));
    const auto rotation = glm::normalize(glm::quat_cast(glm::mat3(g.event.model)));
    const size_t base = sizeof(Step) * maxSteps * flight;
    auto& pool = g.pool;
    Step steps[maxSteps];
    uint32_t n = 0;
    while (n < maxSteps && (g.pending || g.age < end)) {
        // The spring is analytic. Surface samples must visit each valid
        // tick before release. Leave remaining catch-up on the clock.
        const bool spawn = g.pending;
        const uint32_t age = spawn ? 0 : surface && !report.released ? g.age + 1 : end;
        Sample sample{glm::mat4(1), g.topology, false};
        const bool sampling = surface && (spawn || (!report.released && age < releaseTick));
        glm::vec4 panel[panelVertices];
        bool valid = true;
        if (sampling) {
            if (spawn)
                g.hadProvider = bool(source);
            if (source)
                sample = source(age);
            else if (g.hadProvider)
                valid = false;
            else if (g.plan.target == skinnedPanel) {
                sample.topology = 2;
                if (skinPanel(age, panel))
                    sample.positions = panel;
            }
            valid = valid && sample.topology == g.topology &&
                    sample.positions.size() == g.surfaceVertices;
            if (valid && !sample.release) {
                for (const auto& v : sample.positions)
                    if (!std::isfinite(glm::dot(v, v))) {
                        valid = false;
                        break;
                    }
                for (int col = 0; col < 4; ++col)
                    valid &= std::isfinite(glm::dot(sample.model[col], sample.model[col]));
            }
            if (!valid && !sample.release)
                report.warning =
                    "Surface missing, invalid pose or changed topology. Attachments suspended.";
            if (spawn && (!valid || sample.release)) {
                // No GPU event was published. Never wait for nonexistent
                // expiry counters, or attach a late sample at tick zero.
                report.counts = {p.count, 0, 0, p.count};
                report.expired = report.released = true;
                g.pending = false;
                return false;
            }
        }
        auto& step = steps[n];
        if (sampling && valid && !sample.release && g.surfaceVertices) {
            // Snapshot before the next provider call, including intermediate
            // poses in the same submission. Never reuse an outstanding flight.
            const size_t bytes = sample.positions.size_bytes();
            const size_t offset = (flight * maxSteps + n) * bytes;
            ctx.UploadDataToBuffer(g.positions.handle,
                                   sample.positions.data(),
                                   bytes,
                                   PipelineStageBit_Compute,
                                   AccessFlags::ShaderRead,
                                   0,
                                   offset);
            step.positions = ctx.GetBufferDeviceAddress(g.positions.handle) + offset;
        }
        ++n;
        step.freeList = pool.FreeListAddress(ctx);
        step.counters = ctx.GetBufferDeviceAddress(g.counters[flight].buffer.handle);
        step.event = {
            uint32_t(g.event.instance), g.event.generation, p.seed ^ g.event.seed, p.count};
        step.range = {g.slots, g.rows, age, p.lifeTicks};
        step.controls = {p.radius, p.delay, p.settle, g.size};
        step.color = g.color;
        step.model = g.event.model * sample.model;
        step.rotation = {rotation.x, rotation.y, rotation.z, rotation.w};
        step.surface = {
            p.offset, p.speedLimit, float(releaseTick), valid && !sample.release ? 1.f : 0.f};
        step.delta = {
            spawn ? 1u : 0u, age - g.age, g.slots, step.positions ? g.surfaceVertices : 0};
        if (surface && !spawn && (sample.release || !valid || age >= releaseTick))
            report.released = true;
        g.started = true;
        g.pending = false;
        g.age = age;
    }
    if (n)
        ctx.UploadDataToBuffer(g.parameters.handle,
                               steps,
                               sizeof(Step) * n,
                               PipelineStageBit_Compute,
                               AccessFlags::ShaderRead,
                               0,
                               base);
    for (uint32_t i = 0; i < n; ++i) {
        auto& pass = rg.AddComputePass(steps[i].delta.x ? "MotionEmit" : "MotionStep");
        auto rw = AccessFlags::ShaderRead | AccessFlags::ShaderWrite;
        for (auto logical : {pool.particlesLogical, pool.freeListLogical, g.ids.logical})
            hint(pass, logical, PipelineStageBit_Compute, rw);
        for (auto logical : {g.parameters.logical, g.resource.logical})
            hint(pass, logical, PipelineStageBit_Compute, AccessFlags::ShaderRead);
        if (steps[i].positions)
            hint(pass, g.positions.logical, PipelineStageBit_Compute, AccessFlags::ShaderRead);
        Push push{pool.ParticlesAddress(ctx),
                  ctx.GetBufferDeviceAddress(g.ids.handle),
                  ctx.GetBufferDeviceAddress(g.resource.handle),
                  ctx.GetBufferDeviceAddress(g.parameters.handle) + base + sizeof(Step) * i};
        bool publishes = steps[i].delta.x || steps[i].range.z >= steps[i].range.w;
        if (publishes) {
            auto& out = g.counters[flight];
            out.tick = g.event.tick + steps[i].range.z;
            out.frame = g.presentation;
            out.pending = true;
            g.latest = flight;
            hint(pass, out.buffer.logical, PipelineStageBit_Compute, AccessFlags::ShaderWrite);
        }
        rg.PassFrameData<MotionFrame>(pass) = {&g.simulation, push, g.slots, publishes};
        pass.SetRecordFn(&simulate);
    }
    report.frame = g.event.tick + g.age;
    if (g.age >= p.lifeTicks) {
        report.expired = true;
        report.counts.expired = g.slots;
        return false;
    }
    PieceView view{};
    view.light = light;
    view.camera.m_viewProjectionMatrix = vp;
    ExtractViewPlanes(vp, view.camera.m_viewPlanes);
    const auto offset = flight * sizeof(view);
    ctx.UploadDataToBuffer(g.views.handle,
                           &view,
                           sizeof(view),
                           PipelineStageBit_Compute | PipelineStageBit_Vertex,
                           AccessFlags::ShaderRead,
                           0,
                           offset);
    g.visibility(ctx, rg, ctx.GetBufferDeviceAddress(g.views.handle) + offset);
    g.ready = true;
    return true;
}

void Burst::State::visibility(smvk::ResourceManager& ctx, smvk::RenderGraph& rg, uint64_t camera) {
    using namespace smvk;
    pool.ClearFrameChain(ctx);
    MeshParticlesCullPush cull{};
    cull.particles = pool.ParticlesAddress(ctx);
    cull.mask = pool.MaskAddress(ctx);
    cull.bins = pool.BinsAddress(ctx);
    cull.renderViews = camera;
    cull.cullFlags = kPlacementCullFrustum;
    cull.maxParticles = slots;
    cull.meshBounds[0] = {0, 0, 0, radius};
    chain<&MeshParticles::PushAndDispatchCull>(
        rg, pool.AddCullPass(rg, views.logical, "MotionCull"), pool.cullProgram, cull);
    MeshParticlesPrefixPush prefix{};
    prefix.bins = cull.bins;
    chain<&MeshParticles::PushAndDispatchPrefix>(
        rg, pool.AddPrefixPass(rg, "MotionPrefix"), pool.prefixProgram, prefix);
    MeshParticlesScatterPush scatter{};
    scatter.particles = cull.particles;
    scatter.mask = cull.mask;
    scatter.bins = cull.bins;
    scatter.visible = pool.VisibleAddress(ctx);
    scatter.maxParticles = slots;
    chain<&MeshParticles::PushAndDispatchScatter>(
        rg, pool.AddScatterPass(rg, "MotionScatter"), pool.scatterProgram, scatter);
    PlacementDrawBuildPush build{};
    build.bins = cull.bins;
    build.indirect = pool.IndirectAddress(ctx);
    build.protoTable = ctx.GetBufferDeviceAddress(pool.protoTableBuffer);
    build.protoCount = 1;
    chain<&MeshParticles::PushAndDispatchDrawBuild>(
        rg, pool.AddDrawBuildPass(rg, "MotionBuild"), pool.buildProgram, build);
    drawArgs = {
        cull.particles, scatter.visible, ctx.GetBufferDeviceAddress(vertices.handle), camera};
}

void Burst::draw(smvk::RenderGraph& rg, smvk::RenderPass& pass, bool depth) {
    using namespace smvk;
    if (!gpu || !gpu->ready)
        return;
    auto& g = *gpu;
    for (auto logical :
         {g.pool.particlesLogical, g.pool.visibleLogical, g.vertices.logical, g.views.logical})
        hint(pass, logical, PipelineStageBit_Vertex, AccessFlags::ShaderRead);
    hint(pass, g.indices.logical, PipelineStageBit_Vertex, AccessFlags::IndexRead);
    hint(pass,
         g.pool.indirectLogical,
         PipelineStageBit_DrawIndirect,
         AccessFlags::IndirectCommandRead);
    rg.PassFrameData<DrawFrame>(pass) = {
        &g.raster, g.drawArgs, g.indices.handle, g.pool.IndirectHandle(), depth};
    pass.SetRecordFn(&recordDraw);
}
} // namespace tour::motion
