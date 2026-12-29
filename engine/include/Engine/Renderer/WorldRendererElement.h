// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// WorldRendererElement: the CONTROL layer over WorldRenderer.
//
// The split (the "control leaking into the renderer" fix): WorldRenderer is
// the pure frame builder (rendergraph, scene passes, post chain,
// host-owned UI callbacks); THIS class is
// the IAppElement the host stacks — it owns every control concern:
//   - the INPUT (the host's Input&) and all keybind polling
//     (HandleShortcuts, the old WorldRenderer::HandleShortcuts verbatim),
//   - the camera drive (UpdateCamera + the FPS virtual cursor +
//     SetUIMode's relative-mouse management),
//   - the UI mode (FPS <-> UI) and the camera-control freeze
//     (--disable_control) + bench flight (--bench_move),
//   - the host lifecycle (onAttach/onDetach/onResize forwarded to the
//     renderer's pair; onUpdate runs the control pass before the frame).
//
// The renderer is a member driven through its public API (Renderer() —
// hosts configure it directly: scene id, world source, pass config,
// streaming, DLSS, exposure pins) plus friend access for the shortcuts
// (they flip the same render settings the panel's widgets touch — a
// parallel toggle-method per checkbox would just mirror the panel; the
// control FLOW, who decides and when, is entirely this element's).
//
// Debug/settings widgets are compiled in the standalone App and drawn via
// SetSettingsUi. This element owns the ImGui backend and publishes frame
// and preview-texture services; WorldRenderer owns only its rendergraph UI target.

#include <Engine/App/Element.h>
#include <Engine/App/input.h>
#include <Engine/App/keybindings.h>
#include <Engine/Camera/camera.h>
#include <Engine/ImGui/imgui_overlay.h>
#include <Engine/Profile/gpu_trace.h>
#include <Engine/Renderer/WorldRenderer.h>

#include <glm/glm.hpp>

#include <chrono>
#include <optional>
#include <utility>

namespace tour {

class WorldRendererElement : public IAppElement {
  public:
    explicit WorldRendererElement(tour::App& host);
    const char* ElementName() const override {
        return m_renderer.RendererName();
    }

    // IAppElement lifecycle: the renderer pair + the control pass.
    // A package-aware host resolves its own providers before attachment.
    void SetSettingsRegistry(SettingsRegistry registry) {
        m_registry = std::move(registry);
        m_registryProvided = true;
    }
    bool onAttach() override;
    void onDetach() override;
    void onResize(smvk::Extent2D swapExtent) override;
    void onUpdate(float dt) override;
    void onPostUpdate(float dt) override;
    void onRender(ElementFrame& frame) override;

    // The wrapped renderer: hosts drive its public API directly (SetSceneId,
    // SetWorldSource, Configure, GetTextureStreamer, SetDlssMode, exposure
    // pins, ...). Control surface stays HERE (SetDisableControl /
    // SetBenchMoveSpeed below).
    WorldRenderer& Renderer() {
        return m_renderer;
    }

    // Convenience viewer scheduling only. Manual applications advance the
    // world and provide renderer timing themselves; camera control is separate.
    void SetAutomaticWorldTiming(bool enabled) {
        m_automaticWorldTiming = enabled;
    }

    // ---- Control surface (moved from WorldRenderer) ------------------
    // Bench freeze (--disable_control): skip every camera-control update
    // (keyboard/gamepad/mouselook) so the camera stays at the scene's
    // configured pose for the whole run and A/B comparisons are
    // deterministic. The I-key UI mode and the feature shortcuts
    // (L/G/H/...) keep working.
    void SetDisableControl(bool v) {
        m_disableControl = v;
    }
    // Bench flight (--bench_move <m/s>): integrate the camera straight
    // along the spawn forward vector at a constant velocity past warmup
    // (stationary through warmup so every run starts at the same pose).
    // Deterministic — no input ramp/damping — and drives LOD promotion
    // + texture streaming churn through the measured frames. 0 = off.
    void SetBenchMoveSpeed(float v) {
        m_benchMoveSpeed = v;
    }
    // Bench turn (--bench_turn <deg/s>): constant-rate YAW around the
    // world up vector through the measured frames (0 = off; negative
    // turns left). Stacks with --bench_move — the flight path curves
    // through the scene, sweeping the view frustum (and with it the
    // shadow-caster candidate churn) far harder than straight-line
    // motion. Same warmup-stationary + deterministic contract as the
    // move rate.
    void SetBenchTurnRate(float v) {
        m_benchTurnRate = v;
    }
    // FPS <-> UI mode (the I key / gamepad Start): relative-mouse capture
    // for FPS, free cursor for ImGui (the old WorldRenderer::SetUIMode).
    void SetUIMode(bool ui);

  private:
    // Per-frame control pass (the old WorldRenderer::Update): shortcuts,
    // headless decal autosplat, camera drive, bench flight.
    void Update(float dt);
    // Global feature shortcuts (the old WorldRenderer::HandleShortcuts
    // verbatim — see keybindings.h; WASDQE/Space/Shift/Ctrl are reserved
    // for the camera and never used here).
    void HandleShortcuts();
    void SetGpuTraceVisible(bool visible);
    // FPS camera drive (the old WorldRenderer::UpdateCamera verbatim:
    // keys/gamepad into the positioner, relative deltas into the virtual
    // cursor, mouselook).
    void UpdateCamera(float dt);

    tour::App& m_host;
    Input& m_input;
    WorldRenderer m_renderer;
    SettingsRegistry m_registry;
    bool m_registryProvided = false;
    std::string m_qualityPreset, m_giPreset;
    void SelectPreset(const std::string& name, bool giOnly);
    bool m_automaticWorldTiming = true;
    float m_defaultShaderTime = 0.0f;
    uint32_t m_defaultParticleTick = 0;
    // Lifetime owner of the optional ImGui context.
    tour::LinearPtr<smvk::ImGuiOverlay> m_imgui{};
    std::optional<profiler::GpuTrace> m_gpuTrace;
    bool m_ownsDetailedTimers = false;
    // Control state (moved from the renderer):
    bool m_uiMode = false;
    bool m_disableControl = false;
    std::optional<glm::vec3> m_benchFinalEye;
    float m_benchMoveSpeed = 0.0f;
    float m_benchTurnRate = 0.0f; // deg/s yaw (world up), bench window only
    // Camera auto-tour (TOURMALINE_CAM_TOUR=1): slow orbit around the
    // world's horizontal center, looking inward — a zero-input fly-through
    // for large open worlds. Lazy-initialised from the env on first Update.
    bool m_cameraTour = false;
    bool m_cameraTourInit = false;
    float m_tourAngle = 0.0f;
    glm::vec3 m_tourCenter{0.0f};
    float m_tourRadius = 0.0f;
    float m_tourHeight = 0.0f;
    // One-second, wall-clock GPU memory pressure reporting; never uses frame dt.
    std::chrono::steady_clock::time_point m_lastGpuMemoryPoll{};
    // Virtual cursor for FPS mouselook: SDL relative mode warps the real
    // cursor, so absolute positions are garbage while captured. The look
    // deltas (xrel/yrel, valid in BOTH relative and normal mode) fold
    // into this unbounded NDC-space position that feeds the positioner.
    glm::vec2 m_virtualMouse{0.0f};
};

} // namespace tour
