// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include <Engine/App/geometry_budget.h>
#include <Engine/Placement/placement_ir.h>
#include <Engine/Renderer/virtual_shadow.h>
#include <Engine/Renderer/visibility_policy.h>
#include <Engine/Scene/atmosphere_settings.h>
#include <Engine/Scene/water_settings.h>
#include <Engine/WorldPartition/WeatherState.h>
// Central run configuration: ALL TOURMALINE_* env vars, parsed once.
//
// Layering (environments are authored content):
//   1. Scene seed (base): PushVolumetricEnv/PushPostfxEnv copy the authored
//      SceneEnv into renderer state on every scene load/rebind.
//   2. Headless pins (override): this snapshot. WorldRenderer stores it at
//      Configure and re-applies it after EVERY seed (scene load/rebind
//      would otherwise stomp a pin). Parse() validates each pin once and
//      warns; invalid pins are left unset so the authored scene wins.
//   3. UI session (live): the demo App's panels/keys stay live after pins.
//      Exposing settings in the demo App is fine — the values remain
//      authored content (session overrides, never written back).
//
// Problem this fixes: ~60 TOURMALINE_* knobs were read via scattered
// std::getenv with no types, no ranges, no startup log — typos silently
// no-op'd, A/B runs were not reproducible, and re-reads after a seed could
// disagree mid-run. This header is the single declaration of every knob;
// Parse() reads the environment once, validates, logs one line, and warns
// on unknown TOURMALINE_* names.
//
// Migration discipline (god objects stay intact):
//   - New code takes `const RunConfig&` (or the nested slab it needs).
//   - Authored pins (below) are consumed from the Configure snapshot via
//     ApplyHeadless*Overrides — never getenv after startup.
//   - Device/debug knobs keep their getenv until migrated; semantics are
//     preserved exactly: bool = atoi!=0 unless noted "exact 0", enums
//     accept the same spellings (both AA spellings).

#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace tour {

// Validated authored-content pins (layer 2 of the layering above).
// Parse() maps the raw spellings once; invalid values warn and stay unset
// so the authored scene wins. Nullopt = unset = scene seed wins.
enum class OnOffPin { Off, On };
enum class AaPin { Off, Msaa2x, Smaa1x, SmaaT2x, Msaa2xCustom };
enum class AoPin { None, Ssao, Sao, Cortao };

struct RunConfig {
    // Empty preserves the working-directory layout. Only launch paths and loose
    // asset discovery use this root. Manifest members stay manifest-relative.
    std::string contentDir;
    bool PrepareContentDir(const std::string& cliOverride);
    std::string ResolveContentPath(const std::string& path) const;
    const char* LooseContentRoot() const {
        return contentDir.empty() ? "content" : contentDir.c_str();
    }

    // Optional repeatable gameplay seed, from TOURMALINE_RNG_SEED.
    std::optional<uint64_t> rngSeed;
    // ---- camera (WorldRenderer.cpp Configure) ----
    std::optional<std::string> camFwd; // "x,y,z", wins over yaw
    std::optional<std::string> camPos; // "x,y,z"
    std::optional<float> camYawDeg;
    std::optional<float> camFovDeg; // vertical FOV degrees (overrides authored)
    // skyColor: "x,y,z" linear RGB override for the authored sky (zenith +
    // horizon + ground tint). A render-path diagnostic: a solid bright sky
    // behind the world exposes geometry that fails to occlude it. Unset =
    // authored scene sky wins.
    std::optional<std::string> skyColor;
    // nx,ny,nz,d,cx,cy,cz,radius,divisor,maxDistance,maxDraws,f0
    std::optional<std::string> planarReflection;

    // ---- antialiasing / filtering ----
    // aa: off|msaa2x|msaa|smaa1x|smaat2x|t2x|msaa2xcustom
    std::optional<AaPin> aa;
    bool a2c = false;
    // textureFilter: trilinear|2x|4x|8x|16x
    std::optional<std::string> textureFilter;
    bool terrainPinned = false;
    bool terrain = false;

