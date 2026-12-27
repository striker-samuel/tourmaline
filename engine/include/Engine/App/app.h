// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
//
// SDL3 application host (nvapp::Application-style): window, event pump
// (feeds Input), audio engine, graphics members (context/swapchain/
// rendergraph/world) and a stack of IAppElements. The ELEMENT stack is
// the renderer extension point — hosts subclass for shell customization
// (EditorApp, the samples), renderers are elements (WorldRenderer).
//
#include <Engine/App/Element.h>
#include <Engine/App/FramePacer.h>
#include <Engine/Audio/audio.h>
#include <Engine/Core/Random.h>
#include <Engine/Memory/memory.h>
#include <Engine/RHI/resource_manager.h>
#include <Engine/RHI/swapchain.h>

#include "input.h"
#include "input_tape.h"
#include <algorithm>
#include <cassert>
#include <chrono>
#include <functional>
#include <future>
#include <memory>
#include <vector>

// SDL3 windowing (forward-declared; .cpp includes <SDL3/SDL_video.h>).
struct SDL_Window;

namespace tour {
struct World;
}

namespace smvk {
class RenderGraph;
class SdlInputBackend;
} // namespace smvk

// (the namespace/RHI boundary audit) App is ENGINE-OWNED and lives in
// tour; the smvk alias at the bottom keeps the existing call sites
// compiling. The RHI members it holds (RenderGraph) stay smvk - the
// P0 ownership redesign (todo 8.5) moves them behind an impl bridge.
namespace tour {
using ::smvk::RenderGraph;
using ::smvk::SdlInputBackend;
// (P0 debt, todo 8.5: these RHI surface references move behind an
// impl bridge - PresentMode/Swapchain/ResourceManager are the
// audit's App-exposes-RHI finding, aliased here as the transit.)
using ::smvk::PresentMode;
using ::smvk::ResourceManager;
using ::smvk::Swapchain;

class App {
  public:
    Input m_input{};
    // Platform input bridge (SDL3 translation + gamepad handle lifetime).
    // Owned here so handles close while SDL is alive; hosts never see it.
    std::unique_ptr<SdlInputBackend> m_sdlInput;
    tour::AudioEngine m_audio{};
    // Session-owned gameplay RNG; reseed before attaching game elements.
    [[nodiscard]] RandomService& Random() noexcept {
        return m_random;
    }
    [[nodiscard]] const RandomService& Random() const noexcept {
        return m_random;
    }
    App();
    // The pasted-pattern contract: Shutdown detaches + destroys the
    // element stack while the graphics members are alive — an assert
    // here (debug builds) catches a forgotten Shutdown.
    virtual ~App();

    // Shell customization. Initialize boots the windowed graphics
    // members (SDL window, context, swapchain, rendergraph, world);
    // Run drives the loop (attach elements -> pump frames -> shutdown);
    // Shutdown detaches the element stack while everything is alive.
    // Hosts override for custom boot/teardown or a custom DrawFrame
    // (EditorApp); the DEFAULT DrawFrame below is the element pump.
    //
    // MANUAL BOOT: Initialize() is the one-call default that runs
    // InitializePlatform() then InitializeGraphicsCore() in order. A host
    // that wants to control device acquisition (or interleave its own
    // work — e.g. a pak preload — between platform boot and graphics
    // creation) overrides Initialize() and calls these two directly, or
    // overrides InitializeGraphicsCore() to construct the device itself.
    virtual bool Initialize();
    // Platform boot: layer filtering, loader/DLSS init, SDL video +
    // gamepad, the window, the input bridge, best-effort audio. No Vulkan
    // device exists yet after this returns.
    virtual bool InitializePlatform();
    // Graphics core: ResourceManager (the Vulkan device) + swapchain +
    // rendergraph + the default World. Requires InitializePlatform() to
    // have succeeded (window non-null). Hosts override to control device
    // acquisition/features or to defer graphics creation.
    virtual bool InitializeGraphicsCore();
    virtual void Shutdown();
    virtual bool Run();
    // Override to own polling, simulation scheduling and draw cadence.
    // Custom pumps are responsible for the frame/element lifecycle contract.
    virtual void MainLoop();
    void UpdateDeltaTime();

