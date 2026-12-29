// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// WorldRendererElement: the control layer over WorldRenderer (see the
// header for the split). Everything here moved from WorldRenderer — the
// frame builder no longer polls input, owns keybinds, or drives modes.

#include <Engine/ImGui/crystal_fusion_style.h>
#include <Engine/Renderer/WorldRendererElement.h>

#include <algorithm>
#include <cstdio>
#include <iterator>
#include <nlohmann/json.hpp>

// The bench-turn yaw composes a world-space rotation quat directly.
#include <glm/gtc/quaternion.hpp>

namespace tour {

WorldRendererElement::WorldRendererElement(tour::App& host)
    : m_host(host), m_input(host.m_input), m_renderer(host) {}

void WorldRendererElement::SelectPreset(const std::string& name, bool giOnly) {
    RenderQualityConfig q;
    if (giOnly) {
        ApplyGiPreset(q, m_registry.gi.at(name));
        m_giPreset = name;
    } else {
        ApplyQualityPreset(q, m_registry, name);
        m_qualityPreset = name;
        m_giPreset = m_registry.quality.at(name).gi;
        // Only touch registered fields. Hosts can configure unrelated settings
        // (e.g. DLSS, filtering and EVSM) independently before attachment.
        m_renderer.m_cascadeResolution = q.cascadeResolution;
        m_renderer.m_cascadeMaxDistance = q.cascadeMaxDistance;
        m_renderer.m_contactShadowsEnabled = q.contactShadowsEnabled;
        m_renderer.m_rayTracedSunShadowsEnabled = q.rayTracedSunShadowsEnabled;
        m_renderer.m_renderScale = q.renderScale;
        m_renderer.m_ssrSteps = q.ssrSteps;
        m_renderer.m_ssrRefineSteps = q.ssrRefineSteps;
    }
    m_renderer.PushGiPreset(q);
    std::fprintf(
        stderr, "[Settings] quality=%s gi=%s\n", m_qualityPreset.c_str(), m_giPreset.c_str());
}

bool WorldRendererElement::onAttach() {
    if (!m_registryProvided)
        m_registry = SettingsRegistry::Load();
    m_qualityPreset.clear();
    m_giPreset.clear();
    if (!m_registry.active.empty())
        SelectPreset(m_registry.active, false);
    if (!m_renderer.onAttach())
        return false;
    // Loading baked assets turns their sampling switches on, and scene
    // effects can seed Automatic. Restore preset choices after the loaders,
    // respecting explicit startup selections and the solar bake path.
    if (!m_giPreset.empty()) {
        const auto& g = m_registry.gi.at(m_giPreset);
        const auto& pins = m_renderer.m_headlessPins;
        m_renderer.m_regEnabled = g.probes;
        m_renderer.m_giVolumesEnabled = g.volumes && !pins.giVolumesKilled;
        if (!pins.ambient && !pins.gi && !pins.ddgi && !pins.ddgiBakedOnly && !pins.iblKilled &&
            pins.ddgiSolarBakeDir.empty()) {
            RenderQualityConfig q;
            ApplyGiPreset(q, g);
            m_renderer.m_ambientMode = AmbientModeFromQuality(q.giMode);
        }
    }
    // Capture the registry that actually won, after startup pins and scene
    // loaders. A path alone is insufficient to reproduce a benchmark.
    const nlohmann::json settings = {{"source", m_registry.source},
                                     {"digest", m_registry.digest},
                                     {"quality", m_qualityPreset},
                                     {"gi", m_giPreset},
                                     {"effective",
                                      {{"ambient", int(m_renderer.m_ambientMode)},
                                       {"ddgi_policy", int(m_renderer.ActiveDdgiPolicy())},
                                       {"live_ddgi", m_renderer.LiveDdgiRequested()},
                                       {"intensity", m_renderer.m_giIntensity},
                                       {"lightmaps", m_renderer.m_lmEnabled},
                                       {"probes", m_renderer.m_regEnabled},
                                       {"volumes", m_renderer.m_giVolumesEnabled},
                                       {"shadow_resolution", m_renderer.m_cascadeResolution},
                                       {"shadow_distance", m_renderer.m_cascadeMaxDistance},
                                       {"contact_shadows", m_renderer.m_contactShadowsEnabled},
                                       {"ray_traced_sun", m_renderer.m_rayTracedSunShadowsEnabled},
                                       {"scale", m_renderer.m_renderScale},
                                       {"ssr_steps", m_renderer.m_ssrSteps},
                                       {"ssr_refine", m_renderer.m_ssrRefineSteps}}}};
    std::fprintf(stderr, "[Settings] resolved %s\n", settings.dump(-1, ' ', true).c_str());
    // Only the standalone host creates an ImGui context. Embedded renderers
    // disable the UI pass to avoid replacing the editor's event hook.
    if (m_renderer.m_passes.ui) {
        m_imgui = tour::MakeProcess<smvk::ImGuiOverlay>();
        smvk::ImGuiOverlayDesc desc{};
        desc.fontPath = "content/fonts/Roboto-Medium.ttf";
        desc.fontBaseSize = 16.0f;
        desc.traceTextureRetirement =
            m_renderer.m_headlessPins.textureViewerReplayFrame.has_value();
        desc.colorFormat = m_renderer.m_viewportResources.ui.format;
        if (!m_imgui->Init(
                *m_renderer.m_context, *m_renderer.m_swapchain, m_host.GetWindow(), desc)) {
            std::fprintf(stderr, "[WorldRendererElement] ImGui overlay unavailable\n");
            m_imgui.reset();
        } else {
            m_renderer.m_uiDpiScale = m_imgui->AppliedDpiScale();
            tour::ApplyCrystalFusionImGuiStyle();
            m_host.SetImGuiEventHook(&smvk::ImGuiOverlay::ProcessEvent);
            m_renderer.SetUiTextureService(
                {[this](smvk::TextureHandle texture, uint32_t sampler) -> uint64_t {
                     return m_imgui ? m_imgui->AddUserTexture(texture, sampler) : 0;
                 },
                 [this](smvk::ImageViewHandle view, uint32_t sampler) -> uint64_t {
                     return m_imgui ? m_imgui->AddUserTextureView(view, sampler) : 0;
                 },
                 [this](uint64_t id) {
                     if (m_imgui && id)
                         m_imgui->RetireUserTexture(id);
                 },
                 [this](float scale) {
                     if (m_imgui)
                         m_imgui->ApplyDpiScale(scale);
                 }});
            m_renderer.SetUiFrameService(
                [this](WorldRenderer& renderer, const WorldRenderer::DebugUiFrame& frame) {
                    if (!m_imgui || !frame.graph)
                        return;
                    m_imgui->NewFrame(frame.uiExtent);
                    renderer.DrawSettingsUi(frame);
                    if (m_gpuTrace)
                        m_gpuTrace->Draw(m_uiMode);
                    m_imgui->AddPass(*frame.graph,
                                     frame.uiTarget,
                                     frame.uiExtent,
                                     smvk::AttachmentLoadOp::Clear,
                                     smvk::ClearColor(0, 0, 0, 0));
                });
        }
    }
    // The renderer's gamepad CONFIG widgets + footer status read the
    // input through this back-pointer (status display, never control).
    m_renderer.SetInputForUi(&m_input);
    // Start in FPS mode (DISABLED): mouse captured for mouselook; the
    // I key / gamepad Start toggles to UI (NORMAL). The old renderer
    // onAttach did this right after its ImGui init.
    SetUIMode(false);
    m_lastGpuMemoryPoll = std::chrono::steady_clock::now();
    return true;
}

void WorldRendererElement::onDetach() {
    if (m_benchFinalEye) {
        const auto eye = *m_benchFinalEye;
        std::fprintf(stderr, "[bench] final eye %.3f,%.3f,%.3f\n", eye.x, eye.y, eye.z);
        m_benchFinalEye.reset();
    }
    SetGpuTraceVisible(false);
    m_renderer.onDetach();
    m_renderer.ReleaseUiPreviewBindings();
    m_renderer.SetUiFrameService({});
    m_renderer.SetUiTextureService({});
    if (m_imgui) {
        m_host.SetImGuiEventHook(nullptr);
        m_imgui->Shutdown();
        m_imgui.reset();
    }
}

void WorldRendererElement::onResize(smvk::Extent2D swapExtent) {
    (void)swapExtent;
    // The host recreated its swapchain — the renderer rebuilds its
    // swap views + temporal histories (it never recreates on its own).
    m_renderer.OnSwapchainRecreated();
}

void WorldRendererElement::onUpdate(float dt) {
    // Capture readback FIRST (TOURMALINE_CAPTURE / F7): the previous
    // frame's submit has landed by now (its present waited), so the
    // stall is free; the export lands one frame after the capture
    // frame.
    m_renderer.PollCaptureReadback();
    // Poll VMA-budget warnings at ~1 Hz using wall time, not simulation dt.
    // This is advisory telemetry only: no eviction or quality changes.
    if (m_renderer.m_context) {
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::chrono::duration<double>(now - m_lastGpuMemoryPoll).count();
        if (seconds >= 1.0) {
            m_lastGpuMemoryPoll = now;
            const auto warning = m_renderer.m_context->PollGpuMemoryWarning(seconds);
            if (warning.changed) {
                const char* state = "unavailable";
                switch (warning.state) {
                case smvk::GpuMemoryWarning::Healthy:
                    state = "healthy";
                    break;
                case smvk::GpuMemoryWarning::Pressure:
                    state = "pressure";
                    break;
                case smvk::GpuMemoryWarning::Critical:
                    state = "critical";
                    break;
                case smvk::GpuMemoryWarning::SpillSuspected:
                    state = "spill-suspected";
                    break;
                case smvk::GpuMemoryWarning::Unavailable:
                    break;
                }
                // Re-query on state transitions only; quiet frames do not
                // generate logs or extra memory diagnostics.
                uint64_t localUsage = 0, localBudget = 0;
                for (const auto& heap : m_renderer.m_context->GetGpuMemoryInfo()) {
                    if (heap.deviceLocal) {
                        localUsage += heap.usageBytes;
                        localBudget += heap.budgetBytes;
                    }
                }
                constexpr double MiB = 1024.0 * 1024.0;
                std::fprintf(
                    stderr,
                    "[GpuMemory] %s local=%.1f/%.1f MiB (%.1f%%)"
                    " nonlocal-growth=%.1f MiB (suspected spill is not confirmed eviction)\n",
                    state,
                    double(localUsage) / MiB,
                    double(localBudget) / MiB,
                    warning.localRatio * 100.0,
                    double(warning.nonlocalGrowthBytes) / MiB);
            }
        }
    }
    Update(dt);
    // Status push for the renderer's panel footer (display only).
    m_renderer.SetUiModeHint(m_uiMode);
}

void WorldRendererElement::onPostUpdate(float dt) {
    if (!m_automaticWorldTiming)
        return;
    // The default viewer chooses one simulation step per pump. This runs
    // after game elements, including when the subsequent draw is skipped.
    if (m_renderer.m_world)
        m_renderer.m_world->AdvanceAnimations(dt);
    m_defaultShaderTime += dt;
    WorldRenderTiming timing{};
    timing.shaderTimeSeconds = m_defaultShaderTime;
    timing.shaderDeltaSeconds = dt;
    timing.presentationDeltaSeconds = dt;
    if (!m_renderer.SubmitParticleStep(std::clamp(dt, 0.0f, 1.0f / 30.0f),
                                       ++m_defaultParticleTick,
                                       m_renderer.CameraPositioner().cameraPosition_))
        std::fprintf(stderr, "[Particles] simulation submission failed\n");
    m_renderer.SetNextRenderTiming(timing);
}

void WorldRendererElement::onRender(ElementFrame& frame) {
    if (m_gpuTrace && frame.fb && frame.fb->swapchain)
        m_gpuTrace->Push(frame.fb->swapchain->GetRetiredGpuTimings());
    m_renderer.RenderLayerInto(frame);
}

// Change the query range before AcquireFramebuffer resets it. Large scenes
// can exhaust the default pass slots before Main. Leave --bench-passes alone
// if its recorder already requested the extended range.
void WorldRendererElement::SetGpuTraceVisible(bool visible) {
    if (visible == m_gpuTrace.has_value())
        return;
    if (visible) {
        if (!m_imgui || !m_renderer.m_swapchain)
            return;
        m_ownsDetailedTimers = !m_renderer.m_swapchain->SetDetailedGpuPassTiming(true);
        m_gpuTrace.emplace();
    } else {
        if (m_ownsDetailedTimers && m_renderer.m_swapchain)
            m_renderer.m_swapchain->SetDetailedGpuPassTiming(false);
        m_ownsDetailedTimers = false;
        m_gpuTrace.reset();
    }
    std::fprintf(stderr, "[ui] GPU trace %s\n", visible ? "on" : "off");
}

void WorldRendererElement::Update(float dt) {
    HandleShortcuts();
    // Headless crosshair splat (TOURMALINE_DECAL_AUTOSPLAT=<frame>):
    // same path as the J key, fired once past the frame index so
    // capture/A-B runs exercise the pick-BVH + raycast glue.
    if (m_renderer.m_decalAutoSplatAtFrame >= 0 &&
        (int64_t)m_renderer.m_frameCounter >= m_renderer.m_decalAutoSplatAtFrame) {
        m_renderer.m_decalAutoSplatAtFrame = -1;
        m_renderer.SpawnDecalAtCrosshair();
    }
    if (!m_uiMode && !m_disableControl) {
        UpdateCamera(dt);
    }
    // Bench flight (--bench_move): constant-velocity forward
    // integration, straight along the spawn forward vector. Runs
    // past warmup only (warmup stays at the spawn pose so every
    // measured run starts identically) and stacks on --disable_control
    // (frozen inputs, deterministic flight).
    if (m_benchMoveSpeed > 0.0f && m_host.GetFrameBudget() > 0 && m_host.BenchMeasuring() &&
        !m_uiMode) {
        auto& cam = m_renderer.CameraPositioner();
        cam.cameraPosition_ += glm::dvec3(cam.getForward()) * double(m_benchMoveSpeed * dt);
        if (m_host.BenchFinalFrame())
            m_benchFinalEye = cam.getPosition();
    }
    // Bench turn (--bench_turn): constant-rate yaw around the WORLD
    // up vector (world-space pre-multiply keeps any spawn pitch
    // intact while the heading sweeps — a first-person yaw, not a
    // tumble). Same measured-window gating as the move rate; the
    // two stack (curved flight).
    if (m_benchTurnRate != 0.0f && m_host.GetFrameBudget() > 0 && m_host.BenchMeasuring() &&
        !m_uiMode) {
        auto& cam = m_renderer.CameraPositioner();
        const glm::vec3 up = glm::normalize(cam.up_);
        cam.cameraOrientation_ =
            glm::angleAxis(glm::radians(m_benchTurnRate) * dt, up) * cam.cameraOrientation_;
    }
    // Camera auto-tour (TOURMALINE_CAM_TOUR=1): slow orbit around the
    // world's horizontal center, looking inward. Runs in interactive mode
    // (overrides manual camera) so a large open world shows itself without
    // any input; the orbit parameters are captured on the first frame so
    // streaming-in pages do not drift the path.
    if (!m_cameraTourInit) {
        m_cameraTourInit = true;
        if (const char* e = std::getenv("TOURMALINE_CAM_TOUR"))
            m_cameraTour = std::atoi(e) != 0;
    }
    if (m_cameraTour && m_renderer.m_world) {
        if (m_tourRadius == 0.0f) {
            const ::tour::Aabb b = m_renderer.m_world->ComputeSceneBounds();
            m_tourCenter = (b.mn + b.mx) * 0.5f;
            const float horiz = std::max(b.mx.x - b.mn.x, b.mx.z - b.mn.z);
            m_tourRadius = std::max(horiz * 0.20f, 60.0f);
            m_tourHeight = std::max(horiz * 0.05f, 80.0f);
        }
        m_tourAngle += dt * 0.05f;
        // Spiral inward: approach the center at a steady radial speed and
        // descend proportionally so the view angle stays roughly constant.
        m_tourRadius = std::max(m_tourRadius - 2.0f * dt, 150.0f);
        m_tourHeight = std::max(m_tourRadius * 0.25f, 30.0f);
        const glm::vec3 target(m_tourCenter.x, m_tourCenter.y, m_tourCenter.z);
        const glm::vec3 eye(target.x + m_tourRadius * std::cos(m_tourAngle),
                            target.y + m_tourHeight,
                            target.z + m_tourRadius * std::sin(m_tourAngle));
        m_renderer.CameraPositioner().lookAt(eye, target, glm::vec3(0.0f, 1.0f, 0.0f));
    }
}

// Global feature shortcuts (work in both FPS and UI modes so A/B
// comparisons don't require opening the panel; see the footer readout
// in the renderer's panel for the full list). WASDQE/Space/Shift/Ctrl
// are reserved for camera movement and are never used here. Keys live
// in Engine/App/keybindings.h — this handler consumes semantic names,
// never raw TOUR_KEY_* reads. Render settings flip through the friend
// access (the same members the panel's widgets touch).
void WorldRendererElement::HandleShortcuts() {
    // Shortcut polling uses the host input state, independently of ImGui's SDL
    // event processing. While an InputText/InputTextMultiline widget is active,
    // let ImGui consume typing (including I, which otherwise exits UI mode).
    // The UI is built later in the frame, so use the previous ImGui frame's
    // WantTextInput flag, which remains valid during this update pass.
    if (m_uiMode && m_imgui && ImGui::GetCurrentContext() && ImGui::GetIO().WantTextInput)
        return;

    if (m_input.isKeyPressed(keybind::UI_TOGGLE)) {
        SetUIMode(!m_uiMode);
    }
    if (m_input.isKeyPressed(keybind::GPU_TRACE_TOGGLE))
        SetGpuTraceVisible(!m_gpuTrace);
    if (m_gpuTrace && m_input.isKeyPressed(keybind::GPU_TRACE_FREEZE)) {
        m_gpuTrace->ToggleFreeze();
        if (m_gpuTrace->Held()) {
            const auto& sample = m_gpuTrace->At(m_gpuTrace->Index());
            std::fprintf(stderr, "[ui] GPU trace frozen (ms)");
            constexpr const char* names[] = {"frame",
                                             "main",
                                             "shadows",
                                             "reflections",
                                             "volumetrics",
                                             "depth",
                                             "terrain_depth",
                                             "placement_depth",
                                             "motion",
                                             "culling",
                                             "gi_ao",
                                             "post",
                                             "other"};
            static_assert(std::size(names) == tour::profiler::GpuTrace::LaneCount);
            for (size_t i = 0; i < sample.size(); ++i)
                if (sample[i] >= 0)
                    std::fprintf(stderr, " %s=%.3f", names[i], sample[i]);
            std::fprintf(stderr, "\n");
        } else {
            std::fprintf(stderr, "[ui] GPU trace live\n");
        }
    }
    // TAB: the debug panel (the right-hand sidebar) — hidden by
    // default for a clean frame; the window's close X flips the same
    // flag. Works in FPS and UI modes like the rest.
    if (m_input.isKeyPressed(keybind::DEBUG_PANEL_TOGGLE)) {
        m_renderer.m_debugPanelOpen = !m_renderer.m_debugPanelOpen;
        std::fprintf(stderr, "[ui] debug panel %s\n", m_renderer.m_debugPanelOpen ? "on" : "off");
    }
    // Gamepad Start mirrors UI toggle so controller-only users
    // can reach the debug panel.
    if (m_input.hasGamepad() && m_input.gamepadButtonPressed(0, tour::GamepadButton::Start)) {
        SetUIMode(!m_uiMode);
    }
    if (m_input.isKeyPressed(keybind::MOTION_BLUR_TOGGLE)) {
        m_renderer.m_motionBlurEnabled = !m_renderer.m_motionBlurEnabled;
    }
    if (m_input.isKeyPressed(keybind::AO_CYCLE)) {
        // AoMode is a nested WorldRenderer enum — qualify (unlike the
        // namespace-scope AaMode/ViewMode/DsDebugViz).
        m_renderer.m_aoMode = static_cast<WorldRenderer::AoMode>(
            (static_cast<int>(m_renderer.m_aoMode) + 1) % 4); // None -> Ssao -> Sao -> Cortao
    }
    if (m_input.isKeyPressed(keybind::BLOOM_TOGGLE)) {
        m_renderer.m_bloomEnabled = !m_renderer.m_bloomEnabled;
    }
    if (m_input.isKeyPressed(keybind::AUTO_EXPOSURE_TOGGLE)) {
        m_renderer.m_autoExposureEnabled = !m_renderer.m_autoExposureEnabled;
    }
    // Motion vectors: a DEBUG VIEW now (was the m_showMotionDebug
    // overlay — a view owns the pixel; the tonemap's debug branch
    // replaces the scene composite entirely). V toggles it like the
    // other take-over selections (SetDebugView clears the R/F8 + Y
    // overlay views).
    if (m_input.isKeyPressed(keybind::MOTION_DEBUG_TOGGLE)) {
        m_renderer.SetDebugView((m_renderer.m_debugView == ViewMode::MotionVectors)
                                    ? ViewMode::Lit
                                    : ViewMode::MotionVectors);
    }
    if (m_input.isKeyPressed(keybind::LOD_TOGGLE)) {
        m_renderer.m_lodEnabled = !m_renderer.m_lodEnabled;
    }
    // U flips the whole GPU-scene cutover (m_gpuSceneRasterEnabled): the
    // GPU-driven culling + seed-history chain on/off, for live A/B against
    // the legacy direct path.
    if (m_input.isKeyPressed(keybind::GPU_SCENE_TOGGLE)) {
        m_renderer.m_gpuSceneRasterEnabled = !m_renderer.m_gpuSceneRasterEnabled;
    }
    // F toggles the GPU particle system (visibility only; the pool
    // keeps its state so re-enabling resumes mid-flight).
    if (m_input.isKeyPressed(keybind::PARTICLES_TOGGLE)) {
        m_renderer.m_particlesEnabled = !m_renderer.m_particlesEnabled;
    }
    // J spawns a blood splat on whatever the camera crosshair hits
    // (CPU raycast over the scene triangle soup; the pick BVH builds
    // lazily on first use — see SpawnDecalAtCrosshair).
    if (m_input.isKeyPressed(keybind::DECAL_SPLAT)) {
        m_renderer.SpawnDecalAtCrosshair();
    }
    // G snaps the camera back to the scene spawn: positioner.reset()
    // restores the LAST lookAt-anchored pose (Configure default /
    // authored scene camera / generic framing) and kills the glide.
    // Works in both modes like the rest — resetting from UI mode is
    // the fastest way back after flying off in the panel.
    if (m_input.isKeyPressed(keybind::CAMERA_RESET)) {
        m_renderer.CameraPositioner().reset();
    }
    if (m_input.isKeyPressed(keybind::DEFERRED_SHADOWS_TOGGLE)) {
        m_renderer.m_dsEnabled = !m_renderer.m_dsEnabled;
    }
    // Backtick pops the texture inspector OUT of the debug panel: a
    // separate floating window (see the draw site after the panel End).
    // Closing drops the preview binding + selection (no dead-view
    // sampling, no leaked overlay descriptor).
    if (m_input.isKeyPressed(keybind::TEXTURE_VIEWER_TOGGLE)) {
        m_renderer.m_texDebugWindow = !m_renderer.m_texDebugWindow;
        if (!m_renderer.m_texDebugWindow)
            m_renderer.DropTexDebugSelection();
    }
    if (m_input.isKeyPressed(keybind::WORLD_MAP_TOGGLE)) {
        m_renderer.m_worldMapWindow = !m_renderer.m_worldMapWindow;
    }
    // Ctrl+M pops the VRAM usage viewer: the GPU memory heaps
    // (sizes + VMA budgets/usage) as another floating tool window.
    // The chord mirrors HUD_TOGGLE (Ctrl+T): bare M stays the
    // motion-blur toggle, bare Ctrl stays camera-descend.
    if (m_input.isKeyPressed(keybind::VRAM_VIEWER_TOGGLE)) {
        m_renderer.m_vramWindow = !m_renderer.m_vramWindow;
    }
    // Shift+N selects a complete profile. N changes only the GI group
    // (the registry's gi_cycle), else falls back to cycling the ambient
    // modes: All -> Probes -> SkyIbl -> Off -> Baked -> Ddgi -> DdgiBaked
    // (Lightmaps is retired and removed from the cycle).
    if (m_input.isKeyPressed(keybind::AMBIENT_CYCLE)) {
        const bool shift = m_input.isKeyHeld(::tour::TOUR_KEY_LEFT_SHIFT) ||
                           m_input.isKeyHeld(::tour::TOUR_KEY_RIGHT_SHIFT);
        if (shift && !m_registry.qualityCycle.empty())
            SelectPreset(SettingsRegistry::Next(m_registry.qualityCycle, m_qualityPreset), false);
        else if (!m_registry.giCycle.empty())
            SelectPreset(SettingsRegistry::Next(m_registry.giCycle, m_giPreset), true);
        else
            m_renderer.CycleAmbientMode();
    }
    // R / F8 cycle the GI debug views of the SELECTED GI source (baked flat
    // views / DDGI probe field / screen-space probe views).
    if (m_input.isKeyPressed(keybind::GI_DEBUG_CYCLE) ||
        m_input.isKeyPressed(keybind::GI_DEBUG_CYCLE_ALT)) {
        m_renderer.CycleGiDebugView();
    }
    // 5/6/7 toggle the three 3D probe-ball overlays independently (the
    // panel's probe checkboxes): chrome mirror spheres / baked GI probe
    // points / DDGI probe grid. The mirror spheres only draw when the
    // cubemap path is enabled AND the scene has cubemap captures; the
    // DDGI grid only draws when DDGI volumes are loaded.
    if (m_input.isKeyPressed(keybind::PROBE_CUBEMAP_BALLS_TOGGLE)) {
        m_renderer.m_cubemapShowBalls = !m_renderer.m_cubemapShowBalls;
        std::fprintf(
            stderr, "[ui] mirror probes %s\n", m_renderer.m_cubemapShowBalls ? "on" : "off");
    }
    if (m_input.isKeyPressed(keybind::PROBE_GI_POINTS_TOGGLE)) {
        m_renderer.m_giShowProbes = !m_renderer.m_giShowProbes;
        std::fprintf(stderr, "[ui] GI probe points %s\n", m_renderer.m_giShowProbes ? "on" : "off");
    }
    if (m_input.isKeyPressed(keybind::PROBE_DDGI_GRID_TOGGLE)) {
        m_renderer.m_ddgiShowProbes = !m_renderer.m_ddgiShowProbes;
        std::fprintf(
            stderr, "[ui] DDGI probe grid %s\n", m_renderer.m_ddgiShowProbes ? "on" : "off");
    }
    if (m_input.isKeyPressed(keybind::SKY_TOGGLE)) {
        m_renderer.m_skyEnabled = !m_renderer.m_skyEnabled;
    }
    if (m_input.isKeyPressed(keybind::TERRAIN_TOGGLE)) {
        m_renderer.m_terrainEnabled = !m_renderer.m_terrainEnabled;
    }
    // Ctrl+F holds the selection frustum and LOD eye. Live depth is
    // invalid for that view, so occlusion is suspended while inspecting.
    // Bare F stays the particle toggle in both FPS and UI modes.
    if (m_input.isKeyPressed(keybind::CULLING_FREEZE_TOGGLE)) {
        m_renderer.m_freezeCullingView = !m_renderer.m_freezeCullingView;
    }
    // Z cycles AA: Off -> MSAA 2x -> SMAA 1x -> SMAA T2x. 1..4 jump
    // directly to a mode.
    if (m_input.isKeyPressed(keybind::AA_CYCLE)) {
        m_renderer.m_aaMode = static_cast<AaMode>((static_cast<int>(m_renderer.m_aaMode) + 1) % 4);
    }
    if (m_input.isKeyPressed(keybind::AA_OFF)) {
        m_renderer.m_aaMode = AaMode::Off;
    }
    if (m_input.isKeyPressed(keybind::AA_MSAA2X)) {
        m_renderer.m_aaMode = AaMode::Msaa2x;
    }
    if (m_input.isKeyPressed(keybind::AA_SMAA1X)) {
        m_renderer.m_aaMode = AaMode::Smaa1x;
    }
    if (m_input.isKeyPressed(keybind::AA_SMAAT2X)) {
        m_renderer.m_aaMode = AaMode::SmaaT2x;
    }
    if (m_input.isKeyPressed(keybind::CAPTURE)) {
        m_renderer.m_captureQueued = true;
    }
    // F1..F6, F9..F11: the debug view modes (the panel's Debug tab
    // documents each). Lit is the full PBR reference. SetDebugView
    // makes the direct selection TAKE OVER: the cycled overlay views
    // (R/F8 GI debug, Y DS viz) clear, or they would keep masking
    // the selected view through the lit shader.
    if (m_input.isKeyPressed(keybind::DEBUG_VIEW_LIT)) {
        m_renderer.SetDebugView(ViewMode::Lit);
    }
    if (m_input.isKeyPressed(keybind::DEBUG_VIEW_UNLIT)) {
        m_renderer.SetDebugView(ViewMode::Unlit);
    }
    if (m_input.isKeyPressed(keybind::DEBUG_VIEW_MESHLETS)) {
        m_renderer.SetDebugView(ViewMode::Meshlets);
    }
    if (m_input.isKeyPressed(keybind::DEBUG_VIEW_CASCADES)) {
        m_renderer.SetDebugView(ViewMode::Cascades);
    }
    if (m_input.isKeyPressed(keybind::DEBUG_VIEW_LODS)) {
        m_renderer.SetDebugView(ViewMode::Lods);
    }
    if (m_input.isKeyPressed(keybind::DEBUG_VIEW_VERTEXCOLORS)) {
        m_renderer.SetDebugView(ViewMode::VertexColors);
    }
    if (m_input.isKeyPressed(keybind::DEBUG_VIEW_UV0)) {
        m_renderer.SetDebugView(ViewMode::Uv0);
    }
    // F10 (reused from the lightmap-UV view): the cubemap-only IBL
    // view - the filtered lit path with the frame's cubemapDebug
    // pinned to 1 (raw probe radiance). Uv1 lost its key here; it
    // stays reachable via the Debug combo + TOURMALINE_DEBUGVIEW=uv1.
    if (m_input.isKeyPressed(keybind::DEBUG_VIEW_CUBEMAP)) {
        m_renderer.SetDebugView(ViewMode::Cubemap);
    }
    if (m_input.isKeyPressed(keybind::DEBUG_VIEW_POM)) {
        m_renderer.SetDebugView(ViewMode::Pom);
    }
    // P toggles wireframe (PolygonMode::Line, Cull None) over the
    // active debug view — a raster override, not a shading swap, so
    // it stacks with F1..F6.
    if (m_input.isKeyPressed(keybind::WIREFRAME_TOGGLE)) {
        m_renderer.m_wireframe = !m_renderer.m_wireframe;
    }
    // Ctrl+T toggles the stats HUD independently of bare T in both modes.
    if (m_input.isKeyPressed(keybind::HUD_TOGGLE)) {
        m_renderer.m_showHud = !m_renderer.m_showHud;
        std::fprintf(stderr, "[ui] stats HUD %s\n", m_renderer.m_showHud ? "on" : "off");
    }
#if defined(DS_DEBUG_VIZ)
    // Deferred-shadow visualizer cycle (Y): Off -> counts -> diff ->
    // light-scoped modes. Needs the pipeline on (H); see the panel's
    // "DS visualizers" block for the mode list. Y is the key (not F6):
    // F6 selects the vertex-color debug view, and some
    // keyboards/overlays remap or swallow function keys, never
    // letters.
    if (m_input.isKeyPressed(keybind::DS_VIZ_CYCLE)) {
        m_renderer.m_dsDebugMode =
            static_cast<DsDebugViz>((static_cast<int>(m_renderer.m_dsDebugMode) + 1) %
                                    (static_cast<int>(DsDebugViz::LightVis) + 1));
        // Same snap as the GI cycle: the DS visualizers render
        // through the lit fragment shader — invisible under a flat
        // view mode.
        if (m_renderer.m_dsDebugMode != DsDebugViz::Off)
            m_renderer.m_debugView = ViewMode::Lit;
    }
#endif
}

// FPS camera drive (the old WorldRenderer::UpdateCamera verbatim: the
// movement keys/gamepad into the renderer's positioner, SDL relative
// deltas into the virtual cursor, mouselook).
void WorldRendererElement::UpdateCamera(float dt) {
    auto& positioner = m_renderer.CameraPositioner();
    auto& movement = positioner.movement_;

    // Movement only here: toggles live in HandleShortcuts (which owns
    // the centralized keybind:: names, including the R/F8 GI-debug and
    // N ambient cycles - duplicating them here double-fired in FPS
    // mode). The editor drives its own keys - its viewport
    // instance never sees key events, so this stays App-only.
    movement.forward_ = m_input.isKeyHeld(::tour::TOUR_KEY_W);
    movement.backward_ = m_input.isKeyHeld(::tour::TOUR_KEY_S);
    movement.left_ = m_input.isKeyHeld(::tour::TOUR_KEY_A);
    movement.right_ = m_input.isKeyHeld(::tour::TOUR_KEY_D);

    // Up and down in camera orientation, not world space.
    movement.up_ =
        m_input.isKeyHeld(::tour::TOUR_KEY_E) || m_input.isKeyHeld(::tour::TOUR_KEY_SPACE);
    movement.down_ =
        m_input.isKeyHeld(::tour::TOUR_KEY_Q) || m_input.isKeyHeld(::tour::TOUR_KEY_LEFT_CONTROL);

    movement.fastSpeed_ = m_input.isKeyHeld(::tour::TOUR_KEY_LEFT_SHIFT) ||
                          m_input.isKeyHeld(::tour::TOUR_KEY_RIGHT_SHIFT);

    // Gamepad camera: left stick moves (camera-relative), right stick
    // looks, triggers rise/sink, right shoulder sprints. Mouse/keyboard
    // above keep working - inputs sum. Sticks use radial deadzones with
    // rescaling (see Input deadzone sliders in Stats).
    if (m_input.hasGamepad()) {
        float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
        m_input.gamepadStick(0, true, lx, ly);
        m_input.gamepadStick(0, false, rx, ry);
        movement.stickMove_.x = lx;
        movement.stickMove_.y = -ly;
        movement.stickLook_.x = rx;
        movement.stickLook_.y = -ry;
        movement.vertical_ = m_input.gamepadTrigger(0, tour::GamepadAxis::RightTrigger) -
                             m_input.gamepadTrigger(0, tour::GamepadAxis::LeftTrigger);
        const bool sprintPad = m_input.gamepadButtonHeld(0, tour::GamepadButton::RightShoulder);
    } else {
        movement.stickMove_ = glm::vec2(0.0f);
        movement.stickLook_ = glm::vec2(0.0f);
        movement.vertical_ = 0.0f;
    }

    // ---- Mouselook (SDL relative deltas -> virtual cursor) ----
    // SDL relative mode warps the OS cursor every frame, so the absolute
    // x/y positions the old GLFW path consumed are garbage while captured
    // (they ping-pong around the warp point) - that is what broke mouse
    // look. xrel/yrel are valid in BOTH captured and normal modes, so
    // fold them into an unbounded virtual NDC cursor (y down - same
    // mapping the old getMouseX/getMouseY path produced, so
    // rotationSpeed_ keeps its calibration). The cursor is captured in
    // FPS mode (nothing to click), so look is always active here; UI
    // mode never reaches UpdateCamera.
    {
        const float w = static_cast<float>(std::max(1, m_renderer.m_swapchain->GetWindowWidth()));
        const float h = static_cast<float>(std::max(1, m_renderer.m_swapchain->GetWindowHeight()));
        m_virtualMouse.x += (m_input.getRelativeDeltaX() / w) * 2.0f;
        // Y flip: the old absolute mapping was 1 - (y/h)*2 (screen-up = +NDC),
        // so mouse-down must DECREASE virtual Y for the positioner's
        // pitch = -rotSpeed * deltaY to look down. relY is +down in SDL.
        m_virtualMouse.y -= (m_input.getRelativeDeltaY() / h) * 2.0f;
    }
    const glm::vec2 mousePos = m_virtualMouse;

    if (m_input.isMouseButtonPressed(::tour::TOUR_MOUSE_BUTTON_RIGHT)) {
        // Zero the pending delta so a click never yanks the camera.
        positioner.resetMousePosition(mousePos);
    }

    positioner.update(static_cast<double>(dt), mousePos, true);
}

void WorldRendererElement::SetUIMode(bool ui) {
    m_uiMode = ui;
    // SDL3: relative mode captures the mouse for FPS; normal mode frees it
    // for ImGui interaction (replaces glfwSetInputMode CURSOR_DISABLED/NORMAL).
    m_host.SetRelativeMouseMode(!ui);
    // SDL relative mode still forwards mouse events to the overlay.
    if (m_imgui && ImGui::GetCurrentContext()) {
        auto& io = ImGui::GetIO();
        if (ui)
            io.ConfigFlags &= ~ImGuiConfigFlags_NoMouse;
        else
            io.ConfigFlags |= ImGuiConfigFlags_NoMouse;
    }
    if (!ui) {
        // When returning to FPS, sync positioner to the virtual cursor so
        // the first relative delta doesn't yank the camera.
        m_renderer.CameraPositioner().resetMousePosition(m_virtualMouse);
    }
    // The renderer's panel footer reads the mode (display only).
    m_renderer.SetUiModeHint(m_uiMode);
}

} // namespace tour
