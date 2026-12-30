// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
// Pak-viewer host: the APP's own host layer. Takes a cooked pak (+ optional
// scene index), loads it into a World and runs it through the engine's
// WorldRenderer (Engine/Renderer/WorldRenderer.h). The engine knows nothing
// about paks-as-host-content — it renders whatever world the host hands it
// through SetWorldSource. Projects install their own world and renderer hooks.
//
// Layer split (the PakApp.cpp responsibilities, extracted):
//   - ViewerOptions (below): the PURE CLI surface — every --flag the
//     viewer parses. The parser fills EXACTLY this object; host-supplied
//     config (RunConfig pins, the extension hooks) lives on PakAppConfig
//     and is never reset or erased by a parse.
//   - PakWorldLoader (PakWorldLoader.h): pak preload -> a loaded World
//     (scene discovery, cluster load, anim clips, static flags, the
//     scene-prep diagnostics).
//   - RunPakApp (PakApp.cpp): the viewer HOST — renderer wiring, pass
//     config, bench/DLSS/control, lifecycle, exit codes.
//
// Usage:
//   App [--pak <path.pak>] [--scene-index N] [--no-vfs]
//   App --project <path.tapp> [--no-vfs]
//   [--minimal] [--filter-only] [--with <csv>] [--without <csv>]
//   [--bench <frames>] [--bench_move <m/s>] [--bench_turn <deg/s>] [--present
//   <fifo|mailbox|immediate>] [--vsync on|off] [--vrr] [--max-fps N]
//   [--disable_control] [--no-dlss] [--lean] [--capture] [--use_optick] [--use_optick_gpu]

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include <Engine/App/RunConfig.h>

namespace tour {
struct World;
class App;
} // namespace tour
namespace smvk {
class ResourceManager;
} // namespace smvk

namespace tour {
class IAppElement;
class WorldRenderer;
struct WorldRendererConfig;
} // namespace tour