    // Opt-in platform-neutral input tape. Called before Run().
    bool ConfigureInputRecording(std::string path, std::string& error);
    bool ConfigureInputReplay(std::string path, std::string& error);
    // Snapshot sequences collect input without requiring a sidecar tape.
    // An already configured replay or explicit recording remains active.
    bool ConfigureSnapshotInputCapture(std::string& error);
    [[nodiscard]] const tour::RecordedInputFrame* CurrentInputFrame() const {
        return m_inputTapeMode == InputTapeMode::Live ? nullptr
                                                      : m_inputTape.Frame(m_inputTapeFrame);
    }
    [[nodiscard]] uint64_t InputTick() const {
        return m_inputTapeFrame;
    }
    void SetTotalFrameLimit(uint64_t frames) {
        m_totalFrameLimit = frames;
    }
    // Called after the final GPU submit but BEFORE renderer detach.
    void SetRunFinalizer(std::function<std::string()> fn) {
        m_runFinalizer = std::move(fn);
    }

    // Window helpers (SDL3).
    SDL_Window* GetWindow() const {
        return window;
    }
    bool ShouldClose() const {
        return windowShouldClose_;
    }
    void RequestClose() {
        windowShouldClose_ = true;
    }
    // ESC-held policy: the BASE host quits on a held Escape (the App's
    // game flow); hosts that must NOT die on Esc (the EDITOR — Esc
    // belongs to modal/popup dismissal there) override to false.
    virtual bool AllowEscQuit() const {
        return true;
    }
    // Give document hosts a chance to prompt before live OS close
    // events latch the input quit flag. Explicit RequestClose still wins.
    virtual bool AllowWindowClose() {
        return true;
    }
    void SetRelativeMouseMode(bool enabled);
    bool GetRelativeMouseMode() const {
        return relativeMouseMode_;
    }
    // Benchmark: auto-quit after N frames and report average frame time
    // (`--bench N` in App/main.cpp). 0 = run interactively (default).
    void SetFrameBudget(int n) {
        frameBudget_ = n;
    }
    // Only honored at window creation with a positive frame budget.
    void SetBenchmarkHidden(bool hidden) {
        benchHidden_ = hidden;
    }
    // Applied only at window creation for a windowed benchmark.
    void SetBenchmarkOutput(uint32_t width, uint32_t height) {
        benchWidth_ = width;
        benchHeight_ = height;
    }
    // Set before graphics initialization. The in-memory cache stays enabled.
    void SetDiskPipelineCacheEnabled(bool enabled) {
        diskPipelineCacheEnabled_ = enabled;
    }
    void SetHitchLogMs(float ms) {
        m_hitchLogMs = ms;
    }
    int GetFrameBudget() const {
        return frameBudget_;
    }
    // Optional CPU frame cap (0 = uncapped); benchmark runs bypass it.
    void SetMaxFps(uint32_t fps) {
        m_manualMaxFps = true;
        m_framePacer.SetTargetFps(fps);
    }
    uint32_t GetMaxFps() const {
        return m_framePacer.GetTargetFps();
    }
    // VRR: automatically cap just below the active display refresh rate.
    // Explicit SetMaxFps wins; Vulkan/OS/monitor VRR support is external.
    void SetVrrEnabled(bool enabled) {
        m_vrrEnabled = enabled;
    }
    bool GetVrrEnabled() const {
        return m_vrrEnabled;
    }
    // Desktop fullscreen at startup (--fullscreen). Must be set before
    // Initialize()/InitializePlatform() creates the SDL window — the flag is
    // applied to the window at creation.
    void SetFullscreen(bool enabled) {
        fullscreenRequested_ = enabled;
    }
    bool GetFullscreen() const {
        return fullscreenRequested_;
    }
    // One-based SDL display order. Zero leaves placement to the OS.
    void SetStartupDisplay(uint32_t display) {
        startupDisplay_ = display;
    }
    // Place a hidden native window before its first show. Returning false
    // aborts startup without exposing it on the wrong workspace.
    void SetWindowPlacement(std::function<bool(SDL_Window*)> place) {
        windowPlacement_ = std::move(place);
    }
    // True while the measured window runs (post warmup) — element-side
    // bench accounting (WorldRenderer's [perf] phase split) keys on it.
    bool BenchMeasuring() const {
        return frameBudget_ > 0 && benchWarmup_ >= 10;
    }
    bool BenchFinalFrame() const {
        return frameBudget_ > 0 && benchFrames_ + 1 >= frameBudget_;
    }

