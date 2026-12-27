// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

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
    void create(ResourceManager& ctx, RenderGraph& rg, Extent2D extent, bool depth) {
        ImageCreateInfo ci{};
        ci.extent = {extent.width, extent.height, 1};
        ci.format = depth ? Format::D32_Float : Format::RGBA8_UNorm;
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
        rm.UpdateDescriptors();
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
        for (bool reference : {false, true})
            for (unsigned size : {0, 256, 4096, 65536}) {
                if (reference && !size)
                    continue;
                budget = {};
                uint32_t generation = 0, tick = 0;
                if (size) {
                    auto source = Program::preset(Kernel::Wall);
                    source.count = size;
                    auto asset = fixture(compile("wall", 2, source));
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
                        check(frame(reference ? 0 : tick) == bool(size), "benchmark ready");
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
                              << (reference ? "legacy"
                                  : size    ? "wall"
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
                        check(cmd.instanceCount == size, "benchmark visibility");
                    }
                }
                legacy = false;
                burst.destroy(rg, budget);
            }
    }
    void verifySurface(bool removed) {
        auto prog = Program::preset(Kernel::Surface);
        prog.values[3] = 0.5f;
        auto b = fixture(compile("follow", 2, prog));
        budget.limit = 512;
        check(burst.create(rm, rg, swap.framesInFlight(), b, budget, true), "surface create");
        Event e{2, 7, 9, 2, 0, 1};
        check(burst.trigger(e), "surface event");
        auto source = [&](uint32_t t) {
            auto m = panelPose(t >= 8 && t < 12 ? 8 : t);
            m[0] = -m[0];
            return Sample{m, removed && t >= 18 ? 0u : 1u, false};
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
                                  t == 30);
            if (t % 3)
                continue;
            bool visible = t < 6 || t > 21;
            check(frame(t, source, visible), "surface frame");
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
        std::cerr << "[motion] surface " << (removed ? "removed" : "timed")
                  << " max position delta " << worst << " m, velocity " << vel << " m/s\n";
        check(worst < .001f && vel < .001f && burst.stats().released, "surface mismatch");
        if (removed)
            check(!burst.stats().warning.empty(), "missing source diagnostic");
        burst.destroy(rg, budget);
    }
    void verifyWall(uint32_t slots) {
        auto b = fixture(compile("wall", 2, Program::preset(Kernel::Wall)));
        budget.legacy = 64;
        budget.limit = slots + budget.legacy;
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
        e.generation++;
        e.tick = 301;
        auto oldPool = BufferHandle(burst.mesh()->particlesBuffer);
        auto changed = b.plan;
        changed.params.radius *= 0.25f;
        check(burst.retune(changed, b.color, b.size, e) && frame(301), "restart");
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
                          bool bench) try {
    Fixture f(rm, rg, swap);
    if (bench) {
        f.benchmark();
        return 0;
    }
    f.verifyWall(256);
    f.verifyWall(200);
    f.verifySurface(false);
    f.verifySurface(true);
    return 0;
} catch (const std::exception& e) {
    std::cerr << "[motion] FAIL " << e.what() << '\n';
    return 1;
}