namespace app {

class ProjectRuntime; // the content session (ProjectRuntime.h)

// The viewer's CLI options (one field per CLI flag; ParsePakAppArgs fills
// this object and nothing else — see the layer note above).
struct ViewerOptions {
    std::string contentDir;
    // The entry paks must be explicit. One --pak
    // runs the legacy single-pak lane (index-based), several run the
    // MULTI-PAK discovery lane (the .tapp-free form — every pak joins
    // one content session, entry scene by --scene or the first
    // scene-bearing pak). Empty after the parse = the parse gate
    // rejects (usage + EXIT_FAILURE). pakPath mirrors the FIRST --pak
    // (the legacy lane's single-pak fields keep working).
    std::string pakPath;
    std::vector<std::string> pakPaths;
    // --scene <name>: the entry scene BY IDENTITY (the cooked scene's
    // name — ListPakScenes' identity) in the multi-pak lane, or by name
    // inside the single pak. Mutually exclusive with --scene-index
    // (index vs identity never mixes) and with --project (the
    // appmanifest names its own entry).
    std::string sceneName;
    int sceneIndex = 0;
    bool minimal = false;
    bool filterOnly = false;
    std::string withCsv;
    std::string withoutCsv;
    int benchFrames = 0;
    bool benchPasses = false;
    // A movement-only launch is a timed benchmark too. Keep explicit
    // budgets distinguishable for the strictly bounded Benchmark host.
    bool implicitBench = false;
    bool IsBenchmark() const {
        return benchFrames > 0;
    }
    void NormalizeBenchmark() {
        if (!IsBenchmark() && (benchMoveSpeed > 0 || benchTurnRate != 0)) {
            benchFrames = 300;
            implicitBench = true;
        }
    }
    std::string terrainPak; // exact mounted name or unique filename
    float benchMoveSpeed = 0.0f;
    float benchTurnRate = 0.0f; // --bench_turn <deg/s>: yaw during measured frames
    // --mem-* CLI memory-budget overrides (alloc_config.h's MemCliOverrides;
    // RunPakApp applies them BEFORE InitMemory - the config bakes on first
    // use). 0 = flag not given: the TOURMALINE_MEM_* env / compile-time
    // default stands (frame 256 MiB, process 4 GiB, transient 1 GiB).
    size_t memFrameMb = 0;
    size_t memProcessMb = 0;
    size_t memTransientMb = 0;
    size_t geometryBudgetMb = 0; // aggregate static position + shading + index
    size_t textureBudgetMb = 0;  // physical streamed-image pool
    // Optional host-API node slot cap (0 = unbudgeted: node storage rides
    // the PROCESS linear allocator, so the BYTE budget (--mem-process-mb /
    // TOURMALINE_MEM_PROCESS_MB) owns capacity and its [OOM] fail-fast is
    // the overflow abort; there is NO CLI flag - a host wanting an explicit
    // slot cap calls World::ConfigureSceneNodeBudget itself).
    size_t sceneNodeBudget = 0;
    std::string presentMode; // empty = default; fifo|mailbox|immediate
    bool presentSet = false; // --present/--vsync explicit (wins over --bench)
    bool vrr = false;        // VRR-friendly automatic FPS cap below detected refresh
    bool fullscreen = false; // --fullscreen: start in exclusive fullscreen
    int maxFps = 0;          // --max-fps N: optional interactive cap; ignored by --bench
    bool disableControl = false;
    // Engine-normalized input events indexed by simulation tick.
    // Relative paths resolve from the executable working directory.
    std::string inputRecordPath;
    std::string inputReplayPath;
    std::string snapshotSequenceDir; // --snapshot-sequence
    uint32_t snapshotCount = 120;
    uint32_t snapshotKeyframeInterval = 60;
    std::string snapshotOutputFormat = "png";   // png (default) or raw (RGBA8 + JSON)
    std::string snapshotCaptureMode = "scoped"; // scoped (default) or legacy
    std::string snapshotCodeId; // optional BYOC code/revision digest (not source bytes)
    bool useOptick = false;
    bool useOptickGpu = false;
    bool noDlss = false;
    bool leanStartup = false; // --lean skips Streamline and the disk pipeline cache
    // --capture: the one-flag RenderDoc launch configuration. Implies
    // --no-dlss (Streamline out of the Vulkan call chain — low latency /
    // Reflex / PCL ride that gate: VK_NV_low_latency2 is enabled only
    // while Streamline is loaded, and the PCL markers are no-ops without
    // the interposer) and force-disables Optick (CPU + GPU — the GPU
    // profiler's fence-based flip interleaves its own command-buffer
    // submits with the frame, which breaks captures). Wins over
    // --use_optick[_gpu] if both are given. Unrelated to the
    // TOURMALINE_CAPTURE env pin (PNG screenshot export at a frame).
    bool capture = false;
    // --no-vfs: mute the loose VFS discovery mounts (project root +
    // content/) so the pak backend is the ONLY scene-content source.
    // Proves the pak is self-contained: anything the pak lacks falls
    // back loudly (procedural cubemaps, missing GI) instead of being
    // silently covered by loose bake files. Engine resources (shaders,
    // fonts, LUTs) load exe-relative, never through the VFS.
    bool noVfs = false;
    // --project <path.tapp>: the GENERATED appmanifest launch — parse
    // + validate the manifest BEFORE Vulkan startup, mount every listed
    // pak (manifest-relative paths, listed order), and load the entry
    // scene BY IDENTITY (the manifest's entry pak + scene name — never
    // a scene index, never the source .tour). Mutually exclusive with
    // --pak and --scene-index (the legacy single-pak surface stands
    // unchanged beside it).
    std::string project;
    // Scene id (GI bake stem). Empty = pak stem.
    std::string sceneId;
};

// The full host run configuration: the parsed CLI options + the
// host-supplied state the parser must NEVER touch. RunPakApp consumes
// this; main() assembles it (CLI parse -> ViewerOptions, then installs
// the RunConfig snapshot and any host extension hooks).
struct PakAppConfig {
    ViewerOptions cli;
    // Central run config (parsed once in main; Log/WarnUnknown there).
    // Carried by value so the renderer consumes the same snapshot.
    tour::RunConfig run;
    // A project may supply pass defaults, an optional scenario driver and
    // a world preparation step. The driver also runs during benchmarks.
    // Preparation runs after asset registration, before GPU scene creation.
    // Throw on failure. The renderer owns the callback through teardown.
    std::function<void(tour::WorldRendererConfig&)> passDefaults;
    std::function<std::shared_ptr<tour::IAppElement>(tour::WorldRenderer&,
                                                     std::shared_ptr<tour::World*>)>
        createDriver;
    std::function<void(tour::World&, tour::WorldRenderer&)> prepareWorld;
    bool EnableExtensions(bool optIn) const {
        return !extraElements.empty() && (!cli.IsBenchmark() || optIn);
    }
    // ---- Host extension elements (the game-host hook) ----
    // A game host installs factories that RunPakApp stacks OVER the
    // renderer element (after its onAttach loaded the world), IN THE
    // GIVEN ORDER (attach order = list order; detach is reverse — a
    // game element drops off the stack before the renderer tears the
    // world down). Returning null from a factory skips that element
    // (the env kill switch lives there). Bench runs never stack them
    // (capture determinism — RunPakApp gates). The plain viewer
    // installs the authored audio service here.
    // `session` is the launch's SHARED content session (the
    // ProjectRuntime over the content registry): present on a
    // --project launch (the manifest adopted, every listed pak's
    // backend adopted as the preloads resolve, the loose discovery
    // tree registered as an override) and on the multi-pak discovery
    // lane as well as the single-pak lane. A game element builds
    // its layers over IT (the scene-aware audio rides the shared
    // images + the shared provider selection — no second package
    // universe re-reading the archives).
    std::vector<std::function<std::shared_ptr<tour::IAppElement>(
        tour::App& host,
        tour::WorldRenderer& renderer,
        std::shared_ptr<tour::World*> worldHandle,
        const std::shared_ptr<app::ProjectRuntime>& session)>>
        extraElements;
    // True when an extension element owns the camera (RunPakApp then
    // parks the renderer element's FPS camera drive for the whole run).
    bool extraOwnsCamera = false;
    // Opt out of the viewer's automatic animation/effect timing when the
    // application publishes its own simulation and presentation state.
    bool manualWorldTiming = false;
    // ---- THE COMPILED-CATALOG GATE (fatal bootstrap validation) ----
    // A game host installs this to prove ITSELF against the deployed
    // content BEFORE any graphics work: RunPakApp builds the session,
    // calls the gate, and a refusal is FATAL (the version-skew
    // contract — a game binary and its deployed content may never
    // silently disagree; the old behavior logged + ran anyway). Use
    // the typed AttachCompiledCatalog helper below to install it over
    // the generated project.h's own types (no reinterpret_cast in
    // game code). Null = no compiled catalog (the plain viewer).
    std::function<bool(app::ProjectRuntime& session, std::string& err)> compiledCatalogGate;
};

// Parse argv into `opts` (the dedicated CLI options object — nothing else
// is read or reset). Returns true on success; on `--help`/unknown args/bad
// values prints to stdout/stderr and returns false with exitCode set
// (EXIT_SUCCESS for --help, EXIT_FAILURE otherwise). glTF never appears on
// this surface: import-only content (the editor/import.exe own the import;
// the App loads cooked paks / .tapp manifests exclusively) — a --gltf
// argument is simply an unknown argument.
bool ParsePakAppArgs(int argc, const char* argv[], ViewerOptions& opts, int& exitCode);

// One-call run: InitMemory, background pak preload overlapped with renderer
// init, world-source install, renderer wiring (passes/bench/DLSS/control,
// host extensions), Run(), ShutdownMemory. Returns the process exit
// code.
int RunPakApp(PakAppConfig cfg);

// Shared viewer startup for executables that serve authored scene audio.
void InitializeViewer(PakAppConfig& cfg);

} // namespace app