    // ------------------------------------------------------------------
    // ELEMENT STACK (nvapp-style): renderers plug in as IAppElements.
    // AddElement BEFORE Run(); Run attaches (onAttach) after Initialize,
    // the default DrawFrame pump drives update/pre-render/render between
    // the host's acquire and present, and Shutdown detaches (onDetach,
    // reverse order) while the graphics members are still alive.
    // Elements render into the host's swapchain image through the
    // ElementFrame handed to onRender — never their own acquire/present
    // (see Engine/App/Element.h for the full contract).
    // ------------------------------------------------------------------
    void AddElement(const std::shared_ptr<tour::IAppElement>& element);
    // Safely free GPU resources: the fn runs after the frames in flight
    // retire (the pump drains the submitting flight's queue right after
    // its acquire fence wait) — safe against in-flight use.
    void SubmitResourceFree(std::function<void()>&& func);
    // Swapchain sync-owner controls (the element contract: elements never
    // Recreate — they observe rebuilds through onResize). The requested
    // present mode applies at the next frame's rebuild check.
    void SetPresentMode(PresentMode mode) {
        m_presentMode = mode;
    }
    PresentMode GetPresentMode() const {
        return m_presentMode;
    }
    void RequestSwapchainRebuild() {
        if (m_swapchain)
            m_swapchain->SetFramebufferResized(true);
    }
    // Last acquire wait (ms): the element-side CPU/wait timing split
    // (WorldRenderer's [perf] lines) reads the host's acquire idle.
    double GetLastAcquireWaitMs() const {
        return m_lastAcquireWaitMs;
    }

    // Optional ImGui event hook (set by scenes owning an ImGuiOverlay).
    // Signature matches ImGui_ImplSDL3_ProcessEvent(const SDL_Event*).
    using ImGuiEventFn = bool (*)(const void* sdlEvent);
    void SetImGuiEventHook(ImGuiEventFn fn) {
        imguiEventHook_ = fn;
    }

    // ---- Graphics-member access (elements + hosts): null before boot ----
    ResourceManager* GetResourceManager() const {
        return m_context.get();
    }
    Swapchain* GetSwapchain() const {
        return m_swapchain.get();
    }
    RenderGraph* GetRendergraph() const {
        return m_rendergraph.get();
    }
    // Stall until the device drains (frame-boundary contract: teardown,
    // readbacks, structural rebuilds).
    void WaitForDeviceIdle();

    // RHI fatal-error handler: the PURE RHI reports unrecoverable device
    // failures (OOM, device loss) as an smvk::Error + message here instead
    // of printing/aborting (see Engine/smvk.h). The App surfaces it — a log
    // line plus an SDL message box on interactive runs — then returns so the
    // RHI's default abort writes the crash dump. Installed once from
    // InitializeGraphicsCore.
    static void FatalErrorCallback(smvk::Error code, const char* message);