    // ---- postfx (authored pins: snapshot, re-applied after every seed) ----
    // ssr: 1|on|0|off (unset = authored ssrEnabled wins)
    std::optional<OnOffPin> ssr;
    // ssgi: 1|on|0|off (unset = authored ssgiDiffuseEnabled wins). The
    // DIFFUSE screen-space GI chain (ssgi_diffuse.h — one cosine
    // bounce that replaces the diffuse ambient slice; the AO/ssr pins
    // are the independent neighbors). The chain defaults OFF, so
    // headless captures opt IN with =1.
    std::optional<OnOffPin> ssgi;
    // Default and On use standalone live DDGI. Off suppresses automatic near DDGI.
    // Baked forces page sampling without building a TLAS for DDGI.
    std::optional<OnOffPin> ddgi;
    bool ddgiBakedOnly = false;
    uint32_t ddgiPageCascades = 1; // auto-bake: base only, or base + 2x spacing
    std::optional<bool> ddgiSkyFallback;
    std::optional<float> ddgiShadowLift;
    uint32_t ddgiBounces = 3; // cosine-weighted rays after the primary hit
    bool ddgiFineOnly = true; // runtime sampling policy, independent of the bake plan
    // A negative sentinel keeps each provider's default (map or scene districts).
    float mapStreamingRadius = -1;
    float ddgiStreamRadius = 0;   // metres; zero selects automatic residency
    std::string ddgiBakePlan;     // explicit world grid keys for a sparse offline bake
    std::string ddgiSolarBakeDir; // render all adaptive solar keys in one bake
    // bloomThreshold: 0..16000 pre-exposure HDR (unset = authored wins)
    std::optional<float> bloomThreshold;
    // bloomIntensity: 0..4 tonemap add scale (unset = authored wins)
    std::optional<float> bloomIntensity;
    // bloomFft: 1|on|0|off — opt-in tiled FFT convolution bloom quality
    // mode (unset = standard SPD/raster bloom wins). The ImGui checkbox
    // stays live after.
    std::optional<OnOffPin> bloomFft;
    // ao: 0|off|none|ssao|sao (unset = authored aoMode wins)
    std::optional<AoPin> ao;
    // autoExposure: 0 = manual, else auto (unset = authored/host pin wins).
    // Applied AFTER the host m_autoExposurePin, so an explicit env pin is
    // the more deliberate override and wins.
    std::optional<bool> autoExposure;
    std::optional<bool> dof;
    std::optional<float> dofFocus, dofRange, dofRadius, lensFlare;
    // cubemap: false = kill (analytic-sky fallback); true = keep (same as
    // unset — the kill is the only pin). Unset = authored cubemapEnabled wins.
    std::optional<bool> cubemap;
    std::optional<bool> diffuseProbes;
    // dlss: off|ultraperf|perf|balanced|quality|ultraquality|dlaa
    std::optional<std::string> dlss;
    // Interactive viewers can enable DLSS after launch. A fixed benchmark
    // only needs the Vulkan interposer when an upscaler was requested.
    [[nodiscard]] bool WantsStreamline(bool benchmark) const {
        return dlss ? !dlss->empty() && *dlss != "off" : !benchmark;
    }
    float renderScale = 0.0f; // <=0 = default
    bool spdSet = false;
    bool spd = false;

