// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_light_report.h"
#if defined(DS_DEBUG_VIZ)
#include <Engine/Renderer/vertex_layouts.h>
#include <cstring>
#include <glm/gtc/type_ptr.hpp>

namespace editor::lighting {
namespace {
using namespace smvk;
static_assert(kDsMaxLightsPerTile <= 255 && kDsMaxTiles == 131072);
struct alignas(16) Scan {
    uint64_t states, lists, result;
    uint32_t tiles, light;
};
struct alignas(16) Paint {
    uint64_t result, baseline;
    uint32_t render, output, flags, ceiling;
};
static_assert(sizeof(Scan) == 32 && offsetof(Scan, tiles) == 24);
static_assert(sizeof(Paint) == 32 && offsetof(Paint, render) == 16 && offsetof(Paint, flags) == 24);
template <class T> struct Pass {
    ShaderProgram* shader;
    T push;
    bool publish{};
    static void record(CommandBuffer& cmd, const FrameContext& fc, const PassData& pd) {
        const auto& d = fc.rg->FrameData().Get<Pass<T>>(pd.frameSlot);
        if constexpr (std::is_same_v<T, Scan>) {
            cmd.BindComputePipeline(*d.shader);
            cmd.PushConstants(0, sizeof(T), &d.push, ShaderStage::All);
            cmd.Dispatch((d.push.tiles + 63) / 64, 1, 1);
            if (d.publish)
                cmd.PublishComputeToHost();
        } else {
            cmd.BindRenderPipeline(*d.shader,
                                   tour::Empty,
                                   DepthSettings::Disabled(),
                                   StencilSettings::DefaultDisabled(),
                                   BlendSettings::Mixed(),
                                   MSAASettings::Count1(),
                                   RasterSettings{.cullMode = CullMode::None});
            cmd.PushConstants(0, sizeof(T), &d.push, ShaderStage::All);
            cmd.Draw(3, 1, 0, 0);
        }
    }
    void install(RenderGraph& rg, RenderPass& pass) {
        rg.PassFrameData<Pass<T>>(pass) = *this;
        pass.SetRecordFn(&record);
    }
};
void use(RenderPass& pass,
         LogicalBufferHandle h,
         PipelineStage stage,
         AccessFlags access = AccessFlags::ShaderRead) {
    BufferSyncRequest sync{};
    sync.barrierMasks.stageMask = stage;
    sync.barrierMasks.accessMask = access;
    pass.AddBufferHint(h, sync);
}
struct Buffer {
    Holder<BufferHandle> handle;
    LogicalBufferHandle logical{};
    size_t bytes{};
    enum class Use { Device, Readback, Upload };
    Use usage{};
    void release(RenderGraph& rg) {
        if (!logical.empty())
            rg.FreeBuffer(logical);
        logical = {};
        handle = {};
        bytes = 0;
    }
    bool ensure(ResourceManager& ctx, RenderGraph& rg, size_t n, const char* name, Use kind) {
        if (bytes >= n && usage == kind)
            return true;
        release(rg);
        usage = kind;
        handle = kind == Use::Readback
                     ? ctx.CreateReadbackStorage(n, name)
                     : ctx.CreateBuffer(
                           n, kind == Use::Device ? BufferType_Storage : BufferType_Uniform, name);
        if (handle.empty())
            return false;
        logical = rg.AddExternalBuffer(handle, name);
        if (logical.empty())
            return false;
        bytes = n;
        return true;
    }
};
struct Flight {
    Token stamp;
    tour::ProceduralPaths paths;
    uint64_t epoch{}, version{}, timingEpoch{};
    bool pending{}, detailed{};
    Buffer result, baseline;
};
} // namespace

struct Report::Gpu {
    std::array<Flight, smvk::limits::MaxFramesInFlight> flights;
    smvk::Holder<smvk::ShaderModuleHandle> cs, vs, ps;
    smvk::ShaderProgram scan, paint;
    bool shaders(smvk::ResourceManager& ctx) {
        using namespace smvk;
        if (paint.shaderCount == 2)
            return true;
        try {
            cs = ctx.CreateShaderModule(tour::Read("content/shaders/light_tile_report.cs.hlsl.spv"),
                                        "Light tiles");
            vs = ctx.CreateShaderModule(tour::Read("content/shaders/tonemap.vert.hlsl.spv"),
                                        "Fullscreen");
            ps = ctx.CreateShaderModule(
                tour::Read("content/shaders/light_tile_overlay.frag.hlsl.spv"), "Light footprint");
        } catch (...) {
            return false;
        }
        if (cs.empty() || vs.empty() || ps.empty())
            return false;
        scan.shaders[0] = {.module = cs, .entryPoint = "mainCS", .stage = ShaderStage::Compute};
        scan.shaderCount = 1;
        paint.shaders[0] = {.module = vs, .entryPoint = "mainVS", .stage = ShaderStage::Vertex};
        paint.shaders[1] = {.module = ps, .entryPoint = "mainPS", .stage = ShaderStage::Fragment};
        paint.shaderCount = 2;
        return true;
    }
};
Report::Report() = default;
Report::~Report() = default;
void Report::invalidate(const char* why) {
    if (mode == Mode::Compare)
        mode = Mode::Affected;
    session.reset(why);
    words.clear();
    resetTimings();
}
void Report::setReadback(bool enabled) {
    if (enabled == readback)
        return;
    readback = enabled;
    invalidate("");
}
void Report::select(Mode newMode) {
    if (newMode == mode)
        return;
    mode = newMode;
    if (!active()) {
        invalidate("Diagnostics off");
        return;
    }
    if (!session.current.frame)
        session.reason.clear();
    resetTimings();
}
void Report::release(smvk::RenderGraph& rg) {
    if (gpu) {
        for (auto& f : gpu->flights) {
            f.result.release(rg);
            f.baseline.release(rg);
        }
        gpu.reset();
    }
    invalidate("View closed");
    bytes = 0;
}

void Report::record(smvk::ResourceManager& ctx,
                    smvk::RenderGraph& rg,
                    const smvk::DeferredShadows& ds,
                    uint32_t flight,
                    uint32_t sorted,
                    const glm::mat4& vp,
                    smvk::Extent2D render,
                    smvk::Extent2D output,
                    smvk::LogicalImageViewHandle target,
                    tour::ProceduralPaths currentPaths) {
    using namespace smvk;
    auto& view = next.view;
    view.width = render.width;
    view.height = render.height;
    std::memcpy(view.projection.data(), glm::value_ptr(vp), sizeof(glm::mat4));
    next.sorted = sorted;
    if (!view.count() || view.columns() != ds.tileCountX ||
        view.count() != ds.tileCountX * ds.tileCountY || view.count() > kDsMaxTiles ||
        !output.width || !output.height || flight >= limits::MaxFramesInFlight) {
        invalidate("Unsupported tile dimensions");
        return;
    }
    if (!gpu)
        gpu = std::make_unique<Gpu>();
    if (!gpu->shaders(ctx)) {
        invalidate("Tile shaders unavailable");
        return;
    }
    auto& slot = gpu->flights[flight];
    const uint64_t epoch = session.epoch;
    const bool retainTimings = mode != Mode::Compare && session.current.sameTimingContext(next);
    session.begin(next);
    if (epoch != session.epoch) {
        words.clear();
        if (!retainTimings)
            resetTimings();
    }
    if (!session.pinned() && mode == Mode::Compare)
        mode = Mode::Affected;
    // The host acquired this flight before recording. Use the existing
    // fence and never map an outstanding flight or submit a download.
    if (slot.pending) {
        slot.pending = false;
        if (readback) {
            if (!session.matches(slot.stamp, slot.epoch))
                ++session.skipped;
            else {
                words.resize(slot.stamp.view.count());
                if (!ctx.ReadRetiredBuffer(
                        slot.result.handle, words.data(), words.size() * sizeof(uint32_t))) {
                    ++session.skipped;
                    words.clear();
                } else
                    session.accept(slot.stamp, slot.epoch, std::span<const uint32_t>(words));
            }
        }
        if (slot.detailed && performance && slot.timingEpoch == timingEpoch) {
            history.add(slot.stamp.frame, "Frame", timings.frameMs);
            for (const auto& pass : timings.passes)
                if (pass.valid && pass.name != "Frame")
                    history.add(slot.stamp.frame, pass.name, pass.milliseconds);
            if (history.newest == slot.stamp.frame)
                paths = slot.paths;
        }
    }
    const bool compare = mode == Mode::Compare && session.pinned();
    const auto n = view.count();
    if (!slot.result.ensure(ctx,
                            rg,
                            n * sizeof(uint32_t),
                            "Light tile report",
                            readback ? Buffer::Use::Readback : Buffer::Use::Device)) {
        ++session.skipped;
        invalidate("Report buffer unavailable");
        return;
    }
    if (!session.pinned())
        slot.baseline.release(rg);
    if (compare && slot.version != session.version) {
        auto size = session.base.bits.size() * sizeof(uint32_t);
        if (!slot.baseline.ensure(ctx, rg, size, "Pinned light footprint", Buffer::Use::Upload)) {
            invalidate("Footprint buffer unavailable");
            return;
        }
        ctx.UploadDataToBuffer(slot.baseline.handle,
                               session.base.bits.data(),
                               size,
                               PipelineStageBit_Fragment,
                               AccessFlags::ShaderRead);
        slot.version = session.version;
    }
    bytes = 0;
    for (auto& f : gpu->flights)
        bytes += f.result.bytes + f.baseline.bytes;
    auto& scan = rg.AddComputePass("LightTileReport");
    use(scan, ds.tileStateLogical[flight], PipelineStageBit_Compute);
    use(scan, ds.lightListLogical[flight], PipelineStageBit_Compute);
    use(scan, slot.result.logical, PipelineStageBit_Compute, AccessFlags::ShaderWrite);
    auto address = ctx.GetBufferDeviceAddress(slot.result.handle);
    Pass<Scan>{
        &gpu->scan,
        {ds.TileStateAddress(ctx, flight), ds.LightListAddress(ctx, flight), address, n, sorted},
        readback}
        .install(rg, scan);
    if (mode != Mode::Visibility) {
        auto& draw = rg.AddPass("LightTileOverlay");
        draw.SetExtent(output).SetColor({target}, AttachmentLoadOp::Load, AttachmentStoreOp::Store);
        use(draw, slot.result.logical, PipelineStageBit_Fragment);
        if (compare)
            use(draw, slot.baseline.logical, PipelineStageBit_Fragment);
        const uint32_t flags = (overlay ? 1u : 0) | (mode == Mode::Affected ? 2u : 0) |
                               (compare ? 4u : 0) | (glyphs ? 8u : 0);
        auto pack = [](Extent2D e) { return e.width | (e.height << 16); };
        Pass<Paint>{&gpu->paint,
                    {address,
                     compare ? ctx.GetBufferDeviceAddress(slot.baseline.handle) : 0,
                     pack(render),
                     pack(output),
                     flags,
                     uint32_t(ceiling)}}
            .install(rg, draw);
    }
    slot.stamp = next;
    slot.paths = currentPaths;
    slot.epoch = session.epoch;
    slot.detailed = performance;
    slot.timingEpoch = timingEpoch;
    slot.pending = readback || performance;
}
} // namespace editor::lighting
#endif