  protected:
    // Structural replacement only. Call between frames with all recording
    // stopped and old owners released. Ordinary idle waits keep retirement
    // margins for work still being recorded.
    void WaitIdleAndCollectRetiredResources();

#pragma region ===[ App / Core State ]===
    RandomService m_random{};
    float delta_time_s = .0f;
    float time_since_start_s = .0f;
    // REAL wall delta (pre-bench-pin): the perf accounting averages THIS
    // (a true wall-time metric) while delta_time_s is pinned to a fixed
    // 60 Hz step during --bench for capture determinism (spawn quotas,
    // animation clocks). Measuring the pin would report 16.67 ms forever.
    double real_delta_time_s = 0.0;
    // Session-owned monotonic timestamps (never function-static: hosts may
    // run sequentially). A long stall is preserved in real_delta_time_s
    // but clamped for the live simulation delta.
    std::chrono::steady_clock::time_point m_clockStart{};
    std::chrono::steady_clock::time_point m_lastFrameStart{};
    bool m_clockInitialized = false;
    FramePacer m_framePacer{};
    bool m_vrrEnabled = false;
    bool m_manualMaxFps = false;
    uint32_t m_autoVrrFps = 0;
    void UpdateVrrFrameLimit();
#pragma endregion

#pragma region ===[ Graphics State ]===
    // Graphics members live in App so they are destroyed BEFORE window.
    // Linear process-owned (dtor-only deleter; never freed). The CONTEXT
    // + SWAPCHAIN are the frame-sync owners — elements borrow them
    // through the ElementFrame / onAttach host accessors; the graph and
    // world below are the HOST's own (EditorApp's scene world; the
    // rendergraph its own passes record into). Elements own theirs.
    tour::LinearPtr<ResourceManager> m_context;
    tour::LinearPtr<Swapchain> m_swapchain;
    tour::LinearPtr<RenderGraph> m_rendergraph;
    tour::LinearPtr<World> m_world;
    // Live instance reachable from the static FatalErrorCallback (one App per
    // process; set in InitializeGraphicsCore) so the handler can reach the
    // window for the error dialog.
    static App* s_activeApp;
#pragma endregion

#pragma region ===[ Element Stack ]===
    // Owned elements (nvapp-style shared ownership; detach at Shutdown).
    // The default DrawFrame pump drives them; custom-frame hosts
    // (EditorApp) drive their own flow and keep this stack empty.
    std::vector<std::shared_ptr<tour::IAppElement>> m_elements;
    // Per-flight deferred-free queues (SubmitResourceFree): the pump
    // drains the acquired flight's queue after its fence wait.
    std::vector<std::vector<std::function<void()>>> m_resourceFreeQueue;
    uint32_t m_freeQueueRingCurrent = 0;
    void ResetFreeQueue(uint32_t size);
    void DrainFreeQueue(uint32_t flight);
    PresentMode m_presentMode = PresentMode::Fifo; // requested; pump applies
    double m_lastAcquireWaitMs = 0.0;
    float m_hitchLogMs = 0.0f;
    // DEFAULT element pump (overridable host frame): present-mode drift +
    // resize rebuilds (elements observe via onResize), acquire ->
    // onPreRender/onRender stack -> present, deferred frees.
    virtual void DrawFrame();
#pragma endregion

#pragma region ===[ SDL3 / Window State ]===
    void ReleasePlatform();
    bool m_sdlInitAttempted = false;
    SDL_Window* window = nullptr;
    enum class InputTapeMode : uint8_t { Live, Record, Replay };
    InputTapeMode m_inputTapeMode = InputTapeMode::Live;
    tour::InputTape m_inputTape;
    std::string m_inputTapePath;
    std::string m_inputTapeError;
    uint64_t m_inputTapeFrame = 0;
    uint64_t m_inputTapeTimeNs = 0;
    uint64_t m_totalFrameLimit = 0;
    std::function<std::string()> m_runFinalizer;
    // An actual OS close aborts replay immediately; recorded Escape does not.
    bool m_replayOsClose = false;
    bool windowShouldClose_ = false;
    bool relativeMouseMode_ = false;
    uint32_t benchWidth_ = 0;
    uint32_t benchHeight_ = 0;
    bool benchHidden_ = false;
    bool diskPipelineCacheEnabled_ = true;
    bool fullscreenRequested_ = false; // SDL_WINDOW_FULLSCREEN at window creation
    uint32_t startupDisplay_ = 0;
    std::function<bool(SDL_Window*)> windowPlacement_;
    int frameBudget_ = 0; // benchmark frame budget (0 = interactive)
    int benchFrames_ = 0; // measured frames (post warmup)
    int benchWarmup_ = 0; // warmup frames skipped from stats
    double benchAccum_ = 0.0;
    // Drains the SDL queue through the input bridge into m_input; returns
    // false when quit requested. Also forwards raw events to the ImGui SDL3
    // backend when hooked (that hook stays SDL-typed: it IS the ImGui
    // backend boundary).
    bool PollEvents();
    ImGuiEventFn imguiEventHook_ = nullptr;
#pragma endregion

#pragma region Events
    virtual void EarlyUpdate() {}
    virtual void Update() {}
    virtual void LateUpdate() {}
    virtual void OnFramebufferResized(int width, int height);
    // Backend-neutral input event tap (every event PollEvents pumps, after
    // the ImGui hook, before the Input consume). Hosts that need non-input
    // events — e.g. the editor's OS drag-and-drop (tour::EventType::FileDrop)
    // — override this instead of duplicating the pump. Default: no-op.
    virtual void OnInputEvent(const tour::Event&) {}
    // A host can reserve local interaction while still servicing resize,
    // close and rendering. Leave deterministic tape playback unchanged.
    virtual bool AcceptLiveInput(const tour::Event&) {
        return true;
    }
#pragma endregion
};

} // namespace tour