    // ---- volumetric (authored pins: snapshot, re-applied after every seed) ----
    // volumetric: 1|on|0|off (unset = authored fog tier wins)
    std::optional<OnOffPin> volumetric;
    // volumetricSteps: 4..128 march steps (unset = authored wins)
    std::optional<int> volumetricSteps;
    // volumetricDensity: 0..2 extinction (unset = authored wins). NOTE:
    // a published env-tile bake's base record REPLACES the pass density
    // at weight 1 (EnvZoneVolumetrics), so this pin only reads on the
    // zone-off path — authored content owns the density otherwise.
    std::optional<float> volumetricDensity;
    // giRefresh: 0.1..4 m - the baked-GI base refresh interval inside
    // the fog march (was the hardcoded 0.75; the perf plan item 4).
    std::optional<float> volumetricGiRefresh;
    // fieldCadence: 0.25..4 m - the world-field DENSITY sampling
    // interval (the perf plan item 3: two cached samples, lerped).
    std::optional<float> volumetricFieldCadence;
    // volumetricIntensity: 0..4 scattering intensity (unset = authored
    // wins) — the density pin's sibling; a fogless-authored scene needs
    // it to march at all (the pass gates on intensity > 0).
    std::optional<float> volumetricIntensity;
    // volumetricSun / volumetricGi: 0..4 scatter scales (unset = authored
    // wins) — SUN=0 + GI>0 isolates the probe-ambient scatter for the
    // fog-GI source A/B.
    std::optional<float> volumetricSun;
    std::optional<float> volumetricGi;
    // volumetricGiVolumes: fog-GI GI-volume walk on/off (unset = authored wins)
    std::optional<OnOffPin> volumetricGiVolumes;
    // godrays: 1|on|0|off (unset = authored wins) - the SCREEN-SPACE sun
    // occlusion + radial scattering (godrays.h). Independent of the CSM
    // fog shadows and of EVSM (it reads only the scene depth - the fog
    // sun-occlusion fallback under EVSM).
    std::optional<OnOffPin> godrays;
    // godraysIntensity: 0..4 (unset = authored wins) - the additive
    // strength (the panel slider's headless twin; heavy values make the
    // shaft structure pixel-visible in A/B diffs even against blown
    // sky).
    std::optional<float> godraysIntensity;
    // ---- sun contact shadows (the pre-Main depth raymarch, ----
    // ---- contact_shadow.h; the contact-hardening detail the CSM ----
    // ---- texel size cannot resolve) ----
    // contactShadows: 1|on|0|off (unset = default wins)
    std::optional<OnOffPin> contactShadows;
    // Independent global opt-in for point/spot contact shadows.
    std::optional<OnOffPin> localContactShadows;
    // contactShadowSteps: 4..32 march samples (unset = default wins)
    std::optional<int> contactShadowSteps;
    // contactShadowDist: 0.05..2 m march length (unset = default wins) -
    // the panel slider's headless twin, so scene-scale tuning can be
    // A/B'd in captures without the UI.
    std::optional<float> contactShadowDist;
    // contactShadowThickness: 0.005..0.2 m thin-occluder acceptance
    // band (unset = default wins) - same reasoning as _DIST.
    std::optional<float> contactShadowThickness;
    // contactShadowRes: 1 = full | 2 = half visibility resolution
    // (unset = default wins) - the A/B the tuning plan asks to
    // benchmark rather than assume.
    std::optional<int> contactShadowRes;
    // fogCsm: 0|off = no fog sun shadowing, 1|on|csm (default) = the
    // march's per-segment CSM tap, 2|coarse = the dedicated volumetric
    // shadow tile (the marked-large-occluder pass; works under EVSM).
    std::optional<int> fogCsm;

    // ---- shadows ----
    // ds: 1|on|0|off (empty = default)
    std::optional<std::string> ds;
    int dsDump = -1;
    int dsViz = -1; // 0..7, Debug DS_DEBUG_VIZ only
    bool evsmSet = false;
    bool evsm = false; // default OFF (PCF)
    float evsmSoft = -1.0f;
    bool sdsm = false;
    shadow_pages::Mode shadowMaps = shadow_pages::Mode::Cascades;
    float shadowPageMetres = 40.f;
    bool cinematicShadows = false;
    int evsmDump = -1;
    int capture = -1; // frame index, must be < --bench
    bool decalsSet = false;
    bool decals = true;
    int decalAutosplat = -1;

    // ---- GI / ambient ----
    // ambient: ddgi|dynamic|all|baked|ddgibaked|ddgihybrid|probes|skyibl|ibl|off|none
    std::optional<std::string> ambient;
    // giLegacy: 1|on|0|off overlap with ambient
    std::optional<std::string> gi;
    // giIntensity: 0..2 ambient scale, clamped (the panel slider's
    // headless twin; unset = the renderer default wins)
    std::optional<float> giIntensity;
    // lightmap: 1|on|0|off proxy lightmap branch (unset = default wins)
    std::optional<OnOffPin> lightmap;
    // normalFix: 1|on|0|off JHFAA-style shading-normal validity correction
    // (unset = default OFF wins — experimental, docs/jhfaa_normal_fix.md)
    std::optional<OnOffPin> normalFix;
    // normalFixDebug: 1|on|0|off the red/orange violation overlay view
    // (unset = off). Independent of normalFix so violations can be viewed
    // with the correction off (baseline extent) or on (residue).
    std::optional<OnOffPin> normalFixDebug;
    // probePremix: 1|on|0|off GPU probe pre-mix (unset = default wins)
    std::optional<OnOffPin> probePremix;
    int giDebug = -1; // 0..7 (5 = raw SG, 6 = redistribution D, 7 = dilated coverage W_dilated)
    int giDebugLevel = -1; // 0..7
    bool giPoints = false;
    bool giOcclude = false;
    bool giVolumesKilled = false; // GI_VOLUMES=0 demotes FULL->Octree
    int cubemapDebug = -1;        // 0..2
    bool iblKilled = false;       // IBL=0 mutes ambient

