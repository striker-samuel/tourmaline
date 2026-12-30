// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_particle_stage.h"
#include "editor_app.h"
#include "editor_tcp_pixels.h"
#include <Engine/Camera/camera.h>
#include <Engine/Renderer/vertex_layouts.h>
#include <Engine/Rendergraph/renderer.h>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <glm/gtc/matrix_transform.hpp>
#include <imgui_impl_vulkan.h>
#include <stb_image_write.h>

namespace editor {
namespace {
using particles::Stage;
struct Dispatch {
    smvk::ShaderProgram* shader;
    smvk::ParticlesEmitPush emit{};
    smvk::ParticlesSimPush sim{};
};
struct Raster {
    smvk::ShaderProgram* shader;
    smvk::ParticlesDrawPush push{};
};
void recordEmit(smvk::CommandBuffer& cmd, const smvk::FrameContext& fc, const smvk::PassData& pd) {
    auto& d = fc.rg->FrameData().Get<Dispatch>(pd.frameSlot);
    cmd.BindComputePipeline(*d.shader);
    cmd.PushConstants(0, sizeof(d.emit), &d.emit, smvk::ShaderStage::All);
    cmd.Dispatch(d.emit.emitterCount, 1, 1);
}
void recordSimulation(smvk::CommandBuffer& cmd,
                      const smvk::FrameContext& fc,
                      const smvk::PassData& pd) {
    auto& d = fc.rg->FrameData().Get<Dispatch>(pd.frameSlot);
    cmd.BindComputePipeline(*d.shader);
    cmd.PushConstants(0, sizeof(d.sim), &d.sim, smvk::ShaderStage::All);
    cmd.Dispatch(smvk::Particles::SimGroupsFor(d.sim.maxParticles, 64), 1, 1);
}
void recordSprites(smvk::CommandBuffer& cmd,
                   const smvk::FrameContext& fc,
                   const smvk::PassData& pd) {
    auto& d = fc.rg->FrameData().Get<Raster>(pd.frameSlot);
    cmd.BindRenderPipeline(*d.shader,
                           tour::Empty,
                           smvk::DepthSettings::Disabled(),
                           smvk::StencilSettings::DefaultDisabled(),
                           smvk::BlendSettings::Mixed(),
                           smvk::MSAASettings::Count1(),
                           smvk::RasterSettings{.cullMode = smvk::CullMode::None});
    cmd.PushConstants(0, sizeof(d.push), &d.push, smvk::ShaderStage::All);
    cmd.Draw(6, d.push.maxParticles, 0, 0);
}
} // namespace
ImTextureID EditorApp::PrepareParticleStage() {
    if (!m_context || !m_rendergraph || !m_swapchain || !m_imgui)
        return 0;
    if (m_particleStage)
        return m_particleStage->texture;
    m_particleStage = std::make_unique<Stage>();
    auto& gpu = *m_particleStage;
    auto& ctx = *m_context;
    auto& rg = *m_rendergraph;
    const auto flights = m_swapchain->framesInFlight();
    smvk::ParticlesDesc desc;
    desc.maxParticles = Stage::capacity;
    desc.name = "particle lab";
    if (!gpu.pool.Ensure(ctx, rg, flights, desc))
        return 0;
    gpu.uniforms = ctx.CreateBuffer(
        sizeof(tour::FrameUniforms) * flights, smvk::BufferType_Uniform, "lab camera");
    if (gpu.uniforms.empty())
        return 0;
    gpu.uniformLogical = rg.AddExternalBuffer(gpu.uniforms, "lab camera");
    smvk::ImageCreateInfo ci{};
    ci.extent = {Stage::extent.width, Stage::extent.height, 1};
    ci.format = smvk::Format::RGBA8_SRGB;
    ci.usage = smvk::ImageUsage::ColorAttachment | smvk::ImageUsage::TransferSrc |
               smvk::ImageUsage::Sampled;
    ci.mipLevels = ci.arrayLayers = 1;
    ci.name = "particle lab";
    gpu.image = ctx.CreateImage(ci, nullptr);
    if (gpu.image.empty())
        return 0;
    smvk::ImageViewCreateInfo vci{};
    vci.viewType = smvk::ImageViewType::View2D;
    vci.format = smvk::Format::Undefined;
    vci.subresourceRange = {smvk::ImageAspect::Color, 0, 1, 0, 1};
    vci.name = "particle lab";
    gpu.view = ctx.CreateImageView(gpu.image, vci);
    if (gpu.view.empty())
        return 0;
    gpu.logical = rg.AddExternalImageView(gpu.view, ci.format, "particle lab");
    if (gpu.logical.empty() || gpu.uniformLogical.empty())
        return 0;
    gpu.texture = RegisterPreviewImage(gpu.view);
    return gpu.texture;
}

void particles::Stage::releaseMotion(smvk::ResourceManager& ctx, smvk::RenderGraph& rg) {
    screen.cancel(ctx, rg);
    screenSink = 0;
    for (auto& [id, burst] : bursts)
        burst.destroy(rg, budget);
    bursts.clear();
    if (!depthLogical.empty())
        rg.FreeImageView(depthLogical);
    depthLogical = {};
    depthView = {};
    depth = {};
}
bool particles::Stage::prepareDepth(smvk::ResourceManager& ctx, smvk::RenderGraph& rg) {
    if (!depthLogical.empty())
        return true;
    smvk::ImageCreateInfo ci{};
    ci.extent = {extent.width, extent.height, 1};
    ci.format = smvk::Format::D32_Float;
    ci.usage = smvk::ImageUsage::DepthStencilAttachment;
    ci.mipLevels = ci.arrayLayers = 1;
    ci.name = "particle lab depth";
    depth = ctx.CreateImage(ci, nullptr);
    if (depth.empty())
        return false;
    smvk::ImageViewCreateInfo vci{.viewType = smvk::ImageViewType::View2D,
                                  .format = ci.format,
                                  .subresourceRange = {smvk::ImageAspect::Depth, 0, 1, 0, 1},
                                  .name = ci.name};
    depthView = ctx.CreateImageView(depth, vci);
    if (depthView.empty())
        return false;
    depthLogical = rg.AddExternalImageView(depthView, ci.format, ci.name);
    return !depthLogical.empty();
}
void EditorApp::DropParticleStage() {
    if (!m_particleStage)
        return;
    auto& gpu = *m_particleStage;
    if (gpu.texture)
        ImGui_ImplVulkan_RemoveTexture(reinterpret_cast<VkDescriptorSet>(ImU64(gpu.texture)));
    if (!gpu.logical.empty())
        m_rendergraph->FreeImageView(gpu.logical);
    if (!gpu.uniformLogical.empty())
        m_rendergraph->FreeBuffer(gpu.uniformLogical);
    gpu.releaseMotion(*m_context, *m_rendergraph);
    gpu.pool.Destroy(*m_rendergraph);
    gpu.pool.DestroyShaders();
    m_particleStage.reset();
}

void EditorApp::RecordParticleStage(uint32_t flight) {
    auto& lab = ActiveParticleLab();
    auto& state = lab.playback;
    if (!m_particleStage || !m_particleStage->texture)
        return;
    if (!m_particleStageWanted || state.mode == particles::PreviewMode::Off) {
        if (!m_particleStage->depthLogical.empty()) {
            m_particleStage->releaseMotion(*m_context, *m_rendergraph);
            m_particleStage->revision = 0;
        }
        return;
    }
    auto& gpu = *m_particleStage;
    auto& pool = gpu.pool;
    auto& ctx = *m_context;
    auto& rg = *m_rendergraph;
    auto rows = lab.isolatedRows();
    // Invalidate only the lab's own slots. The normal simulation shader
    // returns old generations to the free list, even while paused.
    const bool project = m_workspace == Workspace::Particles;
    bool reset =
        gpu.project != project || gpu.revision != lab.revision || gpu.rowCount != rows.size();
    if (reset) {
        gpu.generation = gpu.generation % 0xffffffu + 1;
        gpu.project = project;
        gpu.revision = lab.revision;
        gpu.rowCount = uint32_t(rows.size());
    }
    for (auto& row : rows)
        row.tail.x = float(gpu.generation);
    gpu.shown = m_frameCounter;
    // Keep a frozen image sampleable without uploading uniforms or
    // drawing the entire pool on every editor frame.
    if (!reset && !state.playing && !state.step && gpu.camera == state.camera &&
        gpu.orthographic == state.orthographic && rows.size() == gpu.lastRows.size() &&
        (rows.empty() ||
         !std::memcmp(rows.data(), gpu.lastRows.data(), rows.size() * sizeof(rows[0])))) {
        for (auto& [id, burst] : gpu.bursts)
            burst.collect(ctx, flight);
        return;
    }
    gpu.camera = state.camera;
    gpu.orthographic = state.orthographic;
    gpu.lastRows = rows;
    const auto count = pool.UpdateEmitters(ctx, flight, rows.data(), gpu.rowCount);
    const bool animated = !lab.graph.programs.empty() && project && lab.motionSink();
    const float dt = count || animated ? lab.advance(ImGui::GetIO().DeltaTime) : 0.f;
    const uint64_t emitters = pool.EmittersAddress(ctx, flight);
    if (count && dt > 0) {
        auto& pass = pool.AddEmitPass(rg, "LabEmit");
        auto& d = rg.PassFrameData<Dispatch>(pass);
        d = {};
        d.shader = &pool.emitProgram;
        d.emit.emitters = emitters;
        d.emit.emitterState = pool.EmitterStateAddress(ctx);
        d.emit.particles = pool.ParticlesAddress(ctx);
        d.emit.freeList = pool.FreeListAddress(ctx);
        d.emit.emitterCount = count;
        d.emit.maxParticles = Stage::capacity;
        d.emit.dt = dt;
        d.emit.frameSeed = state.tick;
        d.emit.time = state.seconds;
        pass.SetRecordFn(&recordEmit);
    }
    if (count && (dt > 0 || reset)) {
        auto& pass = pool.AddSimPass(rg, "LabSim");
        auto& d = rg.PassFrameData<Dispatch>(pass);
        d = {};
        d.shader = &pool.simProgram;
        d.sim.particles = pool.ParticlesAddress(ctx);
        d.sim.freeList = pool.FreeListAddress(ctx);
        d.sim.emitters = emitters;
        d.sim.dt = dt;
        d.sim.maxParticles = Stage::capacity;
        pass.SetRecordFn(&recordSimulation);
    }
    const auto [yaw, pitch, radius] = state.camera;
    const float a = glm::radians(yaw), b = glm::radians(pitch);
    const glm::vec3 eye =
        radius * glm::vec3(std::cos(b) * std::sin(a), std::sin(b), std::cos(a) * std::cos(b));
    tour::FrameUniforms frame{};
    frame.view = tour::SafeLookAt(eye, glm::vec3(0));
    const float aspect = float(Stage::extent.width) / Stage::extent.height;
    const float h = radius * std::tan(glm::radians(22.f));
    frame.proj = state.orthographic
                     ? glm::orthoRH_ZO(-h * aspect, h * aspect, -h, h, 200000.f, .02f)
                     : tour::MakeReversedZProjRH(glm::radians(44.f), aspect, .02f, 200000.f);
    frame.proj[1][1] *= -1.f;
    frame.viewProj = frame.proj * frame.view;
    frame.invView = glm::inverse(frame.view);
    frame.cameraPos = eye;
    frame.exposure = 1.f;
    frame.time = state.seconds;
    const size_t offset = size_t(flight) * sizeof(frame);
    const auto stages = smvk::PipelineStageBit_Vertex | smvk::PipelineStageBit_Fragment;
    ctx.UploadDataToBuffer(
        gpu.uniforms, &frame, sizeof(frame), stages, smvk::AccessFlags::ShaderRead, 0, offset);

    auto destination = gpu.logical;
    bool rendered = false;
    if (!animated && !gpu.depthLogical.empty())
        gpu.releaseMotion(ctx, rg);
    if (animated && gpu.prepareDepth(ctx, rg)) {
        auto wanted = [&](uint32_t id) {
            return state.mode == particles::PreviewMode::Solo ? state.solo == id
                                                              : lab.origins.contains(id);
        };
        if (reset) {
            gpu.screen.cancel(ctx, rg);
            gpu.screenSink = 0;
            std::erase_if(gpu.bursts, [&](auto& entry) {
                if (lab.graph.programs.contains(entry.first) && wanted(entry.first))
                    return false;
                entry.second.destroy(rg, gpu.budget);
                return true;
            });
            for (auto& [id, program] : lab.graph.programs) {
                if (!wanted(id))
                    continue;
                auto plan = tour::motion::compile("preview", id, program);
                if (!plan) {
                    lab.notice = plan.error;
                    continue;
                }
                if (plan.kernel == tour::motion::Kernel::Fracture) {
                    if (auto old = gpu.bursts.find(id); old != gpu.bursts.end()) {
                        old->second.destroy(rg, gpu.budget);
                        gpu.bursts.erase(old);
                    }
                    const tour::motion::Event event{1, id, gpu.generation, id, 0, gpu.generation};
                    if (gpu.screen.request(event,
                                           1,
                                           std::make_shared<tour::motion::Binding>(
                                               tour::motion::builtInBinding(plan))))
                        gpu.screenSink = id;
                    else
                        lab.notice = gpu.screen.stats().warning;
                    continue;
                }
                tour::motion::Event event{1, id, gpu.generation, id, 0, gpu.generation};
                const auto tint = glm::vec4(lab.graph.attrs.at(id).color, 0);
                auto& burst = gpu.bursts[id];
                if (burst.retune(plan, tint, 1, event))
                    continue;
                auto binding = tour::motion::builtInBinding(plan);
                auto why = binding.validate();
                if (!why.empty()) {
                    lab.notice = "Stale preview. " + why;
                    continue;
                }
                binding.color = tint;
                burst.destroy(rg, gpu.budget);
                if (!burst.create(ctx, rg, m_swapchain->framesInFlight(), binding, gpu.budget) ||
                    !burst.trigger(event)) {
                    lab.notice = burst.stats().warning;
                    continue;
                }
            }
        }
        if (gpu.screenSink) {
            const tour::motion::View view{1, 1, Stage::extent, smvk::Format::RGBA8_SRGB};
            destination =
                gpu.screen.route(ctx, rg, gpu.captures, view, state.tick, gpu.logical).target;
            rendered = gpu.plate.draw(ctx, rg, destination, Stage::extent, uint32_t(state.tick));
            if (!rendered)
                lab.notice = "Calibration plate unavailable.";
        }
        bool depthWritten = false;
        for (auto& [id, burst] : gpu.bursts) {
            tour::motion::PoseProvider source;
            if (auto it = lab.graph.programs.find(id);
                it != lab.graph.programs.end() && it->second.target == "surface.panel")
                source = [](uint32_t t) {
                    return tour::motion::Sample{tour::motion::panelPose(t), 1, false};
                };
            if (!burst.prepare(ctx, rg, flight, state.tick, frame.viewProj, source))
                continue;
            auto& pass = rg.AddPass("LabMesh");
            auto load = rendered ? smvk::AttachmentLoadOp::Load : smvk::AttachmentLoadOp::Clear;
            pass.SetExtent(Stage::extent)
                .SetColor({destination},
                          load,
                          smvk::AttachmentStoreOp::Store,
                          smvk::ClearColor(.029f, .036f, .05f, 1))
                .SetDepth(gpu.depthLogical,
                          depthWritten ? smvk::AttachmentLoadOp::Load
                                       : smvk::AttachmentLoadOp::Clear,
                          smvk::AttachmentStoreOp::Store,
                          smvk::ClearDepthStencil(0, 0));
            burst.draw(rg, pass);
            depthWritten = true;
            rendered = true;
        }
    }
    if (count || !rendered) {
        // All graph sprite sinks compile to premultiplied dust. Use the same
        // shader and blend as the world, without a scene depth attachment.
        auto& draw = rg.AddPass("LabSprites");
        draw.SetExtent(Stage::extent)
            .SetColor({destination},
                      rendered ? smvk::AttachmentLoadOp::Load : smvk::AttachmentLoadOp::Clear,
                      smvk::AttachmentStoreOp::Store,
                      smvk::ClearColor(.029f, .036f, .05f, 1));
        smvk::BufferSyncRequest read{};
        read.barrierMasks.stageMask = stages;
        read.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
        draw.AddBufferHint(pool.particlesLogical, read);
        draw.AddBufferHint(pool.emittersLogical, read);
        draw.AddBufferHint(gpu.uniformLogical, read);
        auto& d = rg.PassFrameData<Raster>(draw);
        d = {};
        d.shader = &pool.drawProgram;
        d.push.frameUniforms = ctx.GetBufferDeviceAddress(gpu.uniforms) + offset;
        d.push.particles = pool.ParticlesAddress(ctx);
        d.push.emitters = emitters;
        d.push.maxParticles = Stage::capacity;
        d.push.renderMode = 1;
        draw.SetRecordFn(count ? &recordSprites : &smvk::RecordNoop);
    }
    gpu.screen.composite(rg);
    smvk::ImageSyncRequest sample{};
    sample.layout = smvk::ImageLayout::ShaderReadOnlyOptimal;
    sample.barrierMasks.stageMask = smvk::PipelineStageBit_Fragment;
    sample.barrierMasks.accessMask = smvk::AccessFlags::ShaderRead;
    rg.AddComputePass("LabPreviewRelease")
        .AddImageHint(gpu.logical, sample)
        .SetRecordFn(&smvk::RecordNoop);
    gpu.frame = m_frameCounter;
}

tcp::Result EditorApp::TcpParticleStage(const particles::Command& request) {
    tcp::Result result;
    result.scene = m_tcpScene;
    auto& lab = ActiveParticleLab();
    auto& info = result.data.emplace<particles::Info>();
    if (auto* error = ParticleAction(request, info))
        return {error};
    info.stageReady = m_particleStageWanted && m_particleStage && m_particleStage->texture &&
                      m_particleStage->project == (m_workspace == Workspace::Particles) &&
                      m_particleStage->revision == lab.revision &&
                      m_particleStage->shown + 1 == m_frameCounter;
    if (request.control == particles::Transport::Status && request.id) {
        auto node = lab.graph.topology.nodes.find(request.id);
        if (node == lab.graph.topology.nodes.end() || node->second.type != tour::kEmitter)
            return {"invalid_emitter"};
        if (info.stageReady) {
            const auto& g = *m_particleStage;
            if (auto i = g.bursts.find(request.id); i != g.bursts.end()) {
                const auto& r = i->second.stats();
                info.gpu = {r.hasMeasurement,
                            r.measured.requested,
                            r.measured.granted,
                            r.measured.dropped,
                            r.measured.expired,
                            r.measuredTick,
                            r.measurementAge,
                            r.bytes};
            } else if (g.screenSink == request.id) {
                info.gpu.capture = uint32_t(g.screen.phase());
                info.gpu.bytes = g.screen.stats().bytes;
            }
        }
        return result;
    }
    if (request.control != particles::Transport::Pixels)
        return result;
    if (!info.stageReady)
        return {"stage_unavailable"};
    auto& px = result.data.emplace<tcp::PixelInfo>();
    px.width = Stage::extent.width;
    px.height = Stage::extent.height;
    px.view = tcp::View::Unlit;
    px.profile = "particles";
    px.frame = m_particleStage->frame;
    const smvk::ImageRegion3D area{0, 0, {0, 0, 0}, {px.width, px.height, 1}};
    std::vector<uint8_t> pixels(size_t(px.width) * px.height * 4);
    if (!m_context->DownloadImageRegion(
            m_particleStage->image, smvk::ImageLayout::ShaderReadOnlyOptimal, area, pixels) ||
        !tcp::summarizePixels(px, pixels, false))
        return {"readback_failed"};

    // Only the disposable automated replay may write images. Use its
    // startup directory, never paths from the wire or a live project.
    const auto* replay = std::getenv("TOURMALINE_EDITOR_BRUSH_REPLAY");
    const bool assets =
        replay && std::string_view(replay) == "tcp-assets" && m_workspace == Workspace::Particles;
    if (m_discardOnExit && (assets || (m_replay.tcpFollowup && m_replay.passed))) {
        static const char* directory = std::getenv("TOURMALINE_EDITOR_BRUSH_CAPTURE");
        static unsigned captures = 0;
        if (directory && *directory && captures < 8) {
            const auto path = std::filesystem::path(directory) /
                              ("particle-" + std::to_string(captures++) + ".png");
            std::error_code ec;
            for (size_t i = 3; i < pixels.size(); i += 4)
                pixels[i] = 255;
            if (std::filesystem::exists(path, ec) || ec ||
                !stbi_write_png(
                    path.string().c_str(), px.width, px.height, 4, pixels.data(), 4 * px.width))
                return {"capture_failed"};
        }
    }
    return result;
}
} // namespace editor
