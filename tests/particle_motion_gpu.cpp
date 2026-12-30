// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include <Engine/Asset/content_registry.h>
#include <Engine/Particles/effect_player.h>
#include <Engine/Particles/frozen_frame.h>
#include <Engine/Particles/motion_gpu.h>
#include <Engine/RHI/swapchain.h>
#include <chrono>
#include <iostream>
#include <stdexcept>

namespace {
using namespace tour::motion;
using namespace smvk;
void check(bool pass, const char* why) {
    if (!pass)
        throw std::runtime_error(why);
}
struct TargetImage {
    Holder<ImageHandle> image;
    Holder<ImageViewHandle> view;
    LogicalImageViewHandle logical{};
    void create(ResourceManager& ctx,
                RenderGraph& rg,
                Extent2D extent,
                bool depth,
                Format color = Format::RGBA8_UNorm) {
        ImageCreateInfo ci{};
        ci.extent = {extent.width, extent.height, 1};
        ci.format = depth ? Format::D32_Float : color;
        ci.usage = depth ? ImageUsage::DepthStencilAttachment
                         : ImageUsage::ColorAttachment | ImageUsage::TransferSrc;
        ci.mipLevels = ci.arrayLayers = 1;
        ci.name = depth ? "motion depth" : "motion color";
        image = ctx.CreateImage(ci, nullptr);
        check(!image.empty(), "image");
        ImageViewCreateInfo vci{
            .viewType = ImageViewType::View2D,
            .format = ci.format,
            .subresourceRange = {depth ? ImageAspect::Depth : ImageAspect::Color, 0, 1, 0, 1},
            .name = ci.name};
        view = ctx.CreateImageView(image, vci);
        check(!view.empty(), "view");
        logical = rg.AddExternalImageView(view, ci.format, ci.name);
        check(!logical.empty(), "graph view");
    }
};
struct ScreenFixture {
    ResourceManager& rm;
    RenderGraph& rg;
    Swapchain& swap;
    View view;
    CaptureBudget budget;
    FrozenFrame frame;
    CalibrationPlate plate;
    TargetImage output;
    std::shared_ptr<const Binding> asset;
    ScreenFixture(ResourceManager& ctx,
                  RenderGraph& graph,
                  Swapchain& s,
                  Extent2D extent,
                  Format format,
                  uint64_t id = 1)
        : rm(ctx), rg(graph), swap(s), view{1, id, extent, format} {
        output.create(rm, rg, extent, false, format);
        asset = std::make_shared<Binding>(
            builtInBinding(compile("screen", 2, Program::preset(Kernel::Fracture))));
    }
    ~ScreenFixture() {
        frame.cancel(rm, rg);
        rg.FreeImageView(output.logical);
    }
    bool trigger(uint32_t tick, uint32_t seq = 1) {
        return frame.request({1, 1, 1, 2, tick, seq}, view.generation, asset);
    }
    bool append(uint32_t tick, uint32_t variant = 0) {
        auto path = frame.route(rm, rg, budget, view, tick, output.logical);
        check(plate.draw(rm, rg, path.target, view.extent, tick, variant), "plate");
        frame.composite(rg);
        return path.capture;
    }
    bool run(uint32_t tick, ScreenFixture* second = nullptr) {
        rg.NewFrame();
        auto fb = swap.AcquireFramebuffer();
        rm.ProcessDeferredTasks();
        auto captured = append(tick);
        if (second)
            second->append(tick, 1);
        submit(fb);
        return captured;
    }
    void submit(Framebuffer& fb) {
        rm.UpdateDescriptors(fb.frameIndex);
        FrameContext fc{};
        fc.rg = &rg;
        rg.Execute(fb, &fc);
        swap.EndAndPresentFramebuffer(fb);
    }
    std::vector<uint8_t> pixels() {
        std::vector<uint8_t> data(size_t(view.extent.width) * view.extent.height * 4);
        check(rm.DownloadDataFromImage(
                  output.image, ImageLayout::ColorAttachmentOptimal, data.data(), data.size()),
              "read slate");
        return data;
    }
    void compare(const std::vector<uint8_t>& reference) {
        auto actual = pixels();
        int worst = 0;
        for (size_t i = 0; i < actual.size(); ++i)
            worst = std::max(worst, std::abs(int(actual[i]) - reference[i]));
        std::cerr << "[motion] " << view.extent.width << "x" << view.extent.height
                  << " max channel difference " << worst << " bytes " << frame.stats().bytes
                  << " peak " << budget.peak() << "\n";
        check(worst <= 1, "first frame mismatch");
    }
    void verify() {
        ScreenFixture other(rm, rg, swap, {591, 327}, Format::RGBA8_UNorm, 2);
        other.budget = budget;
        run(17, &other);
        auto reference = pixels(), peer = other.pixels();
        check(trigger(14) && !trigger(15) && other.trigger(14), "trigger admission");
        check(run(17, &other), "pending capture");
        compare(reference);
        other.compare(peer);
        check(!trigger(17, 2) && frame.stats().dropped == 2, "overlap");
        check(!run(17), "paused recapture");
        compare(reference);
        check(!run(25), "active recapture");
        auto moved = pixels();
        size_t frozen = 0, live = 0;
        for (size_t i = 0; i < moved.size(); i += 4) {
            double x = (i / 4 % view.extent.width + .5) / view.extent.width;
            if (moved[i] > 225 && moved[i + 2] < 100) {
                frozen += x < .245;
                live += std::abs(x - (25. / 120 + .0625)) < .018;
            }
        }
        check(frozen > 100 && live > 100, "lost frozen or live stripe");
        check(frame.stats().captures == 1 && frame.stats().started == 17, "tick timing");
        auto previous = budget.used();
        --other.view.extent.width;
        run(26, &other);
        check(other.frame.stats().dropped == 1 && other.frame.stats().bytes == 0, "resize");
        check(!run(137) && frame.stats().expired == 256 && !trigger(14), "expiry or stale request");
        for (int i = 0; i < 8; i++)
            run(138 + i);
        check(!budget.used() && !budget.retiring() && budget.peak() == previous, "capture leak");
        check(trigger(150), "retrigger");
        auto format = view.format;
        view.format = Format::RGBA16_Float;
        check(!run(150) && frame.stats().warning.find("SDR") != std::string::npos, "HDR accepted");
        view.format = format;
        budget = CaptureBudget(8);
        check(trigger(151) && !run(151) && !budget.used(), "denial");
        budget = CaptureBudget();
        check(trigger(152), "invalidated request");
        ++view.generation;
        check(!run(152) && !budget.used(), "stale view");
        std::cerr << "[motion] frozen " << frozen << " live " << live << " retired with no leak\n";
    }
    void benchmark() {
        swap.SetDetailedGpuPassTiming(true);
        using Clock = std::chrono::steady_clock;
        std::vector<bool> capture(swap.framesInFlight());
        uint32_t tick = 0;
        for (bool enabled : {false, true})
            for (int run = 1; run <= 3; ++run) {
                std::map<std::string, std::vector<double>> samples;
                uint64_t backlog = 0;
                for (int i = 0; i < 720; ++i, ++tick) {
                    rg.NewFrame();
                    auto fb = swap.AcquireFramebuffer();
                    rm.ProcessDeferredTasks();
                    auto start = Clock::now();
                    if (enabled && i % 60 == 0) {
                        frame.cancel(rm, rg);
                        check(trigger(tick), "restart");
                    }
                    bool first = append(tick);
                    check(first == (enabled && i % 60 == 0), "capture state");
                    auto ms =
                        std::chrono::duration<double, std::milli>(Clock::now() - start).count();
                    if (i >= 120) {
                        samples[first ? "triggerCpu" : "cpu"].push_back(ms);
                        bool retired = capture.at(fb.frameIndex);
                        auto times = swap.GetRetiredGpuTimings();
                        if (times.frameMs >= 0)
                            samples[retired ? "captureGpu" : "gpu"].push_back(times.frameMs);
                        for (auto& p : times.passes)
                            if (p.valid && std::string_view(p.name) == "FrozenShards")
                                samples[retired ? "firstDraw" : "overlay"].push_back(
                                    p.milliseconds);
                        backlog = std::max(backlog, budget.retiring());
                    }
                    capture.at(fb.frameIndex) = first;
                    submit(fb);
                }
                std::cerr << "[screen] width=" << view.extent.width << " enabled=" << enabled
                          << " run=" << run << " bytes=" << budget.used()
                          << " peak=" << budget.peak() << " retiring=" << backlog;
                for (auto& [key, v] : samples) {
                    std::sort(v.begin(), v.end());
                    std::cerr << " " << key << "=" << v[v.size() / 2] << "/"
                              << v[(v.size() * 95 - 1) / 100] << "/" << v.size();
                }
                std::cerr << "\n";
            }
    }
};
struct Fixture {
    ResourceManager& rm;
    RenderGraph& rg;
    Swapchain& swap;
    Extent2D extent{512, 320};
    TargetImage color, depth;
    Budget budget;
    Burst burst;
    glm::mat4 vp{1};
    Fixture(ResourceManager& rm, RenderGraph& rg, Swapchain& swap) : rm(rm), rg(rg), swap(swap) {
        color.create(rm, rg, extent, false);
        depth.create(rm, rg, extent, true);
        vp[0][0] = .16f;
        vp[1][1] = -.25f;
        vp[2][2] = .04f;
        vp[3][2] = .5f;
    }
    ~Fixture() {
        burst.destroy(rg, budget);
        rg.FreeImageView(depth.logical);
        rg.FreeImageView(color.logical);
    }
    using Clock = std::chrono::steady_clock;
    double submitMs{};
    bool legacy{};
    ShaderProgram referenceProgram;
    struct LegacyFrame {
        ShaderProgram* program;
        MeshParticlesSimPush push;
    };
    static void legacySim(CommandBuffer& cmd, const FrameContext& fc, const PassData& pd) {
        auto& f = fc.rg->FrameData().Get<LegacyFrame>(pd.frameSlot);
        MeshParticles::PushAndDispatchSim(cmd, *f.program, f.push, (f.push.maxParticles + 63) / 64);
    }
    void addLegacy() {
        const auto& mp = *burst.mesh();
        auto& sim = mp.AddSimPass(rg, "LegacyStep");
        auto& args = rg.PassFrameData<LegacyFrame>(sim);
        args.program = &referenceProgram;
        args.push.particles = mp.ParticlesAddress(rm);
        args.push.freeList = mp.FreeListAddress(rm);
        args.push.dt = 1.f / hz;
        args.push.maxParticles = mp.desc.maxParticles;
        sim.SetRecordFn(&legacySim);
    }
    bool frame(uint32_t tick, const PoseProvider& source = {}, bool visible = true) {
        rg.NewFrame();
        auto fb = swap.AcquireFramebuffer();
        auto camera = vp;
        if (!visible)
            camera[3][0] = 8;
        auto begin = Clock::now();
        if (legacy)
            addLegacy();
        const bool active =
            burst.prepare(rm, rg, swap.GetCurrentFrameIndex(), tick, camera, source);
        auto& draw = rg.AddPass("MotionDraw");
        draw.SetExtent(extent)
            .SetColor({color.logical},
                      AttachmentLoadOp::Clear,
                      AttachmentStoreOp::Store,
                      ClearColor(0, 0, 0, 1))
            .SetDepth(depth.logical,
                      AttachmentLoadOp::Clear,
                      AttachmentStoreOp::DontCare,
                      ClearDepthStencil(0, 0));
        if (active)
            burst.draw(rg, draw);
        else
            draw.SetRecordFn(&RecordNoop);
        submitMs = std::chrono::duration<double, std::milli>(Clock::now() - begin).count();
        rm.UpdateDescriptors(fb.frameIndex);
        FrameContext fc{};
        fc.rg = &rg;
        rg.Execute(fb, &fc);
        swap.EndAndPresentFramebuffer(fb);
        return active;
    }
    template <class T> std::vector<T> read(BufferHandle h, uint32_t count) {
        std::vector<T> rows(count);
        check(rm.DownloadDataFromBuffer(h, rows.data(), sizeof(T) * count), "readback");
        return rows;
    }
    void benchmark() {
        swap.SetDetailedGpuPassTiming(true);
        enum class Case { Wall, Spin, Rigid, Skinned, Hidden };
        for (auto mode : {Case::Wall, Case::Spin, Case::Rigid, Case::Skinned, Case::Hidden})
            for (unsigned size : {0, 256, 4096, 65536}) {
                const bool reference = mode == Case::Spin;
                const bool panel = mode >= Case::Rigid;
                const bool visible = mode != Case::Hidden;
                if ((reference && !size) || (panel && size != 4096))
                    continue;
                budget = {};
                uint32_t generation = 0, tick = 0;
                if (size) {
                    auto source = Program::preset(panel ? Kernel::Surface : Kernel::Wall);
                    if (mode == Case::Skinned || mode == Case::Hidden)
                        source.target = skinnedPanel;
                    source.count = size;
                    auto asset = builtInBinding(compile("bench", 2, source));
                    check(burst.create(rm, rg, swap.framesInFlight(), asset, budget, true),
                          "benchmark allocation");
                }
                // Orthographic fixture. All targets remain in view, including
                // the entire 3 m spawn radius. Use identical meshes at all sizes.
                float radius = std::sqrt(float(size)) * .16f + 3.5f;
                vp[0][0] = 1 / radius;
                vp[1][1] = -1 / (radius * .5f + 2);
                // Match count, initial placement, mesh, camera, culling and draw.
                // Replace only the simulation step. Seed the reference once,
                // outside timing, then leave the wall clock paused at tick zero.
                if (reference) {
                    check(burst.trigger({1, 1, 1, 2, 0, 1}) && frame(0), "initial placement");
                    auto particles = read<MeshParticleGpu>(burst.mesh()->particlesBuffer, size);
                    for (auto& p : particles) {
                        p.angVelGrav = {0, .25f, 0, 0};
                        p.posLife.w = 120;
                        p.params.x = 1 / 120.f;
                    }
                    rm.UploadDataToBuffer(burst.mesh()->particlesBuffer,
                                          particles.data(),
                                          particles.size() * sizeof(MeshParticleGpu),
                                          PipelineStageBit_Compute,
                                          AccessFlags::ShaderRead | AccessFlags::ShaderWrite);
                }
                if (reference)
                    referenceProgram = burst.mesh()->simProgram;
                legacy = reference;
                PoseProvider pose;
                if (mode == Case::Rigid)
                    pose = [](uint32_t t) { return Sample{panelPose(t), 1, false}; };
                for (unsigned run = 0; run < 3; ++run) {
                    std::map<std::string, std::vector<double>> samples;
                    for (uint32_t i = 0; i < 720; ++i, ++tick) {
                        if (!reference && size && i % 60 == 0) {
                            auto start = Clock::now();
                            check(burst.trigger({1, 1, ++generation, 2, tick, 1}), "trigger");
                            if (i >= 120)
                                samples["CPUevent"].push_back(
                                    std::chrono::duration<double, std::milli>(Clock::now() - start)
                                        .count());
                        }
                        check(frame(reference ? 0 : tick, pose, visible) == bool(size),
                              "benchmark ready");
                        if (i >= 120) {
                            samples["CPUdeclare"].push_back(submitMs);
                            auto retired = swap.GetRetiredGpuTimings();
                            if (retired.frameMs >= 0)
                                samples["frame"].push_back(retired.frameMs);
                            for (auto& pass : retired.passes)
                                if (pass.valid)
                                    samples[pass.name].push_back(pass.milliseconds);
                        }
                    }
                    std::cerr << "[bench] mode="
                              << (!visible                ? "hidden"
                                  : mode == Case::Skinned ? "skinned"
                                  : panel                 ? "rigid"
                                  : reference             ? "legacy"
                                  : size                  ? "wall"
                                                          : "idle")
                              << " slots=" << size << " run=" << run + 1
                              << " bytes=" << burst.stats().bytes;
                    for (auto& [key, v] : samples) {
                        std::sort(v.begin(), v.end());
                        std::cerr << " " << key << "=" << v[v.size() / 2] << "/"
                                  << v[(v.size() * 95 - 1) / 100] << "/" << v.size();
                    }
                    std::cerr << "\n";
                    if (size) {
                        auto cmd =
                            read<tour::PlacementIndirectCmd>(burst.mesh()->indirectBuffer, 1)[0];
                        check(cmd.instanceCount == (visible ? size : 0), "benchmark visibility");
                    }
                }
                legacy = false;
                burst.destroy(rg, budget);
            }
    }
    void verifySurface(bool removed, bool skinned = false) {
        auto prog = Program::preset(Kernel::Surface);
        prog.values[3] = 0.5f;
        if (skinned)
            prog.target = skinnedPanel;
        auto b = builtInBinding(compile("follow", 2, prog));
        budget.limit = 512;
        if (skinned) {
            check(!burst.create(rm, rg, swap.framesInFlight(), b, budget, true, panelVertices - 1),
                  "invalid pose index");
            budget.poseLimitBytes = 1;
            check(!burst.create(rm, rg, swap.framesInFlight(), b, budget, true) &&
                      !budget.poseBytes && !budget.reserved,
                  "reject oversized pose");
            budget.poseLimitBytes = Budget{}.poseLimitBytes;
        }
        check(burst.create(rm, rg, swap.framesInFlight(), b, budget, true), "surface create");
        check(burst.stats().poseBytes == budget.poseBytes &&
                  budget.poseBytes ==
                      (skinned ? sizeof(glm::vec4) * panelVertices * 8 * swap.framesInFlight() : 0),
              "pose reservation");
        Event e{2, 7, 9, 2, 0, 1};
        check(burst.trigger(e), "surface event");
        glm::vec4 points[panelVertices];
        auto source = [&](uint32_t t) {
            auto tick = t >= 8 && t < 12 ? 8 : t;
            auto m = panelPose(tick);
            m[0] = -m[0];
            if (!skinned)
                return Sample{m, removed && t >= 18 ? 0u : 1u, false};
            check(skinPanel(tick, points), "panel skinning");
            // Reuse a single CPU scratch span across catch-up ticks.
            return Sample{
                m,
                b.source.topology,
                false,
                std::span(points).first(removed && t >= 18 ? panelVertices - 1 : panelVertices)};
        };
        uint32_t samples = 0;
        PoseProvider provider = [&](uint32_t t) {
            check(t == samples++, "missing or repeated simulation tick");
            return source(t);
        };
        std::vector<Tracker> reference(256);
        std::vector<Attachment> refs;
        for (uint32_t i = 0; i < 256; ++i)
            refs.push_back(attach(b.source, b.plan.params.seed, i));
        float worst = 0, vel = 0;
        for (uint32_t t = 0; t <= 60; ++t) {
            auto sample = source(t);
            for (uint32_t i = 0; i < 256; ++i)
                reference[i].tick(sample.topology ? &b.source : nullptr,
                                  refs[i],
                                  sample.model,
                                  b.plan.params.offset,
                                  b.plan.params.speedLimit,
                                  t == 30 || (removed && t >= 18),
                                  sample.positions);
            if (t % (skinned ? 8 : 3) && t != 60)
                continue;
            bool visible = t < 6 || t > 21;
            check(frame(t, provider, visible), "surface frame");
            auto particles = read<MeshParticleGpu>(burst.mesh()->particlesBuffer, 256);
            auto ids = read<Identity>(burst.identities(), 256);
            auto cmd = read<tour::PlacementIndirectCmd>(burst.mesh()->indirectBuffer, 1)[0];
            check(cmd.instanceCount == (visible ? 256 : 0), "camera culling");
            for (uint32_t slot = 0; slot < 256; ++slot) {
                uint32_t i = 255 - slot;
                auto& p = particles[slot];
                check(ids[slot].target == refs[i].triangle, "stable triangle");
                check(glm::length(glm::vec3(p.angVelGrav) - refs[i].weights) < 1e-5f,
                      "uniform barycentrics");
                worst = std::max(worst,
                                 glm::length(glm::vec3(p.posLife) - reference[i].state.position));
                vel =
                    std::max(vel, glm::length(glm::vec3(p.velSize) - reference[i].state.velocity));
            }
        }
        check(samples == (removed ? 19u : 30u), "sampling beyond release");
        std::cerr << "[motion] surface " << (skinned ? "skinned " : "rigid ")
                  << (removed ? "removed" : "timed") << " max position delta " << worst
                  << " m, velocity " << vel << " m/s\n";
        check(worst < .001f && vel < .001f && burst.stats().released, "surface mismatch");
        if (removed)
            check(!burst.stats().warning.empty(), "missing source diagnostic");
        if (skinned) {
            ++e.generation;
            check(burst.trigger(e) && !frame(0, [](uint32_t) { return Sample{}; }) &&
                      burst.stats().expired && !burst.stats().counts.granted,
                  "absent at spawn");
            ++e.generation;
            check(burst.trigger(e) && frame(0) && frame(8) && !burst.stats().released &&
                      burst.stats().warning.empty(),
                  "built-in panel restart");
            auto panelState = read<MeshParticleGpu>(burst.mesh()->particlesBuffer, 256);
            check(skinPanel(8, points), "restart panel skinning");
            Tracker restart;
            restart.tick(&b.source,
                         refs.front(),
                         glm::mat4(1),
                         b.plan.params.offset,
                         b.plan.params.speedLimit,
                         false,
                         points);
            check(glm::distance(glm::vec3(panelState.back().posLife), restart.state.position) <
                      .001f,
                  "built-in panel position after restart");
        }
        burst.destroy(rg, budget);
        check(!budget.poseBytes, "return pose storage");
    }
    void verifyPack(const char* path) {
        tour::ContentRegistry registry;
        std::string error;
        if (!registry.DiscoverPak("effects", path, error))
            throw std::runtime_error(error);
        const auto* asset =
            registry.Find(smvk::kCatalogKindParticleEffect, "content/assembly.tourfx");
        check(asset, "fixture effect identity");
        EffectPlan plan;
        if (!loadEffect(registry, asset->id, plan, error))
            throw std::runtime_error(error);
        EffectPlayer world(9, 4, CaptureBudget{}, maxSlots + 256);
        Launch launch{7, 1};
        check(world.play(plan, launch, error) && !world.play(plan, launch, error),
              "duplicate launch");
        auto pixels = [&] {
            std::vector<uint8_t> result(size_t(extent.width) * extent.height * 4);
            check(
                rm.DownloadDataFromImage(
                    color.image, ImageLayout::ColorAttachmentOptimal, result.data(), result.size()),
                "read image");
            return result;
        };
        auto present = [&] {
            rg.NewFrame();
            auto fb = swap.AcquireFramebuffer();
            auto& base = rg.AddPass("TestWorld");
            base.SetExtent(extent)
                .SetColor({color.logical},
                          AttachmentLoadOp::Clear,
                          AttachmentStoreOp::Store,
                          ClearColor(0, 0, 0, 1))
                .SetDepth(depth.logical,
                          AttachmentLoadOp::Clear,
                          AttachmentStoreOp::Store,
                          ClearDepthStencil(0, 0))
                .SetRecordFn(&RecordNoop);
            world.record(rm,
                         rg,
                         swap.framesInFlight(),
                         fb.frameIndex,
                         vp,
                         extent,
                         color.logical,
                         depth.logical);
            rm.UpdateDescriptors(fb.frameIndex);
            FrameContext fc{};
            fc.rg = &rg;
            rg.Execute(fb, &fc);
            swap.EndAndPresentFramebuffer(fb);
            return pixels();
        };
        // Present the cooked effect first so no preview state or resource
        // can satisfy a missing reference.
        auto first = present();
        check(world.slots().reserved == 256 && world.tick() == 0 && first == present(),
              "paused launch");
        world.advance(2.);
        auto wall = present();
        check(world.tick() == 120 && wall != first && wall == present(), "wall did not settle");
        auto& report = world.inspect(7)->sinks.at(2);
        check(report.hasMeasurement && report.measured.granted == 256, "package counters");
        auto binding = builtInBinding(compile("preview", 2, Program::preset(Kernel::Wall)));
        binding.color = glm::vec4(tour::Attributes{}.color, 0);
        check(burst.create(rm, rg, swap.framesInFlight(), binding, budget, true) &&
                  burst.trigger(Event{9, 7, 1, 2, 0, 1}),
              "reference");
        check(frame(0) && pixels() == first && frame(120) && pixels() == wall,
              "cooked preview pixel mismatch");
        burst.destroy(rg, budget);
        check(world.play(plan, Launch{8, 1}, error), "second owner");
        check(present() == wall && world.inspect(8)->sinks.at(2).counts.dropped == 256,
              "failed grant");
        check(world.stop(8, 1) && !world.stop(7, 2), "stale stop");
        world.advance(3.);
        auto clear = present();
        check(clear != wall, "world expiry");
        for (unsigned i = 0; i <= swap.framesInFlight(); ++i)
            check(clear == present(), "parked presentation");
        check(!world.slots().reserved && world.inspect(7)->sinks.at(2).measured.expired == 256,
              "expired capacity not returned");
        launch.generation = 2;
        check(world.play(plan, launch, error) && present() == first, "owner restart");
        check(world.stop(7, 2) && present() == clear && !world.inspect(7), "owner stop");
        world.clear(rm, rg);
        check(!world.slots().reserved && world.instances().empty(), "world teardown");
        std::cerr << "[motion] cold asset " << asset->id << " revision " << plan.revision
                  << " ticks 0/120 byte-identical to preview, expiry, retry, pressure, stop OK\n";
    }
    void verifyWall(uint32_t slots) {
        auto b = builtInBinding(compile("wall", 2, Program::preset(Kernel::Wall)));
        budget.continuous = 64;
        budget.limit = slots + budget.continuous;
        auto create = [&](bool strict) {
            return burst.create(rm, rg, swap.framesInFlight(), b, budget, strict);
        };
        if (slots < 256)
            check(!create(true) && budget.reserved == 0, "strict capacity");
        check(create(false) && budget.available() == 0, "wall reservation");
        Event e{1, 5, 7, 2, 0, 75};
        check(burst.trigger(e) && !burst.trigger(e), "event identity");
        float maxError = 0;
        for (uint32_t tick : {0, 0, 1, 30, 51, 120}) {
            check(frame(tick), "active");
            auto particles = read<MeshParticleGpu>(burst.mesh()->particlesBuffer, slots);
            auto ids = read<Identity>(burst.identities(), slots);
            auto counters = read<Counters>(burst.counters(), 1)[0];
            check(counters.requested == 256 && counters.granted == slots &&
                      counters.dropped == 256 - slots && !counters.expired,
                  "counters");
            std::set<uint32_t> seen;
            for (uint32_t i = 0; i < slots; i++) {
                auto& p = particles[i];
                auto& id = ids[i];
                check(id.owner == 5 && id.generation == 7 && id.target < slots &&
                          seen.insert(id.target).second,
                      "slot assignment");
                auto pose = wallPose(b.plan.params, b.targets[id.target], id.target, tick);
                float error = glm::length(glm::vec3(p.posLife) - pose.position);
                maxError = std::max(maxError, error);
                check(error < .001f && p.posLife.w > 0 && p.rot == glm::vec4(0, 0, 0, 1),
                      "pose mismatch");
            }
        }
        auto cmd = read<tour::PlacementIndirectCmd>(burst.mesh()->indirectBuffer, 1)[0];
        check(cmd.instanceCount == slots && cmd.indexCount == 36, "indirect wall");
        std::vector<uint8_t> pixels(size_t(extent.width) * extent.height * 4);
        check(rm.DownloadDataFromImage(
                  color.image, ImageLayout::ColorAttachmentOptimal, pixels.data(), pixels.size()),
              "color readback");
        size_t covered = 0;
        for (size_t i = 0; i < pixels.size(); i += 4)
            covered += pixels[i] > 0;
        check(covered > slots * 40, "empty wall");
        check(!frame(300) && !burst.trigger(e), "expiry");
        check(read<Counters>(burst.counters(), 1)[0].expired == slots &&
                  read<uint32_t>(burst.mesh()->freeListBuffer, 1)[0] == slots,
              "free list");
        for (unsigned i = 0; i <= swap.framesInFlight(); ++i)
            check(!frame(300), "parked");
        const auto& stats = burst.stats();
        check(stats.hasMeasurement && stats.measuredTick == 300 &&
                  stats.measured.requested == 256 && stats.measured.granted == slots &&
                  stats.measured.dropped == 256 - slots && stats.measured.expired == slots,
              "retired flight counters");
        e.generation++;
        e.tick = 301;
        auto oldPool = BufferHandle(burst.mesh()->particlesBuffer);
        auto changed = b.plan;
        changed.params.radius *= 0.25f;
        check(burst.retune(changed, b.color, b.size, e) && frame(301), "restart");
        check(!burst.stats().hasMeasurement && !burst.stats().measured.expired,
              "previous generation retained");
        check(BufferHandle(burst.mesh()->particlesBuffer) == oldPool,
              "parameter edit reallocated GPU pool");
        check(read<Identity>(burst.identities(), 1)[0].generation == 8, "stale identity");
        std::cerr << "[motion] requested 256 granted " << slots << " omitted " << 256 - slots
                  << " covered " << covered << " max position delta " << maxError << " m\n";
        burst.destroy(rg, budget);
        check(!budget.reserved, "budget leak");
    }
};
} // namespace
int TestParticleMotionGpu(smvk::ResourceManager& rm,
                          smvk::RenderGraph& rg,
                          smvk::Swapchain& swap,
                          bool bench,
                          bool screen,
                          const char* packed) try {
    if (screen) {
        for (auto extent : {Extent2D{1920, 1080}, Extent2D{3840, 2160}}) {
            ScreenFixture f(rm, rg, swap, extent, Format::RGBA8_SRGB);
            if (bench)
                f.benchmark();
            else
                f.verify();
            (void)f.pixels(); // retire the last submission outside the timed interval
        }
        return 0;
    }
    Fixture f(rm, rg, swap);
    if (packed) {
        f.verifyPack(packed);
        return 0;
    }
    if (bench) {
        f.benchmark();
        return 0;
    }
    f.verifyWall(256);
    f.verifyWall(200);
    f.verifySurface(false);
    f.verifySurface(true);
    f.verifySurface(false, true);
    f.verifySurface(true, true);
    return 0;
} catch (const std::exception& e) {
    std::cerr << "[motion] FAIL " << e.what() << '\n';
    return 1;
}