    // ---- geometry / culling ----
    // Unset retries individual shadow frusta only when the shared selection overflows.
    std::optional<OnOffPin> shadowCpuCascadeLeaves;
    // GPU Scene directional shadows only. Zero keeps every caster.
    float shadowMinCasterTexels = 0.0f;
    // Hierarchy PCF receiver sweep. Disable for comparisons with tile-only culling.
    bool shadowReceiverCull = true;
    // Multiplier on the directional shadow error budget at the last cascade.
    float shadowFarLodScale = 1.0f;
    bool rayHulls = false;       // consume the scene's offline placement hull asset
    float raySunDistance = 0.0f; // 0 leaves the direct RT sun range unchanged
    // Main view, estimated diameter using the GPU Scene LOD metric.
    float gpuSceneMinPixels = 0.0f;
    bool hizKilled = false;
    VisibilityPolicy visibility{};
    AtmosphereOverrides atmosphere;
    std::optional<worldchannels::WeatherState> weatherProfile;
    std::optional<float> timeOfDay; // fixed local hour unless daySeconds is set
    std::optional<float> daySeconds;
    std::string dayProbes, nightProbes; // optional cooked GI volume paths
    std::optional<float> detailRadius;  // metres, camera-centered detail provider

    std::optional<PlacementFieldMode> placementFields; // optional launch override
    float canopyMinPixels = 0.45f;                     // projected tree height in the render target
    std::optional<bool> canopyFull; // auto selects the painted set within the device budget
    std::optional<bool> rayTracedSunShadows; // unset keeps the authored setting (default off)
    bool canopyCpuCull = true;               // broad phase before resolving roots
    bool canopyBatch = true;                 // resident culling and draw batching
    std::optional<bool> canopyDepthPrepass;  // automatic for high-resolution full canopy
    bool placementOpaqueMesh = false;        // opt in to counted static placement batches
    bool placementCardMesh = false;          // opt in to octahedral canopy mesh batches
    bool placementMesh = true;               // task/mesh for batched procedural canopies
    bool placementDiag = false;              // sampled camera bin readback, diagnostic only
    // Optional host policy. Ordinary viewers leave these unset. Apply
    // shadow defaults before any explicit renderer overrides.
    struct TerrainCascades {
        uint32_t resolution;
        float reach, fade, splitNear;
    };
    std::optional<TerrainCascades> terrainCascades;
    bool terrainEcotopes = false;
    bool placementPrototype = false;
    bool probeCapture = false;
    float worldStartSeconds = 0.f;
    std::vector<std::pair<std::string, std::string>> benchmarkPins;
    bool lodKilled = false; // LOD=0 pins LOD0
    bool lodFullKilled = false;
    bool shaderLodKilled = false;
    bool splitKilled = false; // SPLIT=0 legacy prepass flow
    bool wireframe = false;
    bool blendedGeometry = true; // BLENDED_GEOMETRY=0 isolates the opaque and masked scene.
    uint64_t cullFlags = 0;
    bool cullFlagsSet = false;
    bool freezeCull = false;
    bool meshSet = false; // renderer-level pin (WorldRenderer.cpp:909)
    bool mesh = true;
    bool streamingKilled = false; // STREAMING=0 full-resident
    // seedHistoryKilled: GFX_SEED_HISTORY=0 disables the gfx chain's
    // temporal seed/remainder split — every frustum-kept slot draws in the
    // seed depth pass. The disocclusion diagnostic: if an over-cull
    // artifact disappears under it, the temporal history classification
    // (prev-kept bits) is implicated. Unset = the split runs on the
    // filter's final-visibility history.
    bool seedHistoryKilled = false;
    // ---- geometry LOD streaming (geometry_streamer.h; the serializer
    // reads the env DIRECTLY at cluster load - the gate must decide at
    // parse time what defers - this field only carries the log/known-
    // list plumbing) ----
    std::optional<OnOffPin> geometryStreaming;
    // The host supplies the validated aggregate CLI allocation before setup.
    // The environment budget is a separate, optional working-set stress pin.
    std::optional<uint32_t> geometryBudgetMb;
    uint32_t geometryArenaMb = 0;
    bool coarseOnly = false;
    GeometryBudget Geometry() const {
        using Source = GeometryBudget::Source;
        if (geometryArenaMb)
            return {Source::CommandLine, geometryArenaMb, coarseOnly, geometryEvictIdle};
        if (geometryBudgetMb)
            return {Source::Environment, *geometryBudgetMb, coarseOnly, geometryEvictIdle};
        return {Source::Automatic, 0, coarseOnly, geometryEvictIdle};
    }
    // geometryEvictIdle: frames a promoted sibling must stay untouched
    // (neither drawn nor demanded) before it is eviction-eligible.
    std::optional<uint32_t> geometryEvictIdle;

    // ---- capture / audit ----
    int audit = -1;
    std::optional<std::string> debugView;
    std::optional<float> giClayEv; // Diagnostic gain only, shared by DDGI and SSGI clay.
    float hitchLogMs = 0.0f;       // 0 = off
    bool leanStartup = false;      // Pak host skips Streamline and disk pipeline cache I/O
    // Windowed benchmark output in pixels. Zero leaves the host size alone.
    uint32_t benchWidth = 0;
    uint32_t benchHeight = 0;
    std::optional<uint32_t> textureViewerReplayFrame;
    bool benchHidden = false; // diagnostic --bench runs only, still acquires and presents
    bool statsHud = false;    // initial Ctrl+T state for interactive runs and recordings
    bool materialCensus = false;
    int ssrStencilView = 0; // 0 = off, 1..3 armed (needs SSR_DUMP)
    int ssrDump = -1;

    // ---- device / backend (impl.cpp) ----
    bool hostCopyKilled = false;                 // exact "0"
    bool meshDeviceKilled = false;               // exact "0", device-level
    bool aftermathKilled = false;                // exact "0"
    std::optional<std::string> serialize;        // csv of all|split|main|uploads
    std::optional<std::string> barrierTrace;     // frame N or all
    bool asyncComputeKilled = false;             // "0"|"off"
    std::optional<std::string> pipelineCacheDir; // unset=user cache, <dir>=custom, off|0=off
    bool noValidation = false;
    bool traceWaits = false;

    // ---- texture streaming (texture_streamer.h) ----
    // Mip bias added to the streamer's wanted-mip demand on BOTH feedback
    // paths (the gfx filter's GPU readback + the CPU screen-coverage
    // heuristic; positive = coarser, negative = sharper). The
    // resolution-scaling study (tools/perf_harness.py --resolutions) pins
    // it to log2(render_scale) so every studied resolution demands the
    // SAME asset quality as the 1080p reference — without it, higher
    // render resolutions legitimately demand higher-quality textures and
    // the scaling table conflates pixels with asset work.
    float texstreamMipBias = 0.0f;
    bool texstreamTrace = false; // any of 4 presence sites

    // ---- GPU-driven cull baseline dump (the SSR_DUMP diagnostic family;
    // see docs/perf_harness.md "Cull baselines") ----
    // 1-based GPU Scene Main candidate frame, read after that flight's fence.
    bool gpuSceneVisibility = false;
    bool gpuSceneVisibilityProd = false;
    int cullDump = -1;

    // ---- editor ----
    bool editorVpQuad = false;
    bool editorMeshlets = true;
    bool editorLods = true;
    bool editorShaderLods = false; // far-shading derivation opt-in (default off)
    std::optional<std::string> editorOpenAt;
    std::optional<std::string> editorOpenAt2;

    // ---- terrain (tiled heightfield; see Rendergraph/terrain_*.h) ----
    // hfshadow: -1 unset | 0|off | 1|near (shadowmap receive only) |
    //           2|full (receive + raymarched distant self-shadow)
    int terrainHfShadow = -1;
    bool canopyFog = true;
    // hfshadowSteps: 4..64 heightfield raymarch steps (unset = default 32)
    std::optional<int> terrainHfShadowSteps;
    int terrainRelief = 2;              // 0 off, 1 normals, 2 parallax, 3 local displacement
    bool terrainScatterMesh = true;     // task/mesh for grass, ground cards and small meshes
    bool terrainGrass = true;           // ecotope-painted terrain only
    uint32_t terrainGrassAlphaSize = 0; // 0 uses RGBA, otherwise square R8 atlas side
    WaterSettings water{};
    std::optional<float> terrainWaterLevel; // horizontal water plane, world Y in metres

    // Parse the environment once. Never throws; bad values warn to stderr
    // and fall back to defaults (same as the historical per-site behavior).
    static RunConfig Parse();
    // One startup log line (selected non-defaults) + full dump when
    // TOURMALINE_TRACE-equivalent verbosity is wanted. Call once from main.
    void Log() const;
    // Warn for any TOURMALINE_* in the environment this struct does not know.
    // Call once from main after Parse.
    static void WarnUnknown(std::span<const char* const> hostPins = {});
};

// Compat helpers with the exact historical semantics, so migrated call sites
// read identically to the old getenv blocks.
bool EnvBoolAtoi(const char* v);      // atoi(v)!=0
bool EnvExactZeroKill(const char* v); // v=="0"
bool ParseVec3(const char* v, float& x, float& y, float& z);

} // namespace tour
