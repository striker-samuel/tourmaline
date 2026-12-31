// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include <Engine/App/SettingsRegistry.h>
#include <Engine/Camera/cinematic_lens.h>
#include <Engine/Camera/physical_camera.h>
// WorldRenderer: whole-frame renderer over a WORLD. The host (App's
// main.cpp, the editor's live view) owns all content loading — scenes
// arrive as a resolved tour::World whose clusters/resources are already
// uploaded to the context and render by handles. The renderer knows
// nothing about paks, scene files or scene discovery; it owns every
// framegraph resource (pipelines, targets, per-frame buffers) and
// renders whatever world it was handed.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <glm/glm.hpp>

#include <Engine/App/RunConfig.h>
#include <Engine/App/app.h>
#include <Engine/App/keybindings.h>
#include <Engine/App/snapshot_sequence.h>
#include <Engine/App/world.h>
#include <Engine/App/world_map_view.h>
#include <Engine/Camera/camera.h>
#include <Engine/GI/bake.h>
#include <Engine/GI/bc6h.h>
#include <Engine/GI/cubemap_volume.h>
#include <Engine/GI/ddgi_emitters.h>
#include <Engine/GI/ddgi_prototype_plan.h>
#include <Engine/GI/lightmap.h>
#include <Engine/GI/probe_census.h>
#include <Engine/GI/regular_volume.h>
#include <Engine/ImGui/RenderScaleEdit.h>
#include <Engine/Memory/arena_flat_array.h>
#include <Engine/Memory/linear_vector.h>
#include <Engine/Placement/placement_gpu.h>
#include <Engine/Placement/placement_stream_provider.h>
#include <Engine/Profile/profile.h>
#include <Engine/Renderer/DebugDraw.h>
#include <Engine/Renderer/DebugDrawChannel.h>
#include <Engine/Renderer/ExposureHistory.h>
#include <Engine/Renderer/ShapeScene.h>
#include <Engine/Renderer/WorldRenderTiming.h>
#include <Engine/Renderer/WorldRendererSettings.h>
#include <Engine/Renderer/cubemap.h>
#include <Engine/Renderer/geometry_streamer.h>
#include <Engine/Renderer/gpu_scene_blend_order.h>
#include <Engine/Renderer/gpu_scene_fused_expand.h>
#include <Engine/Renderer/gpu_scene_hierarchy.h>
#include <Engine/Renderer/gpu_scene_raster_geometry.h>
#include <Engine/Renderer/gpu_scene_raster_ownership.h>
#include <Engine/Renderer/gpu_scene_render_view_bridge.h>
#include <Engine/Renderer/gpu_scene_static.h>
#include <Engine/Renderer/gpu_scene_task_mesh_runtime.h>
#include <Engine/Renderer/gpu_scene_texture_demand.h>
#include <Engine/Renderer/gpu_scene_transparent_bin.h>
#include <Engine/Renderer/gpu_scene_transparent_order.h>
#include <Engine/Renderer/gpu_scene_validation.h>
#include <Engine/Renderer/gpu_scene_world.h>
#include <Engine/Renderer/gpu_visibility_runtime.h>
#include <Engine/Renderer/local_shadow_cull.h>
#include <Engine/Renderer/planar_draw_bounds.h>
#include <Engine/Renderer/procedural_paths.h>
#include <Engine/Renderer/ray_hull_asset.h>
#include <Engine/Renderer/ray_tracing_debug.h>
#include <Engine/Renderer/renderview.h>
#include <Engine/Renderer/skin_output_span.h>
#include <Engine/Renderer/static_vertex_heap.h>
#include <Engine/Renderer/texture_streamer.h>
#include <Engine/Renderer/texture_viewer_replay.h>
#include <Engine/Rendergraph/bloom.h>
#include <Engine/Rendergraph/cascadedshadowmap.h>
#include <Engine/Rendergraph/cortao.h>
#include <Engine/Rendergraph/deferredshadow.h>
#include <Engine/Rendergraph/depth.h>
#include <Engine/Rendergraph/dlss.h>
#include <Engine/Rendergraph/dof.h>
#include <Engine/Rendergraph/environment.h>
#include <Engine/Rendergraph/envzones.h>
#include <Engine/Rendergraph/evsm.h>
#include <Engine/Rendergraph/exposure.h>
#include <Engine/Rendergraph/forwardplus.h>
#include <Engine/Rendergraph/giprobe.h>
#include <Engine/Rendergraph/hdr.h>
#include <Engine/Rendergraph/meshparticles.h>
#include <Engine/Rendergraph/motionblur.h>
#include <Engine/Rendergraph/motionvector.h>
#include <Engine/Rendergraph/msaa.h>
#include <Engine/Rendergraph/msaa_custom_resolve.h>
#include <Engine/Rendergraph/particles.h>
#include <Engine/Rendergraph/planar_reflection.h>
#include <Engine/Rendergraph/probeball.h>
#include <Engine/Rendergraph/probepremix.h>
#include <Engine/Rendergraph/skinning.h>
#include <Engine/Rendergraph/smaa.h>
#include <Engine/Rendergraph/spotshadow.h>
#include <Engine/Rendergraph/ssgi.h>
#include <Engine/Rendergraph/ssgi_diffuse.h>
#include <Engine/Rendergraph/ssr.h>
#include <Engine/Rendergraph/terrain.h>
#include <Engine/Rendergraph/tonemap.h>
#include <Engine/Rendergraph/ui.h>
#include <Engine/Rendergraph/volumetric.h>
#include <Engine/Utils/thread_pool.h>
#include <Engine/Vfs/vfs.h>
#include <Engine/WorldFields/WorldField.h>
#include <Engine/WorldFields/WorldFieldCodec.h>
#include <Engine/WorldFields/WorldFieldProvider.h>
#include <Engine/WorldPartition/CubemapChannel.h>
#include <Engine/WorldPartition/DiffuseProbeGrid.h>
#include <Engine/WorldPartition/WorldEnvTileProvider.h>
#include <Engine/WorldPartition/WorldEnvTiles.h>
#include <Engine/WorldPartition/WorldPartition.h>

#include <Engine/App/Element.h>
#include <Engine/GI/ddgi_page.h>
#include <Engine/Renderer/GameUiRenderer.h>
#include <Engine/Renderer/GfxRenderer.h>
#include <Engine/Renderer/Renderer.h>
#include <Engine/Renderer/WorldRendererConfig.h>
#include <Engine/Renderer/material_gpu_records.h>
#include <Engine/Rendergraph/ForwardPlusRenderer.h>
#include <Engine/Rendergraph/FrameContext.h>
#include <Engine/Rendergraph/contact_shadow.h>
#include <Engine/Rendergraph/ddgi.h>
#include <Engine/Rendergraph/ddgi_bake_pages.h>
#include <Engine/Rendergraph/godrays.h>

namespace tour {
struct PlacementWorldRuntime;
class EffectEmitters;
namespace motion {
class EffectPlayer;
}
struct PlacementDrawPrograms;
class BakedPlacementRuntime;
struct DdgiBakeFingerprintCache;
struct DdgiPageWindow;
} // namespace tour

namespace tour {

// Frame-pass presets are owned by the CPU-only policy collaborator.
// ---------------------------------------------------------------------------
// (Debug-UI dock position: removed - the panel is a fixed full-height side
// bar on the Right. The top-left corner stays free for the stats HUD.)
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// Antialiasing mode (ImGui combo). MSAA 2x and SMAA are mutually exclusive:
// running SMAA on top of an MSAA-resolved image wastes the resolve without
// adding subpixel coverage (SMAA S2x/4x are separate, unported modes).
// ---------------------------------------------------------------------------
enum class AaMode : int {
    Off = 0,
    Msaa2x = 1,
    Smaa1x = 2,
    SmaaT2x = 3,
    Msaa2xCustom = 4, // opt-in programmable HDR resolve
};

// ---------------------------------------------------------------------------
// Texture filtering mode (renderer-configurable, UI toggle).
// Trilinear = linear min/mag, linear-between-mips (lowest option, default).
// AnisoNx  = trilinear + anisotropic filtering with maxAnisotropy N
// (VK_SAMPLER_ANISOTROPY, clamped to the device maxSamplerAnisotropy).
// Applies to the bindless texture samplers (slot 0 Repeat + slot 2 Clamp,
// which also covers cubemaps via dedup) through in-place sampler recreate.
// ---------------------------------------------------------------------------
enum class TextureFiltering : int {
    Trilinear = 0,
    Anisotropic2x = 1,
    Anisotropic4x = 2,
    Anisotropic8x = 3,
    Anisotropic16x = 4,
};
inline const char* TextureFilteringName(TextureFiltering m) {
    switch (m) {
    case TextureFiltering::Trilinear:
        return "Trilinear";
    case TextureFiltering::Anisotropic2x:
        return "Anisotropic 2x";
    case TextureFiltering::Anisotropic4x:
        return "Anisotropic 4x";
    case TextureFiltering::Anisotropic8x:
        return "Anisotropic 8x";
    case TextureFiltering::Anisotropic16x:
        return "Anisotropic 16x";
    }
    return "?";
}
inline float TextureFilteringAnisotropy(TextureFiltering m) {
    switch (m) {
    case TextureFiltering::Trilinear:
        return 1.0f;
    case TextureFiltering::Anisotropic2x:
        return 2.0f;
    case TextureFiltering::Anisotropic4x:
        return 4.0f;
    case TextureFiltering::Anisotropic8x:
        return 8.0f;
    case TextureFiltering::Anisotropic16x:
        return 16.0f;
    }
    return 1.0f;
}
// Parses TOURMALINE_TEXTURE_FILTER / UI strings: trilinear | 2x | 4x | 8x |
// 16x (also accepts "anisoNx"/"anisotropicNx"/bare "N"). Legacy "bilinear"
// maps to Trilinear. Returns true on success.
inline bool TextureFilteringFromString(std::string_view s, TextureFiltering& out) {
    // Lower-case + strip "anisotropic"/"aniso" prefix so "Anisotropic 8x",
    // "aniso8x", "8x", "8" all converge below.
    char buf[32]{};
    size_t n = 0;
    for (char c : s) {
        if (n + 1 >= sizeof(buf))
            break;
        buf[n++] = static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c);
    }
    buf[n] = '\0';
    std::string_view v{buf, n};
    // Trim ASCII whitespace.
    while (!v.empty() && (v.front() == ' ' || v.front() == '\t'))
        v.remove_prefix(1);
    while (!v.empty() && (v.back() == ' ' || v.back() == '\t'))
        v.remove_suffix(1);
    if (v == "trilinear" || v == "tri") {
        out = TextureFiltering::Trilinear;
        return true;
    }
    if (v == "bilinear" || v == "bi") {
        out = TextureFiltering::Trilinear; // lowest option is trilinear now
        return true;
    }
    if (v.starts_with("anisotropic"))
        v.remove_prefix(11);
    else if (v.starts_with("aniso"))
        v.remove_prefix(5);
    while (!v.empty() && v.front() == ' ')
        v.remove_prefix(1);
    if (!v.empty() && v.back() == 'x')
        v.remove_suffix(1);
    if (v == "2") {
        out = TextureFiltering::Anisotropic2x;
        return true;
    }
    if (v == "4") {
        out = TextureFiltering::Anisotropic4x;
        return true;
    }
    if (v == "8") {
        out = TextureFiltering::Anisotropic8x;
        return true;
    }
    if (v == "16") {
        out = TextureFiltering::Anisotropic16x;
        return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Ambient / GI source selection (N cycles). This leaves the visible sky
// dome, direct sun and cascaded shadows independent.
//   Ddgi:       two live cascades fading to sky IBL (default).
//   All:        baked lighting and sky for uncovered pixels.
//               Probe scenes use near DDGI. SH9 is for distant terrain.
//   Lightmaps:  baked 2D SG lightmaps ONLY (static draws) — RETIRED
//               (lightmaps are deprecated; the mode is commented out below)
//   Probes:     baked 3D probes ONLY (regular grids + convex volumes —
//               the palette view splits grid vs volume per pixel)
//   SkyIbl:     analytic sky IBL only (all baked sources disabled)
//   Off:        no GI/ambient contribution at all (pure direct sun frame)
//   Baked:      All's baked sources with the sky IBL fallback OFF —
//               uncovered pixels and the GI-volume composite base take
//               direct only (baked-field isolation: what the bakes
//               contribute alone, no analytic sky anywhere in the
//               ambient)
//   Ddgi:       live DDGI tracing only (baked pages only on non-RT).
//   DdgiBaked:  baked DDGI pages only (no live tracing); uncovered
//               pixels fall back to sky IBL.
//   DdgiHybrid: live near cascade + baked DDGI pages beyond it (no
//               bright sky fallback in the far field).
// ---------------------------------------------------------------------------
enum class AmbientMode : int {
    All = 0, // automatic near DDGI, baked GI, SH9 and sky fallback
    // Lightmaps = 1, // baked lightmaps only (RETIRED: lightmaps are
    //                 // deprecated; the value stays reserved so Probes keeps
    //                 // its stable ID — see "Preserve existing IDs" below)
    Probes = 2,     // baked probe systems only (grids + volume)
    SkyIbl = 3,     // analytic sky IBL only
    Off = 4,        // direct light only
    Baked = 5,      // All minus the sky fallback (baked GI isolation)
    Ddgi = 6,       // live only, or baked DDGI on non-RT devices
    DdgiBaked = 7,  // baked DDGI pages ONLY (no live tracing)
    DdgiHybrid = 8, // live near cascade + baked DDGI pages beyond it
};
// Preserve existing IDs. Legacy screen-space probe settings (7) use DDGI,
// so AmbientModeFromQuality clamps at Ddgi — DdgiBaked is UI-only and never
// a legacy quality value.
inline constexpr AmbientMode AmbientModeFromQuality(int value) {
    if (value == 1) // retired lightmaps-only setting
        return AmbientMode::Baked;
    return static_cast<AmbientMode>(std::clamp(value, 0, int(AmbientMode::Ddgi)));
}
inline const char* AmbientModeName(AmbientMode m) {
    switch (m) {
    case AmbientMode::All:
        return "Automatic GI";
    // case AmbientMode::Lightmaps:
    //     return "Lightmaps only";
    case AmbientMode::Probes:
        return "Probes only (grids + volume)";
    case AmbientMode::SkyIbl:
        return "Sky IBL only";
    case AmbientMode::Off:
        return "Off (direct only)";
    case AmbientMode::Baked:
        return "Baked (no sky fallback)";
    case AmbientMode::Ddgi:
        return "DDGI";
    case AmbientMode::DdgiBaked:
        return "DDGI (baked)";
    case AmbientMode::DdgiHybrid:
        return "DDGI (live + baked)";
    }
    return "?";
}

// Optional EVSM-only tile limit: 0 leaves the full PCF tile size.
// A higher cap never upscales the requested shadow resolution.
inline constexpr uint32_t CappedEvsmTileResolution(uint32_t requested, uint32_t maxTile) {
    return maxTile ? std::min(requested, maxTile) : requested;
}
static_assert(CappedEvsmTileResolution(1024, 0) == 1024);
static_assert(CappedEvsmTileResolution(1024, 512) == 512);
static_assert(CappedEvsmTileResolution(256, 512) == 256);

// ---------------------------------------------------------------------------
// RENDER QUALITY CONFIG (host-owned, never scene content): HOW the
// renderer runs — the GI/ambient source, the per-source opt-ins, the
// probe pre-mix, EVSM shadows, and (the editor-parity extension) the
// full session-quality surface the App's Quality tab drives: display
// (render scale/DLSS/filtering/transparency), the directional
// cascades, the local-light shadow budgets, sun contact shadows,
// diffuse SSGI, the SSR trace detail, and the motion-blur/DOF detail
// knobs. This is machine/session state exactly
// like present mode: the editor drives it live from the
// Render tab (PushRenderQuality, re-applied after every WYSIWYG attach
// so the session's choices beat the loaders' on-when-baked defaults),
// the App's panels/keys drive the same members per session, headless
// runs pin them via TOURMALINE_* (RunConfig). Nothing here rides tours/
// paks — the scene's ::tour::SceneRenderSettings owns the LOOK (bloom/tonemap/
// exposure/AO/SSR enable+intensity/AA/enables) only. Defaults mirror
// the engine's unauthored state FIELD FOR FIELD (a session that never
// touches the panel must render the unauthored default).
// ---------------------------------------------------------------------------
enum class DdgiPolicy { Default, Hybrid, Pages };

struct RenderQualityConfig {
    int giMode = static_cast<int>(AmbientMode::Ddgi);
    float giIntensity = 1.0f;       // 0..2 baked-GI + sky-IBL ambient scale
    bool lightmapsEnabled = false;  // proxy lightmap branch (opt-in)
    bool regProbesEnabled = true;   // regular probe grids (dynamic-object GI)
    bool giVolumesEnabled = true;   // convex GI volumes (confined-space GI)
    bool probePremixEnabled = true; // GPU probe pre-mix (single-fetch path)
    bool evsmEnabled = false;       // EVSM moment shadows (else PCF)
    float evsmSoftness = 1.0f;      // EVSM penumbra artistic scale (0 = hard)
    // Optional host-side EVSM memory caps (0 = follow the PCF tile size).
    // EVSM uses six RGBA32F atlas images plus MSAA depth per atlas, so
    // editor live previews can request smaller tiles without lowering
    // the ordinary PCF shadow resolution.
    uint32_t evsmDirTileLimit = 0;
    uint32_t evsmLocalTileLimit = 0;

    // ---- The SESSION-quality surface beyond the ambient block (the
    // editor's Render tab parity with the App's Quality tab): every
    // renderer knob that is NOT scene content and NOT already in the
    // block above. Defaults are the RENDERER'S OWN member defaults,
    // mirrored field-for-field — a session that never touches the panel
    // must render exactly the unauthored engine default (an off-default
    // default here would silently change the look on every push). The
    // look halves (SSR enable/intensity, motion-blur/DOF/cubemap
    // enables, AA) stay in ::tour::SceneRenderSettings and are deliberately
    // absent below.
    // Display.
    float renderScale = 1.0f; // 0.25..2 (RENDER_SCALE_MIN/MAX)
    smvk::DlssMode dlssMode = smvk::DlssMode::Off;
    tour::TransparentMode transparentMode = tour::TransparentMode::Blended;
    TextureFiltering textureFiltering = TextureFiltering::Trilinear;
    // Directional cascades.
    shadow_pages::Mode shadowMaps = shadow_pages::Mode::Cascades;
    float shadowPageMetres = 40.f;
    uint32_t cascadeResolution = 1024; // 512/1024/2048/4096
    float cascadeLambda = 0.8f;
    bool sdsmEnabled = false;        // stable cascade splits by default, including open worlds
    float cascadeMaxDistance = 0.0f; // 0 = automatic, up to 1200 m
    float cascadeDepthBiasScale = 1.0f;
    float cascadeNormalBiasScale = 1.0f;
    // Local-light shadow budgets (per-light flags exist on the lights;
    // these are the frame budgets + cutoffs).
    bool spotShadowsEnabled = true;
    int spotShadowMax = 8;
    float spotShadowMaxDistance = 45.0f;
    bool pointShadowsEnabled = true;
    int pointShadowMax = 1;
    float pointShadowMaxDistance = 45.0f;
    // EVSM extras (the enable/softness ride the block above).
    smvk::EvsmPipelineMode evsmPipeline = smvk::EvsmPipelineMode::SameFrame;
    float evsmSpotLightSize = 0.35f;
    // Sun contact shadows (contact_shadow.h).
    bool contactShadowsEnabled = false;
    float contactShadowMaxDistance = 0.35f;
    float contactShadowThickness = 0.03f;
    float contactShadowStartBias = 0.01f;
    int contactShadowSteps = 12;
    int contactShadowResolutionDivisor = 2; // 1 full | 2 half
    // Hardware KHR ray-query shadows: independent of screen-space
    // contacts and disabled by default. Static world TLAS rebuilds when
    // the opaque caster list or transforms change.
    bool rayTracedSunShadowsEnabled = false;
    // Applies alpha-masked geometry to the hardware TLAS on EXT devices.
    bool opacityMicromapsEnabled = true;
    float rayTracedSunShadowDistance = 200.0f;
    float rayTracedSunShadowBias = 0.02f;
    int rayTracedSunShadowResolutionDivisor = 2;
    // Diffuse screen-space GI (ssgi_diffuse.h; experimental, default off).
    bool ssgiDiffuseEnabled = false;
    float ssgiDiffuseIntensity = 1.0f;
    float ssgiDiffuseMaxDistance = 5.0f;
    float ssgiDiffuseThickness = 0.3f;
    float ssgiDiffuseTemporalBlend = 0.9f;
    float ssgiDiffuseBlurSharpness = 10.0f;
    int ssgiDiffuseMaxIntersections = 64;
    bool ssgiDiffuseTaaEnabled = true;
    // SSR trace detail (the enable + intensity are the scene look).
    int ssrSteps = 32;
    int ssrRefineSteps = 4;
    float ssrMaxDistance = 50.0f;
    float ssrThickness = 0.3f;
    float ssrF0 = 0.04f;
    float ssrBlurSharpness = 10.0f;
    int ssrBlurMode = 0; // 0 = 2D bilateral, 1 = separable H+V
    // Cubemap IBL detail (enable + intensity are the scene look).
    float cubemapLodBias = 0.0f;
    uint32_t cubemapStreamBudget = 48;
    // Motion-blur / DOF detail (the enables are the scene look).
    int motionBlurSamples = 12;
    float motionBlurMaxRadius = 24.0f;
    float motionBlurStrength = 1.0f;
    bool motionBlurTileDilation = true;
    bool dofHqBokeh = false;
    float dofFocusDistance = 8.0f;
    float dofFocusRange = 2.0f;
    float dofMaxRadius = 12.0f;
    float dofBokehMaxRadius = 24.0f;
    float dofHighlightBoost = 1.5f;
    float dofHighlightThreshold = 1.0f;
    DdgiPolicy ddgiPolicy = DdgiPolicy::Default;
};

inline void ApplyGiPreset(RenderQualityConfig& q, const SettingsRegistry::Gi& g) {
    using Source = SettingsRegistry::GiSource;
    q.ddgiPolicy = DdgiPolicy::Default;
    auto mode = AmbientMode::All;
    switch (g.source) {
    case Source::Automatic:
        break;
    case Source::Hybrid:
        q.ddgiPolicy = DdgiPolicy::Hybrid;
        break;
    case Source::Pages:
        q.ddgiPolicy = DdgiPolicy::Pages;
        break;
    case Source::Live:
        mode = AmbientMode::Ddgi;
        break;
    case Source::Baked:
        mode = AmbientMode::Baked;
        break;
    case Source::Sky:
        mode = AmbientMode::SkyIbl;
        break;
    case Source::Off:
        mode = AmbientMode::Off;
        break;
    }
    q.giMode = int(mode);
    q.giIntensity = g.intensity;
    q.lightmapsEnabled = g.lightmaps;
    q.regProbesEnabled = g.probes;
    q.giVolumesEnabled = g.volumes;
}

inline void ApplyQualityPreset(RenderQualityConfig& q,
                               const SettingsRegistry& registry,
                               const std::string& name) {
    const auto& preset = registry.quality.at(name);
    ApplyGiPreset(q, registry.gi.at(preset.gi));
    const auto& shadows = registry.shadows.at(preset.shadows);
    q.cascadeResolution = shadows.resolution;
    q.cascadeMaxDistance = shadows.distance;
    q.contactShadowsEnabled = shadows.contacts;
    q.rayTracedSunShadowsEnabled = shadows.rayTracedSun;
    q.renderScale = registry.display.at(preset.display).scale;
    const auto& reflections = registry.reflections.at(preset.reflections);
    q.ssrSteps = reflections.steps;
    q.ssrRefineSteps = reflections.refine;
}

// GI permutation variants (matches SPEC_GI_VARIANT in common.hlsli):
// 0 = GI_NONE (sky IBL only), [1 = RESERVED — GI_OCTREE, deleted with
// the .sggi runtime; the shared specialization ABI keeps the ID],
// 2 = GI_REGULAR (regular grids), 3 = GI_VOLUMES (the GI_FULL rename:
// convex volumes over the sky base — the octree underneath is gone)
enum class GIVariant : uint32_t {
    None = 0,
    // (1 reserved: the retired octree)
    Regular = 2,
    Volumes = 3,
};

// ---------------------------------------------------------------------------
// Main-view debug visualization (F1..F6, F9/F10). Lit is the full PBR path;
// the rest replace the opaque leg's fragment shader with a flat debug FS so
// lighting/culling/LOD artifacts bisect out in one keypress. Meshlets/Lods
// reuse the flat meshDebugProgram (per-cluster / per-LOD colors, drawn
// direct BY DESIGN — culled content stays visible); the shading views (see
// DebugFs below) pair their FS with BOTH vertex paths — default.vert on the
// direct fallback leg, gfxfiltered.vert on the GPU-driven leg — so they draw
// exactly what Lit draws with the FS swapped.
// ---------------------------------------------------------------------------
enum class ViewMode : int {
    Lit = 0,          // F1: full PBR (default_lit)
    Unlit = 1,        // F2: baseColor + emissive, no lighting (default_unlit)
    Meshlets = 2,     // F3: per-cluster colors, bypasses GPU cull (meshdebug)
    Cascades = 3,     // F4: shadow cascade coverage (default_cascade_debug)
    Lods = 4,         // F5: LOD index by color (flat, direct draws)
    VertexColors = 5, // F6: vertex-color layer weights as false color (default_vertexcolor_debug)
    Uv0 = 6,          // F9: base UV (TEXCOORD0) checker + gradient (default_uv0_debug)
    Uv1 = 7, // combo/env only: lightmap atlas UV (uv2) checker + seam glow (default_uv1_debug)
    Pom = 8, // F11: parallax occlusion mapping (default_pom)
    SsrContribution = 9, // signed change to luminance in the real SSR compose
    SsrMask = 10,        // env/UI only: SSR receiver mask by material
                         // (default_ssrmask_debug) - green smooth dielectric,
                         // blue smooth metal, black matte (trace early-outs),
                         // dimmed Blend (never writes the G-buffer the trace
                         // reads). Mirrors the G-buffer writer + the trace's
                         // 0.94 matte gate exactly: what you see is what marches.
    Normals = 12,        // combo/env only (no free F-key: F7/F8 are taken - see
                         // keybindings.h): world-space geometric normals as
                         // false color (default_normals_debug, n*0.5+0.5 ->
                         // RGB). The interpolated vertex normal only - no
                         // normal-map perturbation (the POM view owns mapped
                         // normals).
    Cubemap = 11,        // F10 (reused from the lightmap-UV view, which is now
                         // combo/env-only): cubemap-only IBL - the frame's
                         // cubemapDebug pinned to 1 while active (raw probe
                         // radiance, no Fresnel/roughness weighting; the
                         // cubemaps panel's "Cubemap only (no Fresnel)" mode,
                         // see environment.hlsli). NOT a fragment swap: the view
                         // stays on the filtered lit path - only the env
                         // specular term changes.
    // ---- Diffuse SSGI debug views (combo/env only — no free F-key).
    // Unlike every other non-Lit view these KEEP the lit fragment path
    // AND the SSGI chain's inputs (FlatDebugViewActive excludes them:
    // the diffuse SSGI chain renders the visualization through its
    // compose shader's debugView push, so the view needs Main's real
    // lit exports + the thin G-buffer + the shared HZB + the AO chain
    // LIVE). The COMPOSITING post-fx gate (DebugVisualizationActive:
    // SSR/bloom/fog/motion-blur/DOF) still trips for them — those stack
    // over the readout, and the SSGI composite REPLACES the pixel with
    // the visualization (values are raw HDR — exposure holds its last
    // scene value under a debug view; the four HDR views carry a
    // diagnostic +EV gain — the Debug panel's SSGI debug slider /
    // TOURMALINE_SSGI_DEBUG_EV — for readable readouts, and background
    // pixels read black). The chain must
    // be present in the pass graph. Selecting a readout requests the
    // trace without changing the saved GI source or SSGI toggle. ----
    SsgiConfidence = 13,   // hit confidence (grayscale; the smooth
                           // screen-edge loss is the expected read)
    SsgiRaw = 14,          // raw trace radiance (pre-blur — noisy,
                           // recognizable incoming lighting)
    SsgiLayer = 15,        // the filtered GI layer the compose consumes
                           // (the temporal slot when TAA ran)
    SsgiBaseline = 16,     // the diffuse ambient baseline being replaced
                           // (the existing probe/sky diffuse)
    SsgiContribution = 17, // the SIGNED s*(ssgi - baseline) delta
                           // (positive brightens, negative darkens)
    // MAPPED world normals (combo/env only): the SHADING normal -
    // vertex normal + the material's normal-map perturbation, the lit
    // body's exact tangent-space math - as false color (n*0.5+0.5).
    // The geometric-only sibling is Normals above; the parallax-
    // displaced normal stays the POM view's readout.
    NormalsMapped = 18,
    // Motion vectors (combo/env only, the V key): direction -> hue,
    // magnitude -> intensity, the temporal jitter stripped (TRUE
    // motion). NOT a fragment swap - the tonemap's debug view renders
    // it and REPLACES the scene composite entirely (the old "overlay"
    // checkbox reclassified: a debug view owns the pixel, it does not
    // stack over the scene). Needs the motion-vector pass on.
    MotionVectors = 19,
    // Sun contact-shadow CONTRIBUTION view (combo/env only):
    // default_contact_debug - the contact march's visibility (R) against
    // the CSM/EVSM factor (G). YELLOW = sun-lit untouched; GREEN = the
    // contact march's contribution (an occluder the cascade missed);
    // RED = the march missed what the cascade caught (the
    // thin-occluder/resolution tuning signal); dim blue = NdotL <= 0
    // (the contact value inert); MAGENTA = the visibility not published
    // (the pass gated off). The contact pass is EXEMPT from its own
    // debug-view gate (ContactShadowsActive) so the readout samples the
    // real march output instead of re-tracing.
    ContactShadows = 20,
    // ---- PBR Material Validation Debugger (combo/env only — no free
    // F-key): six flat readouts over the EXACT material inputs the lit
    // path consumes (the shared evaluator, material_evaluation.hlsli).
    // PbrHealth is the main feature — the combined validation heatmap
    // (GREEN pass / YELLOW suspicious / RED invalid / MAGENTA NaN).
    // green means "passes the configured checks", NOT "physically
    // accurate" — no material classification. The flat-FS swap rides
    // the same direct/filtered legs as every shading debug view.
    PbrHealth = 21,    // default_pbr_debug PBR_MODE=0 (combined heatmap)
    PbrBaseColor = 22, // .base  — raw linear material color, no lighting
    PbrDiffuse = 23,   // .diffuse — baseColor*(1-metallic) diffuse input
    PbrRoughness = 24, // .rough — renderer-effective perceptual roughness
    PbrMetallic = 25,  // .metal — dielectric/metal/transition (blue mark)
    PbrF0 = 26,        // .f0 — normal-incidence specular reflectance
    // ---- NAIVE shading-model previews (combo/env only): development
    // test beds on the same scaffolding — deliberately naive first cuts
    // ("approximating translucency" SSS, Kajiya-Kay hair, Fresnel+
    // wave-normal water), sun+sky shaded like the POM view (real HDR,
    // fog), material inputs from the SAME shared evaluator. Not shipping
    // quality — the owner develops these further from here.
    SssPreview = 27,   // default_sss_debug (naive transmission SSS)
    HairPreview = 28,  // default_hair_debug (naive Kajiya-Kay)
    WaterPreview = 29, // default_water_debug (naive Fresnel + waves)
    // ---- CLIPPING views (combo/env only): IMAGE-LEVEL diagnostics in the
    // tonemap pass (tonemap.frag.hlsl's debugView 2..4 branch) — the final
    // mapped+graded image is inspected AFTER exposure/bloom/tonemap/LUT,
    // so unlike every view above they do NOT swap the shading path. Blue
    // flags display-luma at/below the shadow threshold (crushed shadows),
    // red at/above the highlight threshold (clipped highlights); the rest
    // of the image keeps its normal color. A NEAR-CLIPPING warning, not a
    // proof of irreversible loss (a legitimately black/white surface
    // flags the same). The scene post-fx chain stays LIVE under them (the
    // DebugVisualizationActive/ExposureMeteringActive exclusions) —
    // otherwise the view would inspect a different image than the player
    // sees.
    ClippingCombined = 30,   // blue shadows + red highlights in one view
    ClippingShadows = 31,    // blue shadows only (rest keeps the image)
    ClippingHighlights = 32, // red highlights only (rest keeps the image)
    // Inspect the probe field on the opaque prepass depth and normal,
    // including terrain and placements. Magenta means no probe coverage.
    DdgiIrradiance = 33,
    // Color-coded DDGI cascade coverage (combo/env only): fine = green,
    // coarse = blue, baked = red; the cross-fade blend edges mix the adjacent
    // colors. Needs the DDGI GI source active.
    DdgiCascades = 34,
    // Baked-page DDGI field only (combo/env only): the raw immutable far-cascade
    // irradiance E at each lit pixel (HDR, no albedo), same normalization as
    // DdgiIrradiance. A/B against the live field to see whether the baked pages
    // carry the same energy (sun + indirect) as the dynamic cascades.
    DdgiBakedIrradiance = 37,
    // "Baked only" LIT view (combo/env only): the normal lit shading, but the
    // dynamic DDGI field is suppressed so only the baked pages own the ambient.
    // A/B against full DDGI to judge exactly what the frozen far field adds.
    DdgiBakedOnly = 38,
    // Gray clay (combo/env only — no free F-key): a uniform neutral-gray
    // Lambert material (sun + sky, no textures/specular/emissive) so
    // geometry form and lighting read without albedo noise — the lookdev
    // "clay render" discipline. Flat-FS swap (default_clay), unfogged.
    Clay = 39,
    // GPU placement identity views (combo/env only): color the procedural
    // placement instances (terrain/baked vegetation) by their prototype/
    // species index (the ecotope canopy palette) or their per-instance
    // random id (stableLow). The regular scene renders Lit under these —
    // they are placement-only readouts (default.vert carries no placement
    // id), so they do NOT ride the shared DebugFs family; the placement
    // draw path selects its own FS via PlacementIdModeForView and the
    // scene-side gates treat them as Lit (IsPlacementIdView).
    Ecotopes = 40, // placement_ecotope_debug (prototype palette)
    RandomId = 41, // placement_randid_debug (stableLow hash)
    Depth = 42,    // logarithmic reverse-Z readout in the tonemap pass
    RayWorld = 43, // raster proxy inspector or explicit camera rays through the TLAS
    DdgiClay = 44, // probe irradiance on a neutral diffuse receiver
    SsgiClay = 45, // screen-space bounce on the same neutral receiver
    LightCost = 46,
    ForwardPlusTiles = 47,
};

// GPU Scene palette IDs shared by task/mesh and indexed raster.
[[nodiscard]] inline uint32_t ScenePaletteMode(ViewMode v, int meshletMode) {
    if (v == ViewMode::Lods)
        return 2u;
    if (v != ViewMode::Meshlets)
        return 0u;
    return meshletMode == 1 ? 3u : (meshletMode == 2 ? 4u : 1u);
}

// Read the depth receiver, including procedural and terrain draws which
// have their own surface shaders. Baked-only lit stays on the material path.
[[nodiscard]] inline bool IsDdgiFieldView(ViewMode v) {
    return v == ViewMode::DdgiIrradiance || v == ViewMode::DdgiCascades ||
           v == ViewMode::DdgiBakedIrradiance || v == ViewMode::DdgiClay;
}

// SSGI needs lit inputs, but suppresses composites over its readout.
[[nodiscard]] inline bool IsSsgiDiffuseDebugView(ViewMode v) {
    switch (v) {
    case ViewMode::SsgiClay:
    case ViewMode::SsgiConfidence:
    case ViewMode::SsgiRaw:
    case ViewMode::SsgiLayer:
    case ViewMode::SsgiBaseline:
    case ViewMode::SsgiContribution:
        return true;
    default:
        return false;
    }
}

// The clipping views (see the ViewMode block): image-level tonemap-pass
// diagnostics — the post-fx chain must stay live under them, so
// DebugVisualizationActive and ExposureMeteringActive both exclude them
// (the IsSsgiDiffuseDebugView precedent: these annotate the image, they
// do not replace it).
[[nodiscard]] inline bool IsClippingDebugView(ViewMode v) {
    return v == ViewMode::ClippingCombined || v == ViewMode::ClippingShadows ||
           v == ViewMode::ClippingHighlights;
}

// The tonemap pass's debugView push value for a view (0 = the normal
// composite, 5 reserved for linear capture in tonemap.frag.hlsl).
[[nodiscard]] inline bool IsForwardPlusView(ViewMode v) {
    return v == ViewMode::LightCost || v == ViewMode::ForwardPlusTiles;
}

[[nodiscard]] inline uint32_t TonemapDebugViewId(ViewMode v) {
    switch (v) {
    case ViewMode::LightCost:
        return 10u;
    case ViewMode::ForwardPlusTiles:
        return 11u;
    case ViewMode::MotionVectors:
        return 1u;
    case ViewMode::ClippingCombined:
        return 2u;
    case ViewMode::ClippingShadows:
        return 3u;
    case ViewMode::ClippingHighlights:
        return 4u;
    case ViewMode::Depth:
        return 6u;
    default:
        return 0u;
    }
}

// The compose shader's debugView push value for an Ssgi view (0 = the
// normal composite; see SsgiDiffuseComposePush::debugView).
[[nodiscard]] inline uint32_t SsgiDiffuseDebugViewId(ViewMode v) {
    switch (v) {
    case ViewMode::SsgiConfidence:
        return 1u;
    case ViewMode::SsgiRaw:
        return 2u;
    case ViewMode::SsgiLayer:
        return 3u;
    case ViewMode::SsgiBaseline:
        return 4u;
    case ViewMode::SsgiClay:
        return 6;
    case ViewMode::SsgiContribution:
        return 5u;
    default:
        return 0u;
    }
}

// The HDR-scale SSGI views (raw/layer/baseline/contribution) — the
// ones the diagnostic +EV gain applies to. Confidence is deliberately
// excluded: it is unitless and normalizes itself via 1/exposure, so a
// shared gain would distort its 0..1 read.
[[nodiscard]] inline bool IsSsgiHdrDebugView(ViewMode v) {
    return v == ViewMode::SsgiRaw || v == ViewMode::SsgiLayer || v == ViewMode::SsgiBaseline ||
           v == ViewMode::SsgiContribution;
}

// ---------------------------------------------------------------------------
// Flat shading views share a fragment module across direct, GPU Scene
// indexed, task/mesh and procedural draws. Each keeps its native vertex path
// exactly like Lit. SSR contribution and SSGI inspect their own compose passes.
// ---------------------------------------------------------------------------
enum class DebugFs : int {
    Unlit = 0,      // default_unlit (F2)
    Cascade,        // default_cascade_debug (F4)
    VertexColor,    // default_vertexcolor_debug (F6)
    Uv0,            // default_uv0_debug (F9)
    Uv1,            // default_uv1_debug (F10)
    Pom,            // default_pom (F11)
    SsrMask,        // default_ssrmask_debug
    Normals,        // default_normals_debug (combo/env only)
    NormalsMapped,  // default_normals_mapped_debug (combo/env only)
    ContactShadows, // default_contact_debug (combo/env only)
    // PBR Material Validation Debugger (default_pbr_debug + the five
    // PBR_MODE twins — see the ViewMode block above).
    PbrHealth,    // default_pbr_debug (base compile, PBR_MODE=0)
    PbrBaseColor, // default_pbr_debug.frag.hlsl.base.spv
    PbrDiffuse,   // default_pbr_debug.frag.hlsl.diffuse.spv
    PbrRoughness, // default_pbr_debug.frag.hlsl.rough.spv
    PbrMetallic,  // default_pbr_debug.frag.hlsl.metal.spv
    PbrF0,        // default_pbr_debug.frag.hlsl.f0.spv
    // Naive shading-model previews (same FS family, own modules).
    Sss,   // default_sss_debug
    Hair,  // default_hair_debug
    Water, // default_water_debug
    Clay,  // default_clay (gray clay Lambert)
    Count
};

// Maps a shading debug view onto its FS slot; nullopt for everything else
// (Lit, the flat meshDebug views, Cubemap, SsrContribution).
[[nodiscard]] inline std::optional<DebugFs> DebugFsForView(ViewMode v) {
    switch (v) {
    case ViewMode::DdgiClay:
    case ViewMode::DdgiCascades:
    case ViewMode::DdgiIrradiance:
    case ViewMode::DdgiBakedIrradiance:
    case ViewMode::Unlit:
        return DebugFs::Unlit;
    case ViewMode::Cascades:
        return DebugFs::Cascade;
    case ViewMode::VertexColors:
        return DebugFs::VertexColor;
    case ViewMode::Uv0:
        return DebugFs::Uv0;
    case ViewMode::Uv1:
        return DebugFs::Uv1;
    case ViewMode::Pom:
        return DebugFs::Pom;
    case ViewMode::SsrMask:
        return DebugFs::SsrMask;
    case ViewMode::Normals:
        return DebugFs::Normals;
    case ViewMode::NormalsMapped:
        return DebugFs::NormalsMapped;
    case ViewMode::ContactShadows:
        return DebugFs::ContactShadows;
    case ViewMode::PbrHealth:
        return DebugFs::PbrHealth;
    case ViewMode::PbrBaseColor:
        return DebugFs::PbrBaseColor;
    case ViewMode::PbrDiffuse:
        return DebugFs::PbrDiffuse;
    case ViewMode::PbrRoughness:
        return DebugFs::PbrRoughness;
    case ViewMode::PbrMetallic:
        return DebugFs::PbrMetallic;
    case ViewMode::PbrF0:
        return DebugFs::PbrF0;
    case ViewMode::SssPreview:
        return DebugFs::Sss;
    case ViewMode::HairPreview:
        return DebugFs::Hair;
    case ViewMode::WaterPreview:
        return DebugFs::Water;
    case ViewMode::Clay:
        return DebugFs::Clay;
    default:
        return std::nullopt;
    }
}

// The placement-only identity views (Ecotopes / RandomId): they swap ONLY
// the procedural placement draw FS and leave the regular scene Lit. The
// scene-side gates (ExposureMeteringActive / DebugVisualizationActive /
// gpuSceneRasterMode / sorted-blend / masked-depth replay) treat them as
// Lit via this predicate, while the placement draw path selects its own
// program via PlacementIdModeForView.
[[nodiscard]] inline bool IsPlacementIdView(ViewMode v) {
    return v == ViewMode::Ecotopes || v == ViewMode::RandomId;
}

// Only tonemap diagnostics leave the metered HDR image untouched. The
// logarithmic depth readout (ViewMode::Depth) is a tonemap diagnostic too,
// so it stays meterable like motion vectors and the clipping views.
[[nodiscard]] inline bool CanMeterView(ViewMode v) {
    return v == ViewMode::Lit || IsClippingDebugView(v) || v == ViewMode::MotionVectors ||
           v == ViewMode::Depth;
}

// Placement IDs preserve scene shading but put false colors into HDR.
[[nodiscard]] inline bool UsesLitScene(ViewMode v) {
    return CanMeterView(v) || IsForwardPlusView(v) || IsPlacementIdView(v) ||
           v == ViewMode::SsrContribution;
}

// Real radiance uses the camera exposure, held while the meter is paused.
// Unitless palettes use a reproducible reference and inverse gain.
[[nodiscard]] inline bool UsesSceneExposure(ViewMode v) {
    return UsesLitScene(v) || v == ViewMode::DdgiClay || v == ViewMode::SsgiClay ||
           IsSsgiHdrDebugView(v) || v == ViewMode::Cubemap || v == ViewMode::Pom ||
           v == ViewMode::Clay || v == ViewMode::SssPreview || v == ViewMode::HairPreview ||
           v == ViewMode::WaterPreview || v == ViewMode::DdgiBakedOnly;
}

// Maps a placement-only identity view onto its placement draw-FS selector.
enum class PlacementIdMode : int { Ecotope = 0, RandomId = 1 };
[[nodiscard]] inline std::optional<PlacementIdMode> PlacementIdModeForView(ViewMode v) {
    switch (v) {
    case ViewMode::Ecotopes:
        return PlacementIdMode::Ecotope;
    case ViewMode::RandomId:
        return PlacementIdMode::RandomId;
    default:
        return std::nullopt;
    }
}

#if defined(DS_DEBUG_VIZ)
// ---------------------------------------------------------------------------
// Deferred-shadow debug visualizers (paper sections 5.3/5.4; debug builds
// only — DS_DEBUG_VIZ, see app/CMakeLists.txt + CompileShaders.cmake).
// Rendered in default_lit.frag.hlsl, blended over the lit image or
// replacing it. Numeric values must match the DS_VIZ_* defines in
// engine/shaders/deferredshadow.hlsli.
// ---------------------------------------------------------------------------
enum class DsDebugViz : int {
    Off = 0,           // visualizer off (lit image untouched)
    CountApprox = 1,   // 5.4a: phase-2 approximated lights per Shadow Tile
    CountAccurate = 2, // 5.4b: phase-3 early-list size per Shadow Tile
    CountFinal = 3,    // phase-4 final-list size per Shadow Tile
    CountDiff = 4,     // 5.4c: approx - accurate (where phase 2 is weakest)
    CullStep = 5,      // 5.3a: last culling step passed by the selected light
    LightList = 6,     // 5.3b: which light list holds the selected light
    LightVis = 7,      // selected light per-pixel visibility byte
};

// A debug host can consume this flight's real lists. The callback never
// owns the renderer or DS resources. Release runs before graph teardown.
struct DsTileObserver {
    virtual ~DsTileObserver() = default;
    virtual void record(smvk::ResourceManager&,
                        smvk::RenderGraph&,
                        const smvk::DeferredShadows&,
                        uint32_t flight,
                        uint32_t sortedLight,
                        const glm::mat4& unjittered,
                        smvk::Extent2D render,
                        smvk::Extent2D output,
                        smvk::LogicalImageViewHandle target,
                        ProceduralPaths paths) = 0;
    virtual void release(smvk::RenderGraph&) = 0;
};
#endif

// Resolved scene lights (KHR_lights_punctual via the pak/glTF import,
// snapshotted from the live world at load/edit time — NOT cooker output,
// despite the old name). A resolved directional overwrites a sceneless
// env's default sun values at bind time and is otherwise env-owned
// (single source; nothing retained here). Points/spots upload directly as the Forward+ set
// (static, no orbit/bob). Empty on scenes without authored
// lights (e.g. Sponza) — the Forward+ set is then empty and only the
// sun/ambient terms light the frame.
struct ResolvedSceneLights {
    // World-space static lights, spots FIRST (per-tile lists keep only
    // the first FP_MAX_PER_TILE passing lights — cone lights must not
    // compete with the point crowd for those slots).
    // No sun flag: the scene env ALWAYS carries sun values (tour::SceneEnv
    // defaults) and a resolved directional overwrites them at bind time —
    // there is no authored-vs-default sun state to retain. The election
    // lives in RefreshSceneLights locals and dies on return.
    std::vector<smvk::ForwardPlusLight> forwardPlusLights;
    std::vector<gi::DdgiEmitter> bounceLights;
    bool bounceOverflow = false;
    uint32_t directionalMask = 0xffffffffu;
    void clear() {
        directionalMask = 0xffffffffu;
        forwardPlusLights.clear();
        bounceLights.clear();
        bounceOverflow = false;
    }
    bool hasLights() const {
        return !forwardPlusLights.empty();
    }
};

// ---------------------------------------------------------------------------
// GPU particle demo (see smvk::Particles + particles_emit/sim/draw shaders).
// The CPU only owns the emitter PARAMETER rows below: spawn scheduling
// (rate carry), simulation and drawing all run on the GPU. Rows re-upload
// every frame (ring slice like the decal splats), so these sliders retouch
// live emitters immediately; the GPU keeps its own fractional-rate carry
// in a separate buffer the uploads never touch.
// ---------------------------------------------------------------------------
struct ParticleDemo {
    bool enabled = true;
    // Global sim gravity (m/s^2; per-emitter gravityScale multiplies it).
    float gravityY = -9.81f;
    // Live emitter parameters (capped at PARTICLE_MAX_EMITTERS on upload).
    std::vector<smvk::ParticleEmitterGpu> emitters;
    int selected = 0; // UI combo index into `emitters`
    // Steady-state alive estimate for the UI readout: sum(rate * avg life).
    float SteadyStateCount() const {
        double n = 0.0;
        for (const auto& e : emitters)
            n += (double)e.life.z * (double)(e.life.x + e.life.y) * 0.5;
        return (float)n;
    }
};

// Deferred-shadow visualizer parameters (paper 5.3/5.4).
// Standalone 32-byte payload, uploaded into a tiny per-flight ring and
// reached through FrameUniforms::dsVizParams — deliberately NOT inlined
// in FrameUniforms: viz-gated #ifdefs inside GPU-pushed structs once made
// the CPU/GPU layout config-dependent (per-flight stride bugs). This
// struct is UNCONDITIONAL on both sides (C++/HLSL mirror in
// engine/shaders/deferredshadow.hlsli); only its FILL (UpdateFrameUniforms)
// and READ (default_lit viz overlay) are DS_DEBUG_VIZ-gated.
struct DsVizParams {
    uint64_t tileMasks = 0;      // phase-1 CPU TileGroup masks (viz)
    uint64_t tileGroupMasks = 0; // phase-2 GPU TileGroup masks (viz)
    uint32_t mode = 0;           // tour::DsDebugViz (0 = off)
    uint32_t light = 0;          // selected light (sorted index)
    uint32_t flags = 0;          // bit0 = blend over lit
    uint32_t countCeil = 32;     // count-heat ceiling (lights)
};
static_assert(sizeof(DsVizParams) == 32, "DsVizParams must stay 32 bytes (HLSL mirror)");

// FrameUniforms::flags bits (unconditional on both sides; HLSL mirror:
// DS_FLAG_VIZ in common.hlsli). Lets the shader skip payload dereferences
// for off-by-default features without changing the struct layout.
static constexpr uint64_t kFrameFlagDsViz = 1ull << 0; // DS viz overlay active this view
// JHFAA-style shading-normal validity correction active this view
// (shading_normal_fix.hlsli; TOURMALINE_NORMAL_FIX pin — experimental,
// default off while under evaluation, see docs/jhfaa_normal_fix.md).
static constexpr uint64_t kFrameFlagNormalFix = 1ull << 1;
// Violation-overlay debug view (TOURMALINE_NORMAL_FIX_DEBUG=1): flat
// red/orange palette from the UN-corrected normal test — independent of
// the correction bit so the disease (off) and the residue (on) can be
// viewed apart.
static constexpr uint64_t kFrameFlagNormalFixDebug = 1ull << 2;
// Fixed-envVis diagnostic (TOURMALINE_GI_FIXED_ENVVIS=1): force
// SpecularOcclusionFromGI to 1. Runtime flag bit (not a spec constant);
// the spec-constant form was non-deterministic (see common.hlsli).
static constexpr uint64_t kFrameFlagGiFixedEnvVis = 1ull << 3;

// ---- GI volume layer table contract (docs/gi_volume_perf_investigation.md
// §1.1): the per-volume layer slot table carries 10 slots per volume (9
// BC6H per-lobe layers + an invalid tail, or 7 legacy RGBA16F + tail), so
// kGiVolumeMaxVolumes volumes need 80 slots per set. The legacy
// giVolumeLayers/giVolumeLayersB [56] FrameUniforms fields could only hold
// 56 — the sixth volume's tail wrote past them into the fields that
// follow. CPU pack and HLSL lookup (sg_gi_volume.hlsli reads
// giVolumeLayerTable[vol * kGiVolumeLayerStride + layer]) share these
// constants; the pack helpers are deterministic and headless-testable.
inline constexpr uint32_t kGiVolumeLayerStride = 10; // slots per volume (9 BC6H / 7 legacy + tail)
inline constexpr uint32_t kGiVolumeMaxVolumes = 8;   // matches SG_GI_VOLUME_MAX (common.hlsli)
inline constexpr uint32_t kGiVolumeLayerSlots =      // per-set capacity: 8 x 10
    kGiVolumeLayerStride * kGiVolumeMaxVolumes;      // = 80 (the legacy [56] arrays' missing 24)
inline constexpr uint32_t kGiVolumeLayerInvalid = UINT32_MAX; // never a bindless texture index

// Packs one volume's layer slots at its 10-slot block: valid layers first,
// the tail invalid, so no stale descriptor can survive a format change or
// a disabled set. Clamped to the stride (defensive: a future 10+-layer
// format must grow the table, not silently truncate... it still truncates
// here LOUDLY via the static stride contract — extend kGiVolumeLayerStride).
inline void PackGiVolumeLayerSlots(uint32_t (&table)[kGiVolumeLayerSlots],
                                   uint32_t volume,
                                   const uint32_t* layerSlots,
                                   uint32_t layerCount) {
    const uint32_t base = volume * kGiVolumeLayerStride;
    const uint32_t n = std::min(layerCount, kGiVolumeLayerStride);
    for (uint32_t t = 0; t < n; ++t)
        table[base + t] = layerSlots[t];
    for (uint32_t t = n; t < kGiVolumeLayerStride; ++t)
        table[base + t] = kGiVolumeLayerInvalid;
}

// The shader's indexing form, shared with the CPU side so tests can pin
// the exact slot a shader read will resolve to (including the last legal
// index, 79 = volume 7, layer 9).
[[nodiscard]] inline constexpr uint32_t GiVolumeLayerSlotIndex(uint32_t volume, uint32_t layer) {
    return volume * kGiVolumeLayerStride + layer;
}

struct FrameUniforms {
    glm::mat4 view;
    glm::mat4 proj;
    glm::mat4 viewProj;

    glm::mat4 invView;
    glm::mat4 invProj;
    glm::mat4 invViewProj;
    glm::mat4 prevViewProj; // last frame's proj*view (post Y-flip) – motion vectors

    glm::vec3 cameraPos;
    float time;

    glm::vec2 viewportSize;
    glm::vec2 invViewportSize;

    float nearPlane;
    float farPlane;
    float exposure;
    // AO (DORMANT since the SSGI rework): the lighting pass no longer
    // samples AO — Main exports the AO-sensitive lighting through the
    // aoTerm MRT target and the SSGI compose pass applies it (see ssgi.h
    // + ssao_compose.frag.hlsl). The FIELDS stay: FrameUniforms offsets
    // are asserted vs the HLSL mirror — removing them would shift every
    // later field. Always UINT32_MAX / 0 ("no AO here") for any future
    // reader.
    // Must match HLSL FrameUniforms in common.hlsli — offsets asserted below.
    uint32_t aoTextureIndex = UINT32_MAX; // dormant (was: full-res composed AO bindless)
    float aoIntensity = 0.0f;             // dormant (was: ambient composite strength)
    // Three scalar lanes in the old padding keep env aligned at 512.
    float terrainShadowReach = 4096.f;
    float terrainShadowViewDistance = 0.f;
    float terrainScatterRadius = smvk::terrain::TerrainDesc{}.scatterRadius;
    // Configurable skydome IBL + fog (matches HLSL FrameUniforms.env).
    smvk::EnvironmentFrameData env;

    // Reflection cubemap for specular IBL (bindless TextureCube index).
    // NOTE: this 16-byte block must stay exactly 16 bytes (offsets
    // asserted below): index + sampler + intensity + debug. Growing it
    // shifts probes/DS/GI/evsm and corrupts shadow reads on the GPU.
    uint32_t cubemapIndex = UINT32_MAX; // 640 global fallback cubemap
    uint32_t cubemapSampler = 0;        // 644 clamp sampler for TextureCube
    float cubemapIntensity = 1.0f;      // 648 specular IBL scale (UI)
    uint32_t cubemapDebug = 0;          // 652 0 off, 1 cubemap-only, 2 probe weight
    // Reflection probes for local specular IBL ride the Forward+ light
    // buffer as type-2 entries (see smvk::kForwardPlusProbe) — no probe
    // storage buffer, no parallel tile lists. probeEntries is the tail
    // length: the shader's index bound is fpLightCount + probeEntries
    // (lights [0,L), probes [L,L+P) — a lights-only bound skips probes).
    float cubemapLodBias = 0.0f; // 656 added to roughness LOD (UI)
    uint32_t probeTileFresh = 0; // 660 1 = tile cull filed probe entries
    uint32_t probeEntries = 0;   // 664 type-2 tail length
    float snowLine = 0.f;        // 668 alpine ecotope, 0 disables snow
    // ---- Deferred shadows (tiled/zBin pipeline, see
    // smvk::DeferredShadows + deferredshadow*.hlsli). Raw BDAs: the HLSL
    // side declares matching vk::BufferPointer fields. dsEnabled flips the
    // default_lit consumer between the deferred lists and the inline
    // forward+ shadow path (A/B). ----
    uint64_t dsTileState = 0;  // 672 per-tile {slot, count, approx, early}
    uint64_t dsLightList = 0;  // 680 final packed entries
    uint64_t dsVisibility = 0; // 688 64B visibility slots
    uint32_t dsTileCountX = 0; // 696 8px shadow tiles per row
    uint32_t dsEnabled = 0;    // 700 1 = shade from the deferred lists
    // ---- SG-GI baked probe volume (see smvk::gi + sggi.hlsli). Static
    // buffers created + uploaded once at scene load; giEnabled flips the
    // default_lit ambient between the probe field and the analytic sky
    // IBL (A/B). giDebug = F8 flat irradiance view. ----
    uint64_t giProbes = 0;    // 704 SgProbeGpu array (96 B each)
    uint64_t giGrid = 0;      // 712 SgGiGrid level descriptors
    uint64_t giCells = 0;     // 720 uint2 (start, count) per cell
    uint64_t giIndices = 0;   // 728 u32 probe index list
    uint32_t giEnabled = 0;   // 736 1 = probes replace sky ambient
    float giIntensity = 1.0f; // 740 ambient scale
    uint32_t giDebug = 0;     // 744 F8 irradiance debug view
    // EVSM shadow mode (offset 748, was padding): 0 = PCF depth atlases,
    // 1 = prefiltered EVSM moments (blurred RG32F, 1-frame lag). The
    // shadow_map_index / spotShadowMapIndex fields then address the
    // blurred EVSM atlas instead of the depth atlas. Same offset/size as
    // HLSL FrameUniforms::evsmMode — see the static_asserts below.
    uint32_t evsmMode = 1; // 748
    // ---- Forward+ decals (tiled projected splats, see
    // smvk::ForwardPlusDecal + forwardplus.cs.hlsl). decals points at
    // this frame's flight slice of the decal ring; the tile lists are the
    // ForwardPlus builder's decal buffers (same tiling as the light
    // lists; the tile-cull dispatch refreshes them every frame it runs,
    // storing 0 with no decals). decalCount > 0 only when the cull
    // dispatch runs this frame, so the shader never reads stale lists —
    // and the tile pointers stay valid whenever the cull can run. ----
    uint64_t decals = 0;           // 752 per-frame decal ring slice
    uint64_t decalTileCounts = 0;  // 760 builder decal list counts
    uint64_t decalTileIndices = 0; // 768 builder decal list indices
    uint32_t decalCount = 0;       // 776 live decals this frame
    uint32_t decalMaxPerTile = 0;  // 780 list stride (matches allocation)
    // (Historical slot of the SG 2D lightmap fields: restored at the
    // APPEND-ONLY tail instead, so every offset below stayed put.)
    // ---- SG regular OBBs (dynamic geometry, Engine/GI/lightmap.h): the
    // per-object OBB array lives in a uniform buffer. regCount is the
    // active OBB count; the shader's loop bound is min(regCount, MAX_REG).
    // regEnabled flips the default_lit ambient between the OBB field and
    // the lightmap branch (which itself may be off). ----
    // Offsets below are post-lightmap deprecation; the old atlas fields
    // are not part of this reflected layout.
    uint64_t regObbs = 0;        // 784 SgRegularObbGpu array (56 B each)
    uint32_t regLayers[56] = {}; // 792 8 volumes x 7 layer slots
    uint32_t regCount = 0;       // 1016 active OBB count
    uint32_t regEnabled = 0;     // 1020 1 = OBB branch active
    // Four scalar lanes replace regPad without moving giVolumes at 1040.
    float terrainLocalShadowDistance = 112.f;
    float terrainGlintDistance = 240.f;
    float terrainRidgeDistance = 600.f;
    float terrainGroveDistance = 2150.f;
    // ---- Convolution volumes (dynamic geometry, Engine/GI/lightmap.h):
    // giVolumes points at one GiVolumesBuffer BDA (8 volume headers +
    // the shared packed plane pool, sg_lightmap_types.hlsli). giVolumeCount
    // is the active volume count; giVolumesEnabled toggles the branch.
    // Static/dynamic separation: draws carrying giVolumeCount > 0 sample the
    // volumes; static draws skip. ----
    uint64_t giVolumes = 0;           // 1040 GiVolumesBuffer (headers + plane pool)
    uint32_t giVolumeLayers[56] = {}; // 1048 8 volumes x 7 layer slots
    uint32_t giVolumeCount = 0;       // 1272 active volume count
    uint32_t giVolumesEnabled = 0;    // 1276 1 = volume branch active
    // Convex-volume tile masks (the cull's per-tile bitmask, see
    // forwardplus.cs.hlsl): address + tile grid publish together under
    // the decal tile-list freshness contract; zeros together mean "no
    // tile cull refreshed the masks this view/frame" — the shader then
    // walks every volume (per-volume AABB reject keeps it correct).
    uint64_t giVolumeTileMasks = 0;  // 1280 per-tile volume bitmask buffer
    uint32_t giVolumeTileCountX = 0; // 1288 mask tile grid width (0 = no mask)
    uint32_t giVolumeTileSize = 0;   // 1292 mask tile size (16; fp tiling)
    // ---- FramePSHot slab BDA (the FS-only hot struct, see FramePSHot
    // below): the pixel shader reaches the hot slab through FrameUniforms
    // (`FramePSHot hot = frame.frameHot.Get()`) instead of a pc member —
    // a pc member shifted every sub-192 pc field and broke the HLSL
    // mirror structs (the 10/1 device-loss crash; see
    // Engine/Renderer/Renderer.h layout invariant). Filled per frame in
    // UpdateFrameUniforms. ----
    uint64_t frameHot = 0; // 1296 this view's FramePSHot slab
    // ---- Deferred-shadow visualizer params (paper 5.3/5.4): BDA of this
    // view's DsVizParams slice — the standalone 32 B payload (per-flight
    // ring + one zero slice shared by secondary views, see
    // UpdateFrameUniforms). Deliberately a BDA, not inlined fields:
    // viz-gated #ifdefs inside this struct once made the CPU/GPU layout
    // config-dependent. This field is UNCONDITIONAL (same offset/size in
    // every build); only its fill and read are DS_DEBUG_VIZ-gated. ----
    uint64_t dsVizParams = 0; // 1304 this view's DsVizParams slice
    // ---- Per-frame feature flags (bitmask; upper bits reserved). Lets
    // shaders skip off-by-default payloads (like dsVizParams above)
    // without a BDA chase. Unconditional like every other field. ----
    uint64_t flags = 0; // 1312 kFrameFlag* bits
    // ---- Dense octree resample (the BC6H Texture3D runtime path — see
    // m_giLevelTextures): per level 9 SG-lobe RGB layers (BC6H 3D) + 1
    // weight layer (R16F 3D) in the shared volumeTextures bindless
    // array; UINT32_MAX = absent level (beyond the baked levelCount).
    // The diffuse sampler trilinear-filters these instead of walking
    // probe lists per pixel (the probes never move). NOTE: uint32
    // arrays align to 4 (not 16) on both sides — this member sits at
    // 1320, matching the HLSL mirror exactly (see the asserts below).
    uint32_t giLevelLayers[80] = {}; // 1320 8 levels x (9 amp + 1 weight)
    // ---- Convex-volume isotropic-mean textures (the volumetric fog's
    // one-fetch-per-volume payload — PackGpuMeanLayer +
    // SgCvSampleVolumeMean, blended by SgCvRayComposite): 8 bindless
    // slots, UINT32_MAX = none. Deliberate
    // APPEND-ONLY tail (after giLevelLayers): every pinned offset above
    // stays put when this grows. ----
    uint32_t giVolumeMeanLayers[8] = {}; // 1640 8 volumes x 1 mean texture slot
    // ---- World env tiles (Engine/WorldPartition/WorldEnvTiles.h — the
    // runtime rework of the old OBB-volume zone system): the zone tables
    // BAKE onto the 64 m world-tile grid (a dirty-hash rebuild, not a
    // per-frame pack) and the shaders resolve a zone by TILE ADDRESS, not
    // per-pixel OBB intersection. envZones is the RAW BDA of the
    // EnvTileRecord array (records[0] = the base/default look — the old
    // zone-zero), envZoneCount = live records (0 = every consumer takes
    // the plain env path), envZoneFlags bit0 = tiles live, bit1 = ANY
    // local record authors volumetric fog (a positive absolute
    // volumetricDensity — the volumetric pass's zone-density gate leg;
    // packed from WorldEnvTiles::HasLocalFog, the SAME scan the
    // CPU volOn gates read). The old
    // reserved block is re-split IN PLACE into the tile-grid header +
    // a shorter reserved — every pinned offset below stays put
    // (lmLayers@1888, probe@1952, worldFields@1976).
    // APPEND-ONLY tail (after giVolumeMeanLayers): every pinned offset
    // above stays put when this grows. ----
    uint64_t envZones = 0;          // 1672 EnvTileRecord array BDA (raw)
    uint32_t envZoneCount = 0;      // 1680 live records (incl. base)
    uint32_t envZoneFlags = 0;      // 1684 bit0 tiles, bit1 fog, bit2 complete finite fog list
    float envTileMinX = 0.0f;       // 1688 tile-grid min corner X (m)
    float envTileMinZ = 0.0f;       // 1692 min corner Z
    uint32_t envTileDimX = 0;       // 1696 tiles per axis (64 m each)
    uint32_t envTileDimZ = 0;       // 1700
    uint64_t envTileCells = 0;      // 1704 the EnvTileCell grid BDA (raw)
    uint64_t envTileShapes = 0;     // 1712 exact OBBs BDA
    uint64_t envTileIndices = 0;    // 1720 candidate ids BDA
    uint64_t envTilePageTable = 0;  // 1728 root-page -> physical slot BDA
    uint64_t envTileFarIndices = 0; // 1736 far candidate shortlist
    uint32_t envTileFarCount = 0;   // 1744
    uint32_t envTileReserved[3]{};  // 1748, retain alignment at 1760
    glm::vec4 atmosphere{1.f, 1.f, .76f, .002f}; // Rayleigh, Mie, g, observer km
    glm::vec4 airScale{1.f, 1.f, 8.f, 1.2f};     // path and vertical m/unit, scale heights km
    worldchannels::WorldPalette worldPalette{};  // 1792..1856
    std::array<uint32_t, 8> canopyPalette{};     // 1856..1888
    // ---- SG 2D lightmaps (STATIC geometry, Engine/GI/lightmap.h):
    // atlas layers ride the bindless texture slots. lmLayerKind selects
    // the layout: 0 = the classic 9 RGBA16F stream layers, 1 = BC6H
    // one-texture-per-lobe (12 slots, texture l = lobe l; slots past
    // the scene's lobe count stay UINT32_MAX). APPEND-ONLY tail (after
    // envZoneReserved): every pinned offset above stays put. ----
    uint32_t lmLayers[12] = {};       // 1888 atlas bindless slots
    uint32_t lmEnabled = 0;           // 1936 1 = lightmap branch active
    uint32_t lmLayerKind = 0;         // 1940 0 = RGBA16F stream, 1 = BC6H
    float terrainReliefScale = 1.f;   // 1944
    float terrainParallaxScale = 1.f; // 1948
    // ---- GPU probe pre-mix (the Remember Me
    // architecture, GPU-only selection). probePremixIndex = the BLENDED
    // cubemap's bindless index (UINT32_MAX = off: the per-pixel walk owns
    // the specular env unchanged). probePremixMips = the blended chain's
    // mip count (the roughness LOD clamp). probePremixSel = the weights
    // pass's selection buffer BDA - the material's single-fetch branch
    // reads the DOMINANT probe's packed depth-fitted parallax box
    // (boxMinus/boxPlus plane distances, the same packing the lit walk
    // reads off the light tail) straight from it: no CPU readback, no
    // staging, no classification anywhere. The selection is GPU-owned
    // (written by the weights pass each frame it runs). APPEND-ONLY tail
    // (after terrainParallaxScale): every pinned offset above stays put when this
    // grows. ----
    uint32_t probePremixIndex = UINT32_MAX; // 1952 blended cubemap (off = max)
    uint32_t probePremixMips = 0;           // 1956 blended chain mip count
    uint64_t probePremixSel = 0;            // 1960 selection BDA (weights pass output)
    int32_t cubemapNightIndex = -1;         // 1968 global fallback
    float cubemapNightWeight = 0;           // 1972
    // ---- World voxel fields (Engine/WorldFields, the atlas-backed
    // virtual world volume system; sampler in world_field.hlsli, layout
    // contract in Engine/WorldFields/WorldFieldGpu.h). worldFields = the
    // BDA of the field/page-table storage buffer (0 = subsystem off —
    // SampleWorldField returns zeros); the buffer + BDA are stable for
    // the system's lifetime, the CONTENT re-publishes on residency moves.
    // worldFieldCount = live fields (ids are registration order, fog
    // first). APPEND-ONLY tail: every pinned offset above stays put. ----
    uint64_t worldFields = 0;      // 1976 field/page-table BDA (0 = off)
    uint32_t worldFieldCount = 0;  // 1984 live GPU fields
    uint32_t surfaceDebugView = 0; // 1988 low byte ViewMode, next byte F3 ScenePaletteMode
    // ---- GI-volume VISIBILITY layers (the through-wall rejection —
    // SgGiVolumeSample in sg_gi_volume.hlsli): 2 RGBA8_UNORM 3D
    // textures per volume (visA = +x,-x,+y,-y obstacle distances; visB
    // = +z,-z, the forward-cell clean flag, spare — unorm8 over [0,15]
    // spacing units). UINT32_MAX = absent (the pre-visibility behavior:
    // the plain hardware trilerp). APPEND-ONLY tail (after
    // surfaceDebugView): every pinned offset above stays put. ----
    uint32_t giVolumeVisLayers[16] = {}; // 1992 8 volumes x 2 vis slots
    // ---- The coarse VOLUMETRIC shadow atlas (the fog god-ray pass - the
    // dedicated half-res D32 image, see the fog sun-shadow block +
    // cascadedshadowmap.h's FogTileUvRect).
    // APPEND-ONLY tail (after giVolumeVisLayers): lightVP = the
    // sun-oriented ortho over the camera fog frustum + the upstream
    // caster bounds; rect = the atlas's normalized rect (the identity
    // (0,0,1,1) over its OWN dedicated image - kept as a rect so the
    // mapping stays source-agnostic); bias = the NDC depth bias;
    // enabled = 0 when the atlas is absent/disabled/no marked casters
    // (the sun leg falls back to the CSM tap or fully lit).
    // The terrain lookup occupies the eight-byte gap before the matrix.
    // Zero disables canopy lighting. Never retain this address across flights.
    uint64_t canopyGround = 0;     // 2056
    glm::mat4 fogShadowVP{};       // 2064
    glm::vec4 fogShadowRect{};     // 2128
    float fogShadowBias = 0.0f;    // 2144
    uint32_t fogShadowEnabled = 0; // 2148
    // ---- Sun contact shadows (Engine/Rendergraph/contact_shadow.h,
    // the pre-Main depth raymarch): the visibility texture's bindless
    // index, sampled by the lit body's sun block
    // (default_lit_body.hlsli, min'd with the CSM/EVSM factor).
    // UINT32_MAX = the pass didn't run this frame (the publish gate
    // mirrors the emission gate exactly - the probe-premix lesson: the
    // two disagreeing means Main samples a stale/unwritten texture).
    // APPEND-ONLY into the old 8-byte tail pad: fields end at 2156, the
    // remaining 4 bytes pad to the UNCHANGED 2160 total - zero size
    // churn, no later offset moves, HLSL mirror at the same offset. ----
    uint32_t contactShadowIndex = UINT32_MAX; // 2152 (bindless visibility)
    // ---- GI BLEND (docs/content_as_code.md - the caller-controlled
    // second GI set): when giBlendEnabled, the frame carries a SECOND
    // resident GI-volume set (the B tables below) and the shaders
    // evaluate BOTH sets independently, then interpolate the resulting
    // lighting by giBlendAlpha (0 = fully the A set, 1 = fully the B
    // set; AssetManager::SetGIBlend clamps). The A tables are the
    // giVolume* members above; both sets keep their OWN grids,
    // layouts, vis + mean textures - no re-upload per frame, only the
    // scalar alpha changes. APPEND-ONLY tail after 2160: every pinned
    // offset above stays put; the HLSL mirror (common.hlsli) carries
    // the same members at the same offsets. ----
    uint64_t giVolumesB = 0;              // 2160 the B set's descriptor pack
    uint32_t giVolumeCountB = 0;          // 2168 B set volume count
    uint32_t giBlendEnabled = 0;          // 2172 1 = blend the B set in
    float giBlendAlpha = 0.0f;            // 2176 0 = A, 1 = B (clamped)
    uint32_t giVolumeLayersB[56] = {};    // 2180 B set 8 volumes x 7 slots
    uint32_t giVolumeMeanLayersB[8] = {}; // 2404 B mean slots
    uint32_t giVolumeVisLayersB[16] = {}; // 2436 B vis slots
    // ---- GI VOLUME LAYER TABLE (§1.1, docs/gi_volume_perf_investigation.md;
    // APPEND-ONLY tail so every pinned offset above stays put). The [56]
    // giVolumeLayers/giVolumeLayersB fields above are RESERVED — never
    // written or read again: the population packs 10 slots per volume, 8
    // volumes need 80, and the old arrays let the SIXTH volume's tail
    // overwrite the fields that follow them. The replacement tables carry
    // the full kGiVolumeLayerSlots capacity; unused slots stay
    // kGiVolumeLayerInvalid so no stale descriptor survives. ----
    uint32_t giVolumeLayerTable[kGiVolumeLayerSlots] = {};  // 2500 A set 8 volumes x 10 slots
    uint32_t giVolumeLayerTableB[kGiVolumeLayerSlots] = {}; // 2820 B set
    // ---- GI-volume weighted-path telemetry (TOURMALINE_GI_STATS=1):
    // a 64-byte debug histogram the lit shader accumulates with
    // InterlockedAdd when giVolumeStatsEnabled is set. See the HLSL
    // GiVolumeStatsBuffer (common.hlsli) for the layout. The 64-bit BDA
    // 8-aligns to 3144 (the uint tables end at 3140).
    uint64_t giVolumeStats = 0;        // 3144 histogram BDA (0 = disabled)
    uint32_t giVolumeStatsEnabled = 0; // 3152 1 = accumulate + report
    // ---- Octahedral diffuse-irradiance atlas (the Overwatch-style compact
    // directional representation): per-volume 2D atlas slots in textures[]
    // + the packed tile grid (atlasCols | atlasRows << 16). UINT32_MAX slot
    // = absent (the shader falls back to the SG path).
    uint32_t giVolumeOctaLayers[8] = {}; // 3156 atlas slots (textures[])
    uint32_t giVolumeOctaDims[8] = {};   // 3188 packed cols | rows << 16
    // Compact rough-specular atlas (PackGpuOctahedralSpecular): same slot +
    // packed-dims shape as the diffuse octahedral atlas, 4 roughness slices
    // stacked vertically. UINT32_MAX slot = absent (SG specular crossover).
    uint32_t giVolumeSpecLayers[32] = {}; // 3220 atlas slots (4 rough layers x 8 vols)
    uint32_t giVolumeSpecDims[8] = {};    // 3348 packed cols | rows << 16
    // Debug-only probe-classification volume (the W_dilated view,
    // docs/gi_volume_roof_lattice.md): per-volume R8 3D texture slots in
    // volumeTextures[] carrying the bake's 3-way provenance (0 traced /
    // 127 dilated / 255 unfilled). UINT32_MAX = absent (mode 7 reads 0).
    uint32_t giVolumeClassSlots[8] = {}; // 3380 8 volumes x 1 R8 class slot
    // ---- DDGI probe volumes (Rendergraph/ddgi.h): a BDA to the VolumeDesc
    // list (one per occupied world subcell) + the live count. The lit
    // shader walks the list to find the volume containing the pixel and
    // samples its published irradiance/moments. ddgiEnabled = 1 -> the lit
    // body blends the DDGI diffuse ambient over the baked/sky slice.
    // APPEND-ONLY tail after giVolumeClassSlots: every pinned offset above
    // stays put. The 64-bit BDA 8-aligns to 3416 (the uint array ends at
    // 3412); the HLSL mirror is FrameUniforms (common.hlsli). ----
    // ---- DDGI (dynamic diffuse GI, Rendergraph/ddgi.h): ONE BDA to the
    // small per-view DdgiParams slab (volume list + slot + strength +
    // enable + debug), uploaded per frame like FramePSHot — NOT grown into
    // this monolithic struct. The 8-byte BDA 8-aligns to 3416 and lands in
    // the pre-DDGI 12-byte tail pad, so sizeof stays 3424. ----
    uint64_t ddgiParams = 0; // 3416 DdgiParams slab BDA (0 = off)
    // Motion-vector pass: camera-relative view-projection (proj * view
    // rotation, camera at the origin) + the double-precision camera origin
    // (split high/low). The direct motion leg re-rasterises with the SAME
    // double-float relative transform the GPU-scene prepass used, so its
    // depth matches bit-for-bit (no GreaterEqual rejection holes). HLSL
    // mirror: common.hlsli FrameUniforms (relativeViewProj / cameraOriginHigh
    // / cameraOriginLow).
    glm::mat4 relativeViewProj{}; // 3424
    glm::vec4 cameraOriginHigh{}; // 3488
    glm::vec4 cameraOriginLow{};  // 3504
    // Screen-adaptive screen-space probes (#410): a screen-space diffuse irradiance image
    // reserved for the inactive surface cache. Keep the shader ABI stable.
    uint32_t ssProbesEnabled = 0;    // 3520 1 = sample the screen-space probes irradiance
    uint32_t ssProbesImageIndex = 0; // 3524 bindless sampled-image index
    uint32_t ssProbesTileGrid = 0;   // 3528 x | (y << 16) tile grid at the selected quality
    uint32_t ssProbesDebug = 0; // 3532 1 = raw irradiance, 2 = probe lattice + age (debug view)
    uint32_t ssProbesWorldPosIndex =
        0;                     // 3536 current-slot world-position image (probe age + sky detection)
    float canopyArea = 0;      // 3540 projected crown area at full planting
    uint64_t diffuseGrid = 0;  // 3544 per-flight SH9, within the original tail padding
    CloudLayerParams clouds{}; // 3552 shared by terrain and sky
};
// FrameUniforms layout insurance: the HLSL mirror (common.hlsli) reads
// every field by absolute offset — any drift desyncs the GPU reads.
// dsVizParams must directly follow frameHot (no config-dependent tail).
static_assert(offsetof(FrameUniforms, terrainLocalShadowDistance) == 1024);
static_assert(offsetof(FrameUniforms, terrainGlintDistance) == 1028);
static_assert(offsetof(FrameUniforms, terrainRidgeDistance) == 1032);
static_assert(offsetof(FrameUniforms, terrainGroveDistance) == 1036);
static_assert(offsetof(FrameUniforms, terrainShadowReach) == 500);
static_assert(offsetof(FrameUniforms, terrainShadowViewDistance) == 504);
static_assert(offsetof(FrameUniforms, terrainScatterRadius) == 508);
static_assert(offsetof(FrameUniforms, terrainReliefScale) == 1944);
static_assert(offsetof(FrameUniforms, terrainParallaxScale) == 1948);
static_assert(offsetof(FrameUniforms, snowLine) == 668, "snowLine offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, frameHot) == 1296, "frameHot offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, dsVizParams) == 1304, "dsVizParams offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, flags) == 1312, "flags offset: HLSL mirror");
// GI-volume block pinned end-to-end like the GI block above: the volumes'
// BDA/count/enable/mask fields are HLSL-mirrored by absolute offset.
static_assert(offsetof(FrameUniforms, giVolumes) == 1040, "giVolumes offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeCount) == 1272, "giVolumeCount offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumesEnabled) == 1276,
              "giVolumesEnabled offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeTileMasks) == 1280,
              "giVolumeTileMasks offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeTileCountX) == 1288,
              "giVolumeTileCountX offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeTileSize) == 1292,
              "giVolumeTileSize offset: HLSL mirror");
// GI block (the lit shader's frame.gi* reads + the F8 debug views live
// or die by these — the debug view once silently read the wrong word
// here, so every member of the block is pinned, not just the tail).
static_assert(offsetof(FrameUniforms, giProbes) == 704, "giProbes offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giGrid) == 712, "giGrid offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giCells) == 720, "giCells offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giIndices) == 728, "giIndices offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giEnabled) == 736, "giEnabled offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giIntensity) == 740, "giIntensity offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giDebug) == 744, "giDebug offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, evsmMode) == 748, "evsmMode offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giLevelLayers) == 1320, "giLevelLayers offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeMeanLayers) == 1640,
              "giVolumeMeanLayers offset: HLSL mirror");
// GI BLEND tail (the second resident set): pinned like every other
// HLSL-mirrored member.
static_assert(offsetof(FrameUniforms, giVolumesB) == 2160, "giVolumesB offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeCountB) == 2168,
              "giVolumeCountB offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giBlendEnabled) == 2172,
              "giBlendEnabled offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giBlendAlpha) == 2176, "giBlendAlpha offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeLayersB) == 2180,
              "giVolumeLayersB offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeMeanLayersB) == 2404,
              "giVolumeMeanLayersB offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeVisLayersB) == 2436,
              "giVolumeVisLayersB offset: HLSL mirror");
// GI volume layer table (§1.1 capacity fix): pinned like every other
// HLSL-mirrored member. 4-aligned directly after the vis tail — no pad
// needed on either side (DXC packs uint arrays at 4 like MSVC).
static_assert(offsetof(FrameUniforms, giVolumeLayerTable) == 2500,
              "giVolumeLayerTable offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeLayerTableB) == 2820,
              "giVolumeLayerTableB offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeStats) == 3144, "giVolumeStats offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeStatsEnabled) == 3152,
              "giVolumeStatsEnabled offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeOctaLayers) == 3156,
              "giVolumeOctaLayers offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeOctaDims) == 3188,
              "giVolumeOctaDims offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeSpecLayers) == 3220,
              "giVolumeSpecLayers offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeSpecDims) == 3348,
              "giVolumeSpecDims offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeClassSlots) == 3380,
              "giVolumeClassSlots offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, ddgiParams) == 3416, "ddgiParams offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, relativeViewProj) == 3424,
              "relativeViewProj offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, cameraOriginHigh) == 3488,
              "cameraOriginHigh offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, cameraOriginLow) == 3504,
              "cameraOriginLow offset: HLSL mirror");
// Env-zone block (the append-only tail): the per-frame EnvZoneGpu slice
// BDA + count + reserved words, pinned like every other HLSL-mirrored
// member. The reserved array keeps the old 208-byte block size so the
// lightmap/probe tail offsets below do not move.
static_assert(offsetof(FrameUniforms, envZones) == 1672, "envZones offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, envZoneCount) == 1680, "envZoneCount offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, envZoneFlags) == 1684, "envZoneFlags offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, envTileMinX) == 1688, "envTileMinX offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, envTileMinZ) == 1692, "envTileMinZ offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, envTileDimX) == 1696, "envTileDimX offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, envTileDimZ) == 1700, "envTileDimZ offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, envTileCells) == 1704, "envTileCells offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, envTileShapes) == 1712, "envTileShapes HLSL mirror");
static_assert(offsetof(FrameUniforms, envTileIndices) == 1720, "envTileIndices HLSL mirror");
static_assert(offsetof(FrameUniforms, envTilePageTable) == 1728, "envTilePageTable HLSL mirror");
static_assert(offsetof(FrameUniforms, envTileFarIndices) == 1736, "far BDA HLSL mirror");
static_assert(offsetof(FrameUniforms, envTileFarCount) == 1744, "far count HLSL mirror");
static_assert(offsetof(FrameUniforms, atmosphere) == 1760);
static_assert(offsetof(FrameUniforms, airScale) == 1776);
static_assert(offsetof(FrameUniforms, worldPalette) == 1792);
static_assert(offsetof(FrameUniforms, canopyPalette) == 1856);
static_assert(offsetof(FrameUniforms, envTileReserved) == 1748,
              "envTileReserved offset: HLSL mirror");
// SG 2D lightmap tail (append-only; see the block above envZoneReserved).
static_assert(offsetof(FrameUniforms, lmLayers) == 1888, "lmLayers offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, lmEnabled) == 1936, "lmEnabled offset: HLSL mirror");
// Probe pre-mix block (the append-only tail): pinned like every other
// HLSL-mirrored member (the material's single-fetch branch reads these
// by absolute offset).
static_assert(offsetof(FrameUniforms, probePremixIndex) == 1952,
              "probePremixIndex offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, probePremixMips) == 1956,
              "probePremixMips offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, probePremixSel) == 1960,
              "probePremixSel offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, lmLayerKind) == 1940, "lmLayerKind offset: HLSL mirror");
// World-fields tail (the append-only block): the table BDA + live count
// the shared sampler reads.
static_assert(offsetof(FrameUniforms, worldFields) == 1976, "worldFields offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, surfaceDebugView) == 1988,
              "surfaceDebugView offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, worldFieldCount) == 1984,
              "worldFieldCount offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, giVolumeVisLayers) == 1992,
              "giVolumeVisLayers offset: HLSL mirror");
// The fog-shadow tail (the append-only block above).
static_assert(offsetof(FrameUniforms, canopyGround) == 2056);
static_assert(offsetof(FrameUniforms, fogShadowVP) == 2064,
              "fogShadowVP offset: HLSL mirror (2056 + the mat4 16-align pad)");
static_assert(offsetof(FrameUniforms, fogShadowRect) == 2128, "fogShadowRect offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, fogShadowBias) == 2144, "fogShadowBias offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, fogShadowEnabled) == 2148,
              "fogShadowEnabled offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, contactShadowIndex) == 2152,
              "contactShadowIndex offset: HLSL mirror (the old tail pad's first word)");
static_assert(offsetof(FrameUniforms, ssProbesEnabled) == 3520,
              "ssProbesEnabled offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, ssProbesImageIndex) == 3524,
              "ssProbesImageIndex offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, ssProbesTileGrid) == 3528,
              "ssProbesTileGrid offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, ssProbesDebug) == 3532, "ssProbesDebug offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, ssProbesWorldPosIndex) == 3536,
              "ssProbesWorldPosIndex offset: HLSL mirror");
static_assert(offsetof(FrameUniforms, canopyArea) == 3540);
static_assert(offsetof(FrameUniforms, diffuseGrid) == 3544);
static_assert(offsetof(FrameUniforms, clouds) == 3552);
static_assert(sizeof(FrameUniforms) == 3600,
              "FrameUniforms size: HLSL mirror (the motion tail appended "
              "relativeViewProj + cameraOriginHigh/Low 3424 -> 3520; the "
              "screen-space probes tail appends 3520 -> 3540 and the aligned "
              "diffuse grid address fills 3544 -> 3552, clouds append 3552 -> 3600); "
              "the GI-blend tail grew the struct 2160 -> 2500; "
              "the §1.1 layer tables append 2500 -> 3140, the 64-bit telemetry BDA 8-aligns to "
              "3144 -> 3152, the octahedral atlas tail appends 3156 -> 3220, the compact "
              "specular atlas appends 3220 -> 3380, the debug class-volume slots append "
              "3380 -> 3412; the DDGI BDA appends 3416 -> 3424 inside the pre-DDGI tail pad, so "
              "every pre-blend offset above is unchanged)");

// FramePSHot — tiny per-frame data frequently accessed by the pixel shader.
// Mirrors HLSL FramePSHot in common.hlsli (96 bytes, 16-byte aligned).
// Uploaded as a separate buffer slice per frame to keep PS register pressure low.
struct alignas(16) FramePSHot {
    glm::vec3 cameraPos;       // 0
    float time;                // 12 -> 16
    glm::vec2 viewportSize;    // 16
    glm::vec2 invViewportSize; // 24 -> 32
    float nearPlane;           // 32
    float farPlane;            // 36
    float exposure;            // 40
    uint32_t aoTextureIndex;   // 44
    float aoIntensity;         // 48
    uint32_t evsmMode;         // 52
    uint32_t dsEnabled;        // 56
    uint32_t dsTileCountX;     // 60
    float fogEndAndFlags_w;    // 64 (env.fogEndAndFlags.w = iblEnabled)
    float giIntensity;         // 68
    uint32_t giDebug;          // 72
    uint32_t giVolumesEnabled; // 76
    float deltaTime;           // 80 (seconds since previous update)
    float fps;                 // 84 (instantaneous 1 / deltaTime; 0 if no advance)
    uint32_t pad_[2];          // 88 -> 96 (16-byte aligned total)
};
static_assert(sizeof(FramePSHot) == 96);
static_assert(alignof(FramePSHot) == 16);
static_assert(offsetof(FramePSHot, cameraPos) == 0);
static_assert(offsetof(FramePSHot, time) == 12);
static_assert(offsetof(FramePSHot, viewportSize) == 16);
static_assert(offsetof(FramePSHot, invViewportSize) == 24);
static_assert(offsetof(FramePSHot, nearPlane) == 32);
static_assert(offsetof(FramePSHot, farPlane) == 36);
static_assert(offsetof(FramePSHot, exposure) == 40);
static_assert(offsetof(FramePSHot, aoTextureIndex) == 44);
static_assert(offsetof(FramePSHot, aoIntensity) == 48);
static_assert(offsetof(FramePSHot, evsmMode) == 52);
static_assert(offsetof(FramePSHot, dsEnabled) == 56);
static_assert(offsetof(FramePSHot, dsTileCountX) == 60);
static_assert(offsetof(FramePSHot, fogEndAndFlags_w) == 64);
static_assert(offsetof(FramePSHot, giIntensity) == 68);
static_assert(offsetof(FramePSHot, giDebug) == 72);
static_assert(offsetof(FramePSHot, giVolumesEnabled) == 76);
static_assert(offsetof(FramePSHot, deltaTime) == 80);
static_assert(offsetof(FramePSHot, fps) == 84);

// Resources
struct AppResources {
    smvk::Holder<smvk::BufferHandle> frameUniforms;
    smvk::Holder<smvk::BufferHandle> frameHot;
    smvk::Holder<smvk::BufferHandle> ddgiParams; // per-view DdgiParams slab (FramePSHot pattern)
    smvk::Holder<smvk::BufferHandle> lightsBuffer;
    smvk::Holder<smvk::BufferHandle> materialsBuffer;
    smvk::Holder<smvk::BufferHandle>
        directionalCascadeBuffer;                    // GpuDirectionalLightDescription per frame
    smvk::Holder<smvk::BufferHandle> fpLightsBuffer; // ForwardPlusLight * FP_MAX_LIGHTS per frame
    smvk::LogicalBufferHandle directionalCascadeLogical{};
    smvk::LogicalBufferHandle fpLightsLogical{}; // rendergraph alias (stable: buffer never resized)
    // Decal ring (ForwardPlusDecal * FP_MAX_DECALS per flight frame):
    // rebuilt + uploaded every frame from the WORLD's decal entities
    // (see UpdateDecals — per-frame re-derivation, live edits included).
    smvk::Holder<smvk::BufferHandle> decalsBuffer;
    smvk::LogicalBufferHandle decalsLogical{}; // rendergraph alias (stable)
    // The dirty-hash bake supplies the shared zone records and shapes.
    // Streaming changes the cell, page and index arrays together. Only
    // overwrite a snapshot after the corresponding flight fence retires.
    struct EnvTileFlight {
        smvk::Holder<smvk::BufferHandle> buffer;
        size_t capacity = 0;
        uint64_t revision = 0;
    };
    std::array<EnvTileFlight, smvk::limits::MaxFramesInFlight> envTileFlights{};
    smvk::Holder<smvk::BufferHandle> envTileRecordsBuffer;
    smvk::Holder<smvk::BufferHandle> envTileShapesBuffer;
    smvk::Holder<smvk::BufferHandle> envTileFarIndicesBuffer;
    smvk::Holder<smvk::BufferHandle>
        spotShadowBuffer; // GpuCascadeDescription * kMaxLocalShadowTiles per frame (spot tiles +
                          // point faces)
    smvk::LogicalBufferHandle
        spotShadowLogical{}; // rendergraph alias (stable: buffer never resized)
    // DS visualizer params ring (DsVizParams per flight + one zero slice
    // shared by secondary views, which never viz; reached through
    // FrameUniforms::dsVizParams). No rendergraph alias: written by upload,
    // read by the lit FS only.
    smvk::Holder<smvk::BufferHandle> dsVizParamsBuffer;
    smvk::Holder<smvk::ShaderModuleHandle> vertShader;
    smvk::Holder<smvk::ShaderModuleHandle> fragShader; // default_lit (F1)
    smvk::ShaderProgram mainProgram;
    // Alpha-to-coverage lit FS (default_lit_a2c): same VS, coverage-from-
    // alpha cutout without discard — bound for Masked materials in 2x MSAA
    // Main. Missing module leaves shaderCount 0 and Main keeps the
    // discard variant everywhere.
    smvk::Holder<smvk::ShaderModuleHandle> fragA2CShader;
    smvk::ShaderProgram mainProgramA2C;
    // GI permutation lit programs (one per GI variant: NONE/OCTREE/REGULAR/FULL).
    // Selected at draw time based on loaded GI assets (WorldRenderer::GIVariant).
    smvk::ShaderProgram mainProgramGi[4];
    // Standard-material twins (default_lit .std/.giNstd — MAT_STANDARD: the
    // layered machinery compiled out). Bound for materials with
    // layerMaterials.w <= 1; layered materials keep the programs above
    // (fail-safe: missing std modules fall back to the monolith picks).
    smvk::Holder<smvk::ShaderModuleHandle> fragStdModule;
    smvk::ShaderProgram mainProgramStd;
    smvk::Holder<smvk::ShaderModuleHandle> fragLitGiStdModules[4];
    smvk::ShaderProgram mainProgramGiStd[4];
    // Fixed-lobe lit FS twins (default_lit SG_LM_LOBE_COUNT variants):
    // same VS + per-count SG evaluation, bound per filtered material
    // range (see GfxRenderer::FilteredLitProgram). Missing modules leave
    // that count on the generic lit program.
    smvk::Holder<smvk::ShaderModuleHandle> fragLitSgModules[4];
    // GI permutation lit FS variants (default_lit GI_NONE/OCTREE/REGULAR/FULL):
    // same VS + per-permutation GI path. Missing modules leave the base
    // mainProgram as fallback. See SPEC_GI_VARIANT in common.hlsli.
    smvk::Holder<smvk::ShaderModuleHandle> fragLitGiModules[4];
    // PROJECT-LIT FAMILY (docs/shader_library_design.md Phase B): the
    // project-authored lit FS twins (project_lit.*.spv — the project's
    // lit_hooks_project.hlsli against the shared body) with the same
    // permutation scheme as the stock programs above. Best-effort load:
    // a project that compiled no family leaves every member empty and
    // every material on StandardLit (the consult reports the fallback
    // LOUDLY — never a silent effect drop). Selected per base material
    // through World::ShaderFamilyOf (MainLitProgramFor + the direct and
    // filtered legs); the same modules feed GfxRenderer's
    // filteredProject* twins through the ConfigureProject* setters.
    smvk::Holder<smvk::ShaderModuleHandle> fragProjectLitModule;
    smvk::ShaderProgram mainProjectProgram;
    smvk::Holder<smvk::ShaderModuleHandle> fragProjectLitA2CModule;
    smvk::ShaderProgram mainProjectProgramA2C;
    smvk::Holder<smvk::ShaderModuleHandle> fragProjectLitSgModules[4];
    smvk::Holder<smvk::ShaderModuleHandle> fragProjectLitGiModules[4];
    smvk::ShaderProgram mainProjectProgramGi[4];
    smvk::Holder<smvk::ShaderModuleHandle> fragProjectLitStdModule;
    smvk::ShaderProgram mainProjectProgramStd;
    smvk::Holder<smvk::ShaderModuleHandle> fragProjectLitGiStdModules[4];
    smvk::ShaderProgram mainProjectProgramGiStd[4];
    // The indexed twin is populated once the GPU Scene raster VS is available.
    struct DebugProgramPair {
        smvk::ShaderProgram direct;
        smvk::ShaderProgram indexed;
    };
    DebugProgramPair debugPrograms[size_t(DebugFs::Count)]{};
    // Raw handles (copyable): the named Holder members own the modules.
    std::array<smvk::ShaderModuleHandle, size_t(DebugFs::Count)> debugFsModules{};
    smvk::Holder<smvk::ShaderModuleHandle> fragUnlitShader;       // default_unlit (F2)
    smvk::Holder<smvk::ShaderModuleHandle> fragCascadeShader;     // default_cascade_debug (F4)
    smvk::Holder<smvk::ShaderModuleHandle> fragVertexColorShader; // default_vertexcolor_debug (F6)
    // UV debug views (F9 base UV / F10 lightmap uv2): checker + gradient
    // FS pairs, channel selected per compiled module.
    smvk::Holder<smvk::ShaderModuleHandle> fragUv0DebugShader; // default_uv0_debug (F9)
    smvk::Holder<smvk::ShaderModuleHandle> fragUv1DebugShader; // default_uv1_debug (F10)
    // Parallax occlusion mapping view (F11): occlusion-map heightfield
    // march + sun self-shadow, sun/sky shading sampled at the displaced
    // uv (see default_pom.frag.hlsl). Missing module leaves shaderCount 0
    // and the view falls back to Lit.
    smvk::Holder<smvk::ShaderModuleHandle> fragPomShader; // default_pom (F11)
    // SSR receiver-mask debug view (env/UI only): per-material classification
    // mirroring the thin G-buffer writer + the trace matte gate
    // (default_ssrmask_debug.frag.hlsl). Missing module keeps shaderCount 0
    // and the view falls back to Lit at record time (same as unlit/etc.).
    smvk::Holder<smvk::ShaderModuleHandle> fragSsrMaskDebugShader;
    // World-space normals debug view (combo/env only): the interpolated
    // geometric normal as false color (default_normals_debug.frag.hlsl).
    smvk::Holder<smvk::ShaderModuleHandle> fragNormalsDebugShader;
    // MAPPED world normals debug view (combo/env only): the SHADING
    // normal - vertex normal + the normal-map perturbation, the lit
    // body's tangent-space math verbatim (default_normals_mapped_debug.
    // frag.hlsl; layered materials fall back to the geometric normal).
    smvk::Holder<smvk::ShaderModuleHandle> fragNormalsMappedDebugShader;
    // Sun contact-shadow CONTRIBUTION debug view (combo/env only): the
    // march's visibility (R) against the CSM/EVSM factor (G) in one
    // channel-coded readout (default_contact_debug.frag.hlsl). Missing
    // module keeps shaderCount 0 and the view falls back to Lit.
    smvk::Holder<smvk::ShaderModuleHandle> fragContactDebugShader;
    // PBR Material Validation Debugger (combo/env only): default_pbr_debug
    // compiled into SIX modules — index 0 is the base compile (Material
    // Health, PBR_MODE=0), 1..5 the .base/.diffuse/.rough/.metal/.f0
    // PBR_MODE twins (see the VARIANTS block in engine/CMakeLists.txt).
    // Index order matches DebugFs::PbrHealth..PbrF0 exactly. Missing
    // modules leave their pair's shaderCount 0 and the view falls back
    // to Lit at record time (same contract as the FS family above).
    smvk::Holder<smvk::ShaderModuleHandle> fragPbrDebugShaders[6];
    // Naive shading-model previews (combo/env only, the development test
    // beds — see the ViewMode block): SSS transmission, Kajiya-Kay hair,
    // Freszel+wave water. Same fallback contract as the family.
    smvk::Holder<smvk::ShaderModuleHandle> fragSssDebugShader;   // default_sss_debug
    smvk::Holder<smvk::ShaderModuleHandle> fragHairDebugShader;  // default_hair_debug
    smvk::Holder<smvk::ShaderModuleHandle> fragWaterDebugShader; // default_water_debug
    smvk::Holder<smvk::ShaderModuleHandle> fragClayShader;       // default_clay (gray clay)
    // Shader-LOD farthest-level program (see World::UseVertexLitShaderAt):
    // its own VS computes the lighting per vertex (see
    // default_vertexlit.vert.hlsl) and the FS is a fog pass-through.
    // Missing modules leave shaderCount 0 and every level stays lit.
    smvk::Holder<smvk::ShaderModuleHandle> vertexLitVertShader;
    smvk::Holder<smvk::ShaderModuleHandle> vertexLitFragShader;
    smvk::ShaderProgram vertexLitProgram;
    // Wireframe (P) flat-line twins: default_wire.frag pairs with the same
    // VSs as the shaded legs, so wireframe line pixels skip the heavy lit
    // FS (Forward+ loop, GI, texture feedback). Missing module leaves
    // shaderCount 0 and wireframe keeps the shaded FS (raster override
    // only, the pre-swap behavior).
    smvk::Holder<smvk::ShaderModuleHandle> fragRayProxyShader;
    smvk::ShaderProgram rayProxyProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> fragWireShader;
    smvk::ShaderProgram mainWireProgram;      // default.vert + wire FS
    smvk::ShaderProgram vertexLitWireProgram; // default_vertexlit.vert + wire FS
    // Alpha-tested shadow-depth program for MASK cutout casters
    // (shadow.vert mainVS + shadow.frag mainPS). Opaque casters keep
    // the engine builder's depth-only program. shadow.frag declares
    // conservative depth for the atlas's normal-Z convention.
    smvk::Holder<smvk::ShaderModuleHandle> shadowMaskedVertShader;
    smvk::Holder<smvk::ShaderModuleHandle> shadowMaskedFragShader;
    smvk::ShaderProgram shadowMaskedProgram;
    // SDSM depth statistics (sdsm_stats.cs.hlsl mainCS): decimated
    // min/max view depth over the main render depth -> the async-read
    // stats buffers -> the cascade split fit (see the SDSM block).
    smvk::Holder<smvk::ShaderModuleHandle> sdsmStatsModule;
    smvk::ShaderProgram sdsmStatsProgram;
    // Reversed-Z conservative twin of shadow.frag (shadow_rev.frag):
    // the Forward+ prepass / temporal seed / remainder masked phases run
    // clear-0 GreaterEqual (reversed-Z), so their bound must promise
    // "never nearer" instead of the atlas's "never farther".
    smvk::Holder<smvk::ShaderModuleHandle> shadowMaskedFragRevShader;
    // Alpha-tested depth-prepass program for MASK cutout
    // (default.vert mainVS + shadow_rev.frag mainPS): writes cutout-accurate
    // depth so background behind foliage holes survives the main pass.
    // Reuses the main VS and the reversed-Z masked-shadow FS module.
    smvk::ShaderProgram prepassMaskedProgram;
    // SSSR-style thin G-buffer programs (see gbuffer.frag.hlsl): default.vert
    // + the trivial solid/cutout G-buffer FS pair — the Forward+ depth
    // prepass's G-buffer writers (bound instead of the VS-only
    // depthProgram + prepassMaskedProgram when the G-buffer layer is
    // wanted). Empty when the shaders failed to load (the prepass keeps
    // the legacy VS-only path).
    smvk::Holder<smvk::ShaderModuleHandle> gbufferFragShader;
    smvk::Holder<smvk::ShaderModuleHandle> gbufferMaskedFragShader;
    smvk::ShaderProgram gbufferProgram;
    smvk::ShaderProgram gbufferMaskedProgram;
    // NOTE: shadow/bloom/tonemap/forwardplus programs + modules are owned by
    // their engine builders (CascadedShadowAtlas / BloomChain / Tonemapper /
    // ForwardPlus).
};

struct ViewportResources {
    ::tour::PostHdrPair postHdr;
    ViewportResources() {
        // Stage readbacks happen after the whole frame. Keep the requested
        // intermediates alive until the debug downloader has consumed them.
        if (!smvk::DebugImageDumpArmed()) {
            ssgi.postHdr.Share(postHdr);
            cortao.postHdr.Share(postHdr);
            ssgiDiffuse.postHdr.Share(postHdr);
            ssr.postHdr.Share(postHdr);
            motionBlur.postHdr.Share(postHdr);
            dof.postHdr.Share(postHdr);
            volumetric.postHdr.Share(postHdr);
            godrays.postHdr.Share(postHdr);
        }
    }

    smvk::CascadedShadowAtlas directionalShadows; // atlas + default shadow program + Ensure
    smvk::SpotShadowAtlas spotShadows;            // perspective atlas for shadowed spots + Ensure
    smvk::EvsmAtlas evsmDir;  // EVSM moments + blurred output (directional CSM tiles)
    smvk::EvsmAtlas evsmSpot; // EVSM moments + blurred output (spot tiles)
    smvk::BloomChain bloom;   // separated per-mip HDR chain + default down/up programs + Ensure
    smvk::Tonemapper tonemap; // default tonemap program + pass helper
    smvk::ForwardPlus forwardPlus;         // tile buffers + cull/depth programs + Ensure
    smvk::DeferredShadows deferredShadows; // fixed-size ring buffers + 3 phase programs
    smvk::Particles particles; // GPU pool/free-list/emitter-ring buffers + emit/sim/draw programs
    smvk::MeshParticles meshParticles; // mesh GPU emit/sim/cull/indirect buffers
    std::vector<smvk::LogicalImageViewHandle> swapImages;
    smvk::DepthTarget renderDepth; // scene depth at internal resolution + Ensure
    // Occluder-only depth for the HZB pyramid (Option A split): filled by
    // ForwardPlusRenderer::AppendOccluderPrepass with big solid occluders
    // at their crudest LOD. HZB + the GPU filter read this; Main, SSAO,
    // tile-cull and deferred shadows keep reading the full renderDepth.
    smvk::DepthTarget hizDepth;
    smvk::HdrTarget hdr;   // HDR intermediate (image + view + bindless + logical) + Ensure
    smvk::MsaaTarget msaa; // transient 2x color+depth for Main, resolves to hdr
    smvk::MsaaCustomResolve msaaCustomResolve; // optional full-screen shader resolve
    smvk::MotionVectors motionVectors;         // RG16F motion target + program + pass helper
    smvk::MotionBlur motionBlur;      // blurred HDR output + velocity-gather program + pass
    smvk::DepthOfField dof;           // DOF HDR output + CoC target + low/bokeh programs + passes
    smvk::ScreenSpaceReflections ssr; // SSR HDR composite output + program + pass
    smvk::PlanarReflections planarReflections; // optional host-supplied mirror capture composite
    smvk::VolumetricFog volumetric; // GI-probe raymarched fog HDR output + program + pass
    smvk::ExposureMeter exposure;   // histogram meter + compute program (auto-exposure)
    smvk::Ssgi
        ssgi; // SSGI post chain: shared MAX-HZB + AO raw/blur/compose + Main's aoTerm MRT targets
    smvk::cortao::Cortao cortao; // CORTAO (Circular Occluder RT-AO): prepass/main/filter compute
                                 // chain + R8 occlusion
    smvk::ScreenSpaceDiffuseGi
        ssgiDiffuse; // diffuse SSGI chain: half-res cosine trace + blur/temporal + the
                     // ambient-replacement compose (Engine/Rendergraph/ssgi_diffuse.h)
    smvk::ScreenSpaceGodRays
        godrays; // Dishonored-style screen-space sun occlusion + radial scattering
                 // (quarter/1-16/full res chain, Engine/Rendergraph/godrays.h) - ADDITIVE over the
                 // CSM fog shadowing, and the fog sun-occlusion FALLBACK under EVSM
    smvk::SunContactShadows
        contactShadows; // the pre-Main depth raymarch toward the sun + the R32F visibility target
                        // (Engine/Rendergraph/contact_shadow.h) - the lit body min()s it with the
                        // CSM factor
    smvk::UiTarget ui;  // separated UI pass target (ui scale) + Ensure
    smvk::UiComposite uiComposite; // UI -> swapchain alpha composite program + pass
    smvk::Smaa smaa;         // LDR target + edges/weights/history + LUTs + programs (see smaa.h)
    smvk::Dlss dlss;         // HDR output (swap extent) + 1x1 exposure scalar (see dlss.h)
    bool msaaEnabled = true; // runtime toggle (effective only if device supports)
};

// Pure frame renderer: builds the rendergraph + records the frame (scene,
// post chain, and host-provided UI target) for the current camera state.
// All CONTROL (input polling, keybinds, camera drive, UI mode, bench
// flight, host lifecycle) lives in WorldRendererElement — the element owns
// an instance of this class and drives it through the public API below.
// The element is a friend: its shortcuts flip render settings directly
// (the same knobs the panel's widgets touch) without a parallel
// toggle-method for every checkbox; the control FLOW (who decides, when)
// is still entirely the element's.
class WorldRenderer : public IRenderer {
    // The control layer (see WorldRendererElement.h): drives the camera,
    // polls the input, owns the host lifecycle. Friend scope = the
    // shortcuts + the decal autosplat trigger; everything else goes
    // through the public API.
    friend class WorldRendererElement;

  public:
    const char* RendererName() const override {
        return "World";
    }
    // Rendering is independent of ImGui settings presentation. Only the
    // standalone App installs this callback. Embedded renderers omit it.
    struct DebugUiFrame {
        smvk::Framebuffer* fb = nullptr;
        const smvk::EnvironmentSettings* env = nullptr;
        smvk::Extent2D uiExtent{};
        smvk::Extent2D renderExtent{};
        smvk::Extent2D swapExtent{};
        uint32_t cascadeViewBase = UINT32_MAX;
        uint32_t spotViewBase = UINT32_MAX;
        uint32_t pointViewBase = UINT32_MAX;
        // Targets supplied by the rendergraph builder; only the host UI
        // service renders ImGui into these. The renderer never advances
        // or records an ImGui context.
        smvk::RenderGraph* graph = nullptr;
        smvk::LogicalImageViewHandle uiTarget{};
    };
    // Host-provided texture preview callbacks; backend independent.
    struct UiTextureService {
        std::function<uint64_t(smvk::TextureHandle, uint32_t)> addTexture;
        std::function<uint64_t(smvk::ImageViewHandle, uint32_t)> addView;
        std::function<void(uint64_t)> retire;
        std::function<void(float)> applyDpiScale;
    };
    void SetUiTextureService(UiTextureService service) {
        m_uiTextureService = std::move(service);
    }
    // Called after the GPU has gone idle on detach, but before the host
    // overlay is destroyed. Descriptor IDs cannot survive an attach cycle.
    void ReleaseUiPreviewBindings() {
        DropTexDebugSelection();
        m_map = {};
    }
    // Called by the host UI service between NewFrame and AddPass.
    void DrawSettingsUi(const DebugUiFrame& frame) {
        if (m_settingsUiCallback)
            m_settingsUiCallback(*this, frame);
    }
    void SetUiFrameService(std::function<void(WorldRenderer&, const DebugUiFrame&)> callback) {
        m_uiFrameService = std::move(callback);
    }
    void SetSettingsUi(std::function<void(WorldRenderer&, const DebugUiFrame&)> callback) {
        m_settingsUiCallback = std::move(callback);
    }
    // App-only implementation in app/src/RenderSettingsUi.cpp.
    void DrawAppSettingsUi(const DebugUiFrame& frame);
    void DrawAppDebugUi(const DebugUiFrame& frame);

    // ------------------------------------------------------------------
    // HOST: the App owns the window/context/swapchain (the frame-sync
    // owner) and provides services this renderer queries (bench budget,
    // present mode, acquire wait). Construction is cheap; Attach (run
    // time, after the host's Initialize — the ELEMENT forwards its
    // onAttach) resolves the host members and builds the framegraph;
    // Detach (host shutdown, reverse stack order) releases everything
    // while the context is alive.
    // ------------------------------------------------------------------
    // A loaded catalog LUT, supplied as decoded RGBA8 bytes by the
    // runtime asset service. No filesystem scanning or filename lookup.
    bool SetColorLutRgba(const uint8_t* rgba, size_t bytes, std::string_view assetName);
    void ClearColorLut();

    explicit WorldRenderer(tour::App& host);
    ~WorldRenderer();
    tour::App& Host() {
        return m_host;
    }

    // Lifecycle pair (the ELEMENT forwards its IAppElement hooks here):
    // the old Initialize/Shutdown verbatim.
    bool onAttach();
    void onDetach();
    // The host recreated its swapchain (the only sync-legal place):
    // rebuild the swap views + invalidate temporal histories.
    void OnSwapchainRecreated();
    // Optional, one-shot presentation/effect inputs for the next render.
    // No simulation clock is owned or advanced by WorldRenderer.
    void SetNextRenderTiming(const WorldRenderTiming& timing) {
        m_timingMailbox.Set(timing);
    }
    // One frame: layer adopt (the host's per-frame rect; see
    // ClampedLayer) + stats + RenderFrame. The element's onRender calls
    // this with the host's ElementFrame.
    void RenderLayerInto(const ElementFrame& frame);
    void RenderLayerInto(const ElementFrame& frame, const WorldRenderTiming& timing) {
        SetNextRenderTiming(timing);
        RenderLayerInto(frame);
    }

    // ------------------------------------------------------------------
    // LAYER (nvpro-style element): the renderer draws into a sub-rect of
    // the host's swapchain image. Sync (acquire/present/resize) stays
    // OUTSIDE — the host acquires fb, calls the element's onRender, then
    // presents. Default = full swap image.
    // ------------------------------------------------------------------
    void SetLayerRect(LayerRect rect) {
        m_layerRect = rect;
    }
    void SetLayerFull() {
        m_layerRect = LayerRect::Full();
    }
    [[nodiscard]] LayerRect GetLayerRect() const {
        return m_layerRect;
    }
    // ------------------------------------------------------------------
    // INLINE OUTPUT (an embedded host's live view — the editor's
    // WYSIWYG). When active, the frame's final LDR leg (Tonemap / SMAA
    // resolve / UI composite) writes a renderer-PRIVATE image at a
    // HOST-DRIVEN extent instead of the host swapchain — the graph
    // never touches swap images at all. History: writing the host's
    // viewport RECT of its swap image directly reproducibly wedged
    // nvlddmkm past the TDR window (VK_ERROR_DEVICE_LOST, deterministic
    // 5/5; vanished the moment the final leg targeted a private image
    // instead — same command buffer, same single submit, only the swap
    // write removed). The host records this renderer's frame inside
    // its own (Execute appends into the host's command buffer), then
    // composites the private target into its viewport rect itself.
    //
    // The extent is the ACTIVE VIEWPORT's size: every render target
    // sizes off it and the lens aspects to it, so the view matches the
    // host's own framing for that rect (full writes at (0,0), no
    // non-zero render-area origins — see the driver pathology above).
    //
    // Refuses the async-compute split implicitly through the host: the
    // embedded host must keep the split off (its process sets
    // TOURMALINE_ASYNC_COMPUTE=0 — a mid-recording G1 submit would cut
    // the host's command buffer in two).
    // ------------------------------------------------------------------
    void SetInlineOutput(bool on) {
        m_inlineOutput = on;
    }
    [[nodiscard]] bool InlineOutputActive() const {
        return m_inlineOutput;
    }
    // The scene-lens FOV override (degrees). The embedded host drives
    // the camera externally; this aligns the renderer's lens with the
    // host's own camera so the framed view matches.
    // Install a reflected-camera capture. The host registers logicalView in
    // this renderer's rendergraph and keeps the underlying image/bindless
    // descriptor alive until frame execution. Nullopt disables the pass.
    // No scene render is launched recursively by this setter.
    // Internal low-cost static-mesh capture. External capture takes precedence.
    void SetPlanarReflectionSettings(std::optional<smvk::PlanarReflectionSettings> settings) {
        m_planarReflectionSettings = std::move(settings);
    }
    void SetPlanarReflectionCapture(std::optional<smvk::PlanarReflectionCapture> capture) {
        m_planarReflectionCapture = std::move(capture);
    }

    // Editable source hosts can reuse planar draw bounds when all transform
    // writes use the world's change journal. Advance this revision for other
    // edits to source bindings. Nullopt keeps dynamic draws on the live path.
    void SetPlanarSourceRevision(std::optional<uint64_t> revision) {
        m_planarSourceRevision = revision;
    }

    // Set on a shot boundary. Changing the pitch retires previous page keys.
    void SetShadowPageWidth(float metres) {
        if (std::isfinite(metres))
            m_shadowPageMetres = std::clamp(metres, 8.f, 256.f);
    }
    // Snapshot the lens. Editor worlds can be replaced while the renderer
    // stays attached. Passing an inactive lens resumes the scene's post FX.
    // Per-shot override. Pass frame.lens every tick and nullopt on release.
    // The scene and quality settings remain untouched during playback.
    void SetCinematicLens(std::optional<CinematicLens> lens) {
        m_cinematicLens = lens && lens->Valid() ? lens : std::nullopt;
    }
    // Top-left normalized coordinates in the last rendered view. Poll until
    // complete even on cancellation. Zero metres means no visible surface.
    bool RequestFocus(glm::vec2 uv);
    bool PollFocus(float& metres);

    void SetPhysicalCamera(const PhysicalCamera& lens, bool useLensFocus = true) {
        m_useLensFocus = useLensFocus;
        m_physicalCamera = lens.enabled && lens.valid() ? lens : PhysicalCamera{};
    }
    // Inline scene and asset views can use the same orthographic lens as
    // the editor's picking rays. Zero returns to the normal camera lens.
    void SetOrthoHalfHeight(float metres) {
        m_orthoHalfHeight = metres > 0.f ? metres : 0.f;
    }
    void SetSceneFovY(float degrees) {
        m_sceneFovYDeg = degrees > 1.0f ? degrees : kCameraFovYDegrees;
    }
    // (Re)creates the private LDR target at the new extent (the host's
    // viewport drift — moves are free, resizes recreate via the
    // deferred-retire pattern; see EnsureInlineTarget). True when the
    // target is valid to render into. The target's format MIRRORS the
    // host swapchain's surface format so the host's 1:1 composite needs
    // no re-encode.
    bool EnsureInlineExtent(smvk::Extent2D extent);
    [[nodiscard]] smvk::Extent2D InlineTargetExtent() const {
        return m_inlineTargetExtent;
    }
    // The composited output for the HOST's own composite pass: the raw
    // physical view (import into the HOST's rendergraph) + the
    // context-global bindless index (sample through the global set —
    // bindless indices are context-wide, graph-agnostic) + the format.
    // View empty / index UINT32_MAX until the first EnsureInlineExtent.
    [[nodiscard]] smvk::ImageViewHandle InlineTargetView() const {
        return m_inlineTargetView;
    }
    [[nodiscard]] uint32_t InlineTargetBindlessIndex() const {
        return m_inlineTargetBindlessIndex;
    }
    // The raw image handle (debug readbacks: the host dumps the target's
    // bytes through the RMI's sync download).
    [[nodiscard]] smvk::ImageHandle InlineTargetImage() const {
        return m_inlineTargetImage;
    }
    [[nodiscard]] smvk::Format InlineTargetFormat() const;
    // The frame camera positioner (the element's camera drive moves
    // this; the frame build reads position/orientation off it). Named
    // CameraPositioner, not Camera: a Camera()-named member would shadow
    // the smvk::Camera TYPE at the m_camera member declaration below.
    tour::CameraPositioner_FirstPerson& CameraPositioner() {
        return m_cameraPositioner;
    }
    // Notify the renderer of an intentional camera switch/teleport, including
    // small changes below automatic cut thresholds. Consumed next render.
    void NotifyCameraCut() {
        m_cameraChanges.RequestCut();
    }
    // Viewer-only: source flags for replaying the currently loaded scene.
    // Editor/borrowed-world renderers leave this empty and hide export.
    void SetBenchmarkSourceArgs(std::vector<std::string> args) {
        m_benchmarkSourceArgs = std::move(args);
    }
    void SetBenchmarkAppArgs(std::vector<std::string> args) {
        m_benchmarkAppArgs = std::move(args);
    }
    // Pass-set config (the framegraph shape). Everything else about the
    // world arrives through the host's loader below.
    // The RunConfig overload applies the central TOURMALINE_* environment
    // (parsed once by main); the bare overload parses it locally for
    // hosts that have not migrated yet (editor). Prefer the two-arg form.
    void Configure(WorldRendererConfig passes);
    void Configure(WorldRendererConfig passes, const RunConfig& run);
    void ApplyRunConfig(const RunConfig& run);
    void SeedAtmosphere(AtmosphereSettings profile) {
        m_headlessPins.atmosphere.Apply(profile);
        m_settings.Atmosphere() = profile.Sanitized();
    }

    WorldRendererSettings& Settings() noexcept {
        return m_settings;
    }
    const WorldRendererSettings& Settings() const noexcept {
        return m_settings;
    }
    // Called after camera and streaming updates, before scene publication.
    // Updates existing transforms only. Return true when detail ownership
    // changes so previous geometry cannot seed depth for the new occupants.
    // A provider can register fixed membership blocks on its first call.
    // Keep membership immutable until a topology or provider change.
    using DetailProvider =
        std::function<bool(World&, glm::vec3, float, gpu_scene::InstanceBlocks&)>;
    void SetDetailProvider(DetailProvider provider) {
        m_gpuSceneSync.InvalidateBlockLayout();
        m_detailBlocks.clear();
        m_detailProvider = std::move(provider);
    }

    // WORLD SOURCE
    // The host is responsible for all content loading. The renderer knows
    // nothing about paks, scene files, or scene discovery.
    //
    // TWO ownership forms (the embedded host picks; the windowed App uses
    // the source):
    //  - OWNED (SetWorldSource): the source returns a LinearPtr the
    //    renderer keeps — the host TRANSFERS the world in. The App's
    //    form.
    //  - BORROWED (SetBorrowedWorld): the host KEEPS owning + mutating
    //    the world and lends the raw pointer — the editor's form: its
    //    editing systems all dereference their own world; edits show up
    //    per frame because it is the SAME object. The host must keep
    //    the world alive across every rendered frame (stop or relaunch
    //    the renderer before the world dies).
    using WorldSource = std::function<tour::LinearPtr<tour::World>(smvk::ResourceManager& ctx,
                                                                   smvk::OverlayVfs& contentVfs)>;
    void SetWorldSource(WorldSource source) {
        m_worldSource = std::move(source);
    }
    // The borrowed form above (mutually exclusive with a set source; the
    // last one installed wins — an unset source + a null borrowed world
    // fails onAttach with an error, same as before).
    void SetBorrowedWorld(tour::World* world) {
        m_borrowedWorld = world;
        m_worldSource = nullptr;
    }

    // Texture streamer for the world's v4 texture tails (see
    // Engine/Renderer/texture_streamer.h): null until Initialize creates
    // it (before the world source runs) and when streaming is disabled.
    // The host's world source reads it to register pak digest textures
    // for demand upgrades; pak blobs without digests stay full-resident
    // (the pre-v4 behavior).
    tour::TextureStreamer* GetTextureStreamer() const {
        return m_textureStreamer.get();
    }
    // Active GI permutation variant based on loaded GI assets
    [[nodiscard]] GIVariant GetActiveGIVariant() const {
        // Priority: Volumes > Regular > None. The convex GI volumes
        // carry the baked ambient over the sky base (the legacy octree
        // underneath is RETIRED — deleted with the .sggi runtime; the
        // GI_VOLUMES shader handles the uncovered fade via the sky).
        if (GiVolumesActive()) {
            return GIVariant::Volumes;
        }
        if (RegActive()) {
            return GIVariant::Regular;
        }
        return GIVariant::None;
    }
    // Selects the direct-path lit program for a material.
    //
    // Uses the active GI variant's program, falling back to the base program.
    // For non-layered materials (layerMaterials.w <= 1), substitutes the
    // standard-material twin when available. Layered materials or missing
    // twins retain the original monolithic program as a safe fallback.
    //
    // Mirrors the filtered path's GfxRenderer::FilteredProgramGi and
    // GfxRenderer::FilteredLitProgram selection logic.
    // ProjectLit materials (World::ShaderFamilyOf) first take the SAME
    // chain over the project family's twins (design §9: the same hook
    // code on every leg).
    [[nodiscard]] smvk::ShaderProgram& MainLitProgramFor(uint32_t materialId);
    // Specialized twin of a lit GI program (a spec constant flipped to 1 on
    // the fragment stage), built once and cached per (variant, gv, stdTwin).
    // Only ever forged when the matching diagnostic pin is armed — the
    // timing pipelines never mint these PSOs.
    [[nodiscard]] smvk::ShaderProgram& SpecProgramFor(const smvk::ShaderProgram& base,
                                                      uint32_t specId,
                                                      uint32_t specId2,
                                                      uint32_t specId3,
                                                      uint32_t gv,
                                                      bool stdTwin);
    // Single cache for all spec-constant combinations (keyed by the packed
    // spec IDs + gv + stdTwin), so diagnostics compose (e.g. fixed-envVis +
    // export) instead of silently dropping one flag.
    std::unordered_map<uint64_t, smvk::ShaderProgram> m_specCache;
    // The family consult every lit leg shares: true only when the
    // material's family is ProjectLit AND the family programs loaded.
    // A ProjectLit material with no loaded family reports ONCE (a loud
    // fallback diagnostic — the effect never silently drops to the
    // stock hooks) and renders StandardLit.
    [[nodiscard]] bool MaterialUsesProjectLit(uint32_t materialId);
    // ---- the SHADER HOT-RELOAD consumer leg (Utils/shader_hot_reload.h) --
    // Which changed .spv paths the LIVE SWAP covers: the scene lighting
    // set (default.vert + every default_lit variant + the project family)
    // and the GPU-driven legs (gfxfiltered.vert, the mesh MS + the
    // gfxmesh_lit/gfxmesh_project_lit FS set). Everything else — the
    // debug/shadow/gbuffer/SSR FS sets, the gfx compute chain, the
    // rendergraph builders' own modules — keeps serving its
    // last-known-good modules (their rebuild legs are documented
    // follow-ups; the last-known-good contract holds either way).
    // Public static for the regression test (test_shader_hot_reload).
    [[nodiscard]] static bool LiveSwapCovers(std::string_view spvPath);
    // The frame-boundary swap: rebuilds every covered module whose bytes
    // moved (a failed read keeps that module's last-known-good), re-forges
    // the dependent programs, re-feeds + rebuilds the GfxRenderer legs,
    // and retires the old modules + their cached pipelines behind the
    // in-flight frames. Returns true when anything moved.
    bool ReloadLitShaders(const std::vector<std::string>& recompiled);
    // THE PER-BUILDER LEG (the item-15 completion): swap every owned
    // rendergraph builder's shader modules at the same frame boundary —
    // the same fresh-first/last-known-good discipline, one
    // ReloadShaders per builder (Rendergraph/ShaderSwap.h). Runs on
    // EVERY recompiled change set (the builders also consume lit-family
    // modules: ForwardPlus's depth VS is default.vert, bloom/DOF ride
    // tonemap.vert), so a per-path gate would under-cover. Returns true
    // when anything moved.
    bool ReloadBuilderShaders();
    // The shared retirement tail (RenderGraph::RetireShaderModule evicts
    // every stale cache entry + defers the VkPipeline destroys behind the
    // in-flight frames; the module destroys ride the same queue).
    void RetireShaderModules(const std::vector<smvk::ShaderModuleHandle>& old);
    // Re-forges the direct-leg lit programs from the CURRENT module
    // Holders (idempotent; skips pairs whose modules are missing).
    void ForgeLitPrograms();
    // The GfxRenderer shader-module feed (ConfigureFrag/Sg/Gi/Std/A2C/
    // Project*): the onAttach path and the hot swap share it.
    void FeedGfxRendererShaderModules();

    // One-shot capture readback (TOURMALINE_CAPTURE): the last rendered
    // frame's TonemapCapture wrote m_captureImage and the submit landed
    // — onUpdate polls this at the next frame's top (before the host's
    // acquire); it stalls (device idle) and exports the PNG only on the
    // pending frame.
    void PollCaptureReadback();
    // Offline probes use a linear float target before bloom, exposure and display mapping.
    void SetProbeSweepKey(uint8_t key) {
        m_probeSweepKey = key;
    }
    void QueueRadianceCapture(std::string path) {
        if (path.empty() || m_captureQueued || m_captureReadbackPending ||
            m_snapshotSequence.Enabled())
            throw std::logic_error("radiance capture requires an exclusive capture target");
        m_radiancePath = std::move(path);
        m_captureQueued = true;
    }
    // Only a host that guarantees FinishSnapshotSequence may defer a benchmark PNG.
    void DeferBenchmarkCapture() {
        m_deferBenchmarkCapture = true;
    }
    // Optional logical state exported by a BYOC host or an allocator-aware
    // provider. Never dumps/executes the game's code or raw pointer memory.
    void SetSnapshotStateExtension(std::function<tour::Json()> provider) {
        m_snapshotStateExtension = std::move(provider);
    }
    // Game-code-agnostic snapshot export: a PNG for each simulation tick
    // with keyframe/delta scene state, RNG stream state and input events.
    bool ConfigureSnapshotSequence(const std::filesystem::path& directory,
                                   uint32_t interval,
                                   uint32_t count,
                                   const std::string& sequenceId,
                                   tour::Json provenance,
                                   bool scopedCapture,
                                   bool rawOutput,
                                   std::string& error);
    [[nodiscard]] const std::string& SnapshotSequenceError() const {
        return m_snapshotError;
    }
    // Flushes the LAST submitted image before App detaches the renderer.
    std::string FinishSnapshotSequence();
    // Direct debug-view selection (the F1..F6/F9..F11 keys, the Debug
    // tab's view combo, the editor): a direct selection TAKES OVER —
    // the cycled overlay views (the GI debug views R/F8, the DS
    // visualizers Y) render through the lit fragment shader and would
    // otherwise keep masking the freshly selected view (F8 ->
    // irradiance, then F1 still showed irradiance: m_debugView was Lit
    // but m_giDebug stayed 1). Clears the overlays; selecting Lit
    // through this path returns to the full PBR reference. The
    // env-parse pin (TOURMALINE_DEBUGVIEW) assigns the member raw —
    // startup, no overlays exist yet.
    void SetMeshletPalette(int palette) {
        m_debugMeshletMode = palette >= 0 && palette <= 2 ? palette : 0;
    }
    void SetDebugView(ViewMode v) {
        m_debugView = v;
        m_giDebug = 0;
        m_godraysDebug = 0;
#if defined(DS_DEBUG_VIZ)
        m_dsDebugMode = DsDebugViz::Off;
#endif
    }
    // Camera inspection and placement coverage are session controls. Leave
    // authored sun, GI and quality settings intact when returning to Lit.
    struct RayInspectionState {
        int view;
        bool active, failed, fallback, loaded;
        ray_hulls::Stats stats;
        ray_hulls::Plan plan;
        uint64_t generation;
        uint64_t groundGeneration;
        uint32_t groundTriangles;
        bool groundStale, groundFailed;
    };
    // Authoring tools publish completed assets between frames. Failed
    // replacements preserve both the current allocation and generation.
    bool InstallPlacementHulls(std::span<const uint8_t> bytes);
    bool InstallRayGround(std::shared_ptr<const ray_hulls::GroundPage> page);
    void SetRayInspection(int view, bool hulls) {
        if (view >= 0 && view <= kRayRaster) {
            SetDebugView(ViewMode::RayWorld);
            m_rayCameraMode = view;
        } else if (m_debugView == ViewMode::RayWorld) {
            SetDebugView(ViewMode::Lit);
        }
        m_hullsEnabled = hulls;
    }
    RayInspectionState RayInspectionStatus() const {
        const bool camera = m_debugView == ViewMode::RayWorld;
        const bool active = RayRaster() ? m_resources.rayProxyProgram.shaderCount == 2
                            : camera    ? ContactShadowsActive() && RayTracedSunShadowsActive()
                                        : m_context && m_context->RayTracingWorldReady() &&
                                              (m_rayTracedSunShadowsEnabled || LiveDdgiRequested());
        return {camera ? m_rayCameraMode : -1,
                active,
                m_hullsEnabled && m_hullsFailed,
                RayCamera() && m_rayCameraFallback,
                m_hullGeneration != 0,
                m_hullStats,
                m_hullPlan,
                m_hullGeneration,
                m_rayGroundRevision,
                m_rayGroundTriangles,
                m_rayGroundStale,
                m_rayGroundFailed};
    }
    // The GI debug views (R/F8) render through the LIT shader: callers
    // activating one (the cycle keybinds, the combo) snap the base view
    // to Lit or the overlay is invisible under a flat mode.
    void SetGiDebug(int d) {
        m_giDebug = d ? 1 : 0;
    }
    // F8/R: cycle the GI debug views of the SELECTED GI source. Baked-family
    // modes cycle the baked flat views (m_giDebug 1..7, back to off); DDGI
    // cycles its probe views. Sky IBL and Off have no GI debug views.
    void CycleGiDebugView() {
        // Keep the baked-source debug cycle accessible in automatic mode.
        const bool nearDebug = m_ambientMode == AmbientMode::All && DdgiRequested() &&
                               (DdgiActive() || BakedDdgiAvailable()) && !m_giDebug;
        switch (nearDebug ? AmbientMode::Ddgi : m_ambientMode) {
        case AmbientMode::Ddgi:
        case AmbientMode::DdgiHybrid:
            if (m_debugView == ViewMode::DdgiIrradiance)
                m_debugView = ViewMode::DdgiCascades;
            else if (nearDebug &&
                     (m_debugView == ViewMode::DdgiBakedOnly ||
                      (m_debugView == ViewMode::DdgiCascades && !BakedDdgiAvailable()))) {
                m_debugView = ViewMode::Lit;
                m_giDebug = 1;
                return;
            } else if (m_debugView == ViewMode::DdgiCascades)
                m_debugView = BakedDdgiAvailable() ? ViewMode::DdgiBakedIrradiance : ViewMode::Lit;
            else if (m_debugView == ViewMode::DdgiBakedIrradiance)
                m_debugView = ViewMode::DdgiBakedOnly;
            else if (m_debugView == ViewMode::DdgiBakedOnly)
                m_debugView = ViewMode::Lit;
            else
                m_debugView = ViewMode::DdgiIrradiance;
            m_giDebug = 0;
            break;
        case AmbientMode::DdgiBaked:
            // Baked-only: cycle the baked-page views (no live cascades).
            if (m_debugView == ViewMode::DdgiBakedIrradiance)
                m_debugView = ViewMode::DdgiBakedOnly;
            else if (m_debugView == ViewMode::DdgiBakedOnly)
                m_debugView = ViewMode::Lit;
            else
                m_debugView = ViewMode::DdgiBakedIrradiance;
            m_giDebug = 0;
            break;
        case AmbientMode::All:
        case AmbientMode::Baked:
        case AmbientMode::Probes:
            m_giDebug = (m_giDebug + 1) % 8;
            if (m_giDebug != 0)
                m_debugView = ViewMode::Lit;
            break;
        default: // SkyIbl / Off: nothing to debug.
            break;
        }
    }
    // Editor-only selection adornment for the borrowed-world WYSIWYG
    // renderer. UINT32_MAX disables it (also the standalone App default).
    // WorldRenderer owns the OBB line pass so it uses the SAME camera,
    // world transforms and color target as the shaded scene.
    void SetSelectedNode(uint32_t node) {
        m_selectedNode = node;
    }
    // The editor's Lighting preview opts into the existing, depth-tested
    // cubemap mirror spheres without changing the App's default-off view.
    void SetCubemapProbePreview(bool enabled) {
        m_cubemapShowBalls = enabled;
    }
    // A borrowed world can change between presentations. Repack once, after
    // edits are applied, without re-seeding any authored sky settings.
    void InvalidateSceneLights() {
        m_lightsDirty = true;
    }
#if defined(DS_DEBUG_VIZ)
    void SetDsTileObserver(DsTileObserver* observer, uint32_t node = UINT32_MAX);
    // Host-controlled diagnostics for the borrowed-world editor preview.
    // The costly phase-2/3/4 instrumentation is still build-gated; with
    // mode Off it remains dormant. Keep the sorted-light index contract.
    void SetDsDebugVisualization(DsDebugViz mode,
                                 bool overlay,
                                 int countCeil,
                                 int sortedLightIndex) {
        m_dsDebugMode = mode;
        m_dsDebugOverlay = overlay;
        m_dsDebugCountCeil = std::clamp(countCeil, 1, int(smvk::kDsMaxLightsPerTile));
        m_dsDebugLight = std::max(0, sortedLightIndex);
        if (mode != DsDebugViz::Off) {
            m_debugView = ViewMode::Lit;
            m_giDebug = 0;
        }
    }
#endif

    void SetAmbientMode(AmbientMode m) {
        m_ambientMode = m;
    }
    AmbientMode GetAmbientMode() const {
        return m_ambientMode;
    }
    // The last recorded graph may fall back from the requested AA mode.
    AaMode LastFrameAaMode() const {
        return m_lastFrameAaMode;
    }
    void SetAaMode(AaMode m) {
        m_aaMode = m;
    }
    void SetWireframe(bool v) {
        m_wireframe = v;
    }
    void PushVolumetricEnv(const tour::SceneEnv& env) {
        const bool volTier = env.fogQuality == 2 && env.volumetrics > 0.0f;
        // Fog defaults OFF regardless of the authored tier (the medium
        // volumetric isn't engaging correctly by default). The authored
        // settings below still seed the knobs so a UI opt-in (or
        // TOURMALINE_VOLUMETRIC=1) has values to use.
        m_volumetricEnabled = false;
        if (volTier) {
            m_volumetricIntensity = env.volumetrics;
            m_volumetricSteps = int(env.volumetricSteps);
            m_volumetricMaxDistance = env.volumetricMaxDistance;
            m_volumetricDensity = env.volumetricDensity;
            m_volumetricAnisotropy = env.volumetricAnisotropy;
            m_volumetricSun = env.volumetricSun;
            m_volumetricGi = env.volumetricGi;
            m_volumetricUseGi = env.volumetricUseGi;
            m_volumetricUseSun = env.volumetricUseSun;
            m_volumetricJitter = env.volumetricJitter;
            m_volumetricHeightFalloff = env.volumetricHeightFalloff;
            m_volumetricHeightBase = env.volumetricHeightBase;
            m_volumetricQuality = smvk::VolumetricQuality::Custom;
        }
    }
    // Headless volumetric pins (the Configure snapshot): the AGENTS.md
    // contract is "scene fog settings lose" — the scene seed above would
    // otherwise stomp a headless force-on at every scene load/rebind, so
    // the pins re-apply after the seed (and at startup Configure). The UI
    // panel stays live afterwards.
    void ApplyHeadlessVolumetricOverrides();
    // Postfx look seed from the RENDER SETTINGS (the split look — see
    // ::tour::SceneRenderSettings). The env block still contributes its
    // "exposure" row (the editor VIEWPORT brightness multiplier — an
    // environment-authored value, folded as EV below); everything else
    // look-related reads the render settings. Runs once per scene
    // load/rebind; the panels/keys stay live afterwards (the volumetric
    // contract). Headless TOURMALINE_* pins win over the seed (see
    // ApplyHeadlessPostfxOverrides). LOOK ONLY by design: the quality/
    // renderer knobs (the GI/ambient source, the per-source opt-ins,
    // probe pre-mix, EVSM) are HOST-OWNED session state — the editor's
    // PushRenderQuality prefs, the App's panels/keys, the TOURMALINE_*
    // pins — and never scene content (see RenderQualityConfig).
    void PushPostfxEnv(const ::tour::SceneRenderSettings& r,
                       const tour::SceneEnv& env,
                       bool applyAa = true) {
        m_bloomEnabled = r.bloomEnabled;
        m_bloomIntensity = std::clamp(r.bloomIntensity, 0.0f, 2.0f);
        m_bloomThreshold = std::max(r.bloomThreshold, 0.0f);
        m_tonemapMode = std::min(r.tonemapMode, 3u);
        m_autoExposureEnabled = r.autoExposure;
        m_manualExposure = std::clamp(r.manualExposure, 0.00001f, 0.05f);
        // EV bias + the editor VIEWPORT exposure row folded together: the
        // env's "exposure" (0.1..4 slider, serialized at floats[10]) is a
        // plain brightness multiplier. Fold it as log2 (stops): 1.0 =
        // neutral (log2(1)=0 — every existing scene renders identically),
        // the slider range is ±2 EV inside the ±4 clamp.
        const float viewportEv = env.exposure > 0.0f ? std::log2(env.exposure) : 0.0f;
        m_exposureEvBias = std::clamp(r.exposureEvBias + viewportEv, -4.0f, 4.0f);
        m_exposureSpeedToDark = std::max(r.exposureSpeedToDark, 0.01f);
        m_exposureSpeedToBright = std::max(r.exposureSpeedToBright, 0.01f);
        m_exposureMin = std::max(r.exposureMin, 0.000001f);
        m_exposureMax = std::min(std::max(r.exposureMax, m_exposureMin), 1.0f);
        m_aoMode = static_cast<AoMode>(std::clamp(r.aoMode, 0, 2));
        m_ssaoRadius = std::clamp(r.aoRadius, 0.05f, 2.0f);
        m_ssaoBias = std::clamp(r.aoBias, 0.0f, 0.1f);
        m_ssaoIntensity = std::clamp(r.aoIntensity, 0.0f, 2.0f);
        m_ssaoMaxDistance = std::clamp(r.aoMaxDistance, 2.0f, 100.0f);
        m_ssaoSamples = std::clamp(r.aoSsaoSamples, 1, 32);
        m_ssaoBlurSharpness = std::clamp(r.aoBlurSharpness, 0.0f, 32.0f);
        m_saoSamples = std::clamp(r.aoSaoSamples, 1, 32);
        m_saoSpiralTurns = std::clamp(r.aoSaoSpiralTurns, 1, 16);
        m_ssrEnabled = r.ssrEnabled;
        m_ssrIntensity = std::clamp(r.ssrIntensity, 0.0f, 4.0f);
        m_motionBlurEnabled = r.motionBlurEnabled;
        m_dofEnabled = r.dofEnabled;
        // A live edit to another property must preserve the session's AA override.
        if (applyAa)
            m_aaMode = static_cast<AaMode>(std::clamp(r.aaMode, 0, 4));
        m_cubemapEnabled = r.cubemapEnabled;
        m_cubemapIntensity = std::clamp(r.cubemapIntensity, 0.0f, 4.0f);
    }
    // RENDER QUALITY push (host-owned): the same members the App's
    // GI/shadow panels and the N key drive. The editor applies its
    // stored prefs after the WYSIWYG attach (AFTER the GI loaders —
    // they flip the per-source opt-ins ON for baked content, the
    // prefs win) and live per panel edit. Idempotent per frame by
    // construction (plain member writes + the early-out setters), so
    // the per-panel-frame call is free.
    void PushGiPreset(const RenderQualityConfig& q) {
        m_ddgiPolicy = q.ddgiPolicy;
        m_ambientMode = AmbientModeFromQuality(q.giMode);
        m_giIntensity = std::clamp(q.giIntensity, 0.0f, 2.0f);
        m_lmEnabled = q.lightmapsEnabled;
        m_regEnabled = q.regProbesEnabled;
        m_giVolumesEnabled = q.giVolumesEnabled;
    }
    void PushRenderQuality(const RenderQualityConfig& q) {
        PushGiPreset(q);
        m_probePremixEnabled = q.probePremixEnabled;
        m_evsmEnabled = q.evsmEnabled;
        m_evsmSoftness = std::max(q.evsmSoftness, 0.0f);
        m_evsmDirTileLimit = q.evsmDirTileLimit;
        m_evsmLocalTileLimit = q.evsmLocalTileLimit;
        // Display.
        m_renderScale = std::clamp(q.renderScale, 0.25f, 2.0f);
        m_dlssMode = q.dlssMode;
        m_transparentMode = q.transparentMode;
        SetTextureFiltering(q.textureFiltering); // early-outs when same
        // Cascades.
        m_shadowMaps = q.shadowMaps;
        SetShadowPageWidth(q.shadowPageMetres);
        m_cascadeResolution = std::clamp(q.cascadeResolution, 512u, 4096u);
        m_cascadeLambda = std::clamp(q.cascadeLambda, 0.0f, 1.0f);
        m_sdsmEnabled = q.sdsmEnabled;
        m_cascadeMaxDistance = std::max(q.cascadeMaxDistance, 0.0f);
        m_cascadeDepthBiasScale = std::max(q.cascadeDepthBiasScale, 0.0f);
        m_cascadeNormalBiasScale = std::max(q.cascadeNormalBiasScale, 0.0f);
        // Local-light shadow budgets.
        m_spotShadowsEnabled = q.spotShadowsEnabled;
        m_spotShadowMax = std::clamp(q.spotShadowMax, 0, int(smvk::kMaxSpotShadows));
        m_spotShadowMaxDistance = std::max(q.spotShadowMaxDistance, 1.0f);
        m_pointShadowsEnabled = q.pointShadowsEnabled;
        m_pointShadowMax = std::clamp(q.pointShadowMax, 0, int(smvk::kMaxPointShadowLights));
        m_pointShadowMaxDistance = std::max(q.pointShadowMaxDistance, 1.0f);
        // EVSM extras.
        m_evsmPipeline = q.evsmPipeline;
        m_evsmSpotLightSize = std::max(q.evsmSpotLightSize, 0.0f);
        // Sun contact shadows.
        m_contactShadowsEnabled = q.contactShadowsEnabled;
        m_contactShadowMaxDistance = std::clamp(q.contactShadowMaxDistance, 0.05f, 2.0f);
        m_contactShadowThickness = std::clamp(q.contactShadowThickness, 0.005f, 0.2f);
        m_contactShadowStartBias = std::clamp(q.contactShadowStartBias, 0.0f, 0.05f);
        m_contactShadowSteps = std::clamp(q.contactShadowSteps, 4, 32);
        m_contactShadowResolutionDivisor = (q.contactShadowResolutionDivisor == 1) ? 1 : 2;
        m_rayTracedSunShadowsEnabled = q.rayTracedSunShadowsEnabled;
        m_opacityMicromapsEnabled = q.opacityMicromapsEnabled;
        m_rayTracedSunShadowDistance = std::clamp(q.rayTracedSunShadowDistance, 1.0f, 2000.0f);
        m_rayTracedSunShadowBias = std::clamp(q.rayTracedSunShadowBias, 0.001f, 0.2f);
        m_rayTracedSunShadowResolutionDivisor =
            (q.rayTracedSunShadowResolutionDivisor == 1) ? 1 : 2;
        // Diffuse SSGI.
        m_ssgiDiffuseEnabled = q.ssgiDiffuseEnabled;
        m_ssgiDiffuseIntensity = std::clamp(q.ssgiDiffuseIntensity, 0.0f, 4.0f);
        m_ssgiDiffuseMaxDistance = std::clamp(q.ssgiDiffuseMaxDistance, 0.5f, 50.0f);
        m_ssgiDiffuseThickness = std::clamp(q.ssgiDiffuseThickness, 0.01f, 2.0f);
        m_ssgiDiffuseTemporalBlend = std::clamp(q.ssgiDiffuseTemporalBlend, 0.0f, 0.98f);
        m_ssgiDiffuseBlurSharpness = std::max(q.ssgiDiffuseBlurSharpness, 0.0f);
        m_ssgiDiffuseMaxIntersections = std::clamp(q.ssgiDiffuseMaxIntersections, 4, 128);
        m_ssgiDiffuseTaaEnabled = q.ssgiDiffuseTaaEnabled;
        // SSR detail.
        m_ssrSteps = std::clamp(q.ssrSteps, 1, 128);
        m_ssrRefineSteps = std::clamp(q.ssrRefineSteps, 0, 8);
        m_ssrMaxDistance = std::max(q.ssrMaxDistance, 1.0f);
        m_ssrThickness = std::clamp(q.ssrThickness, 0.01f, 2.0f);
        m_ssrF0 = std::clamp(q.ssrF0, 0.0f, 1.0f);
        m_ssrBlurSharpness = std::max(q.ssrBlurSharpness, 0.0f);
        m_ssrBlurMode = std::clamp(q.ssrBlurMode, 0, 1);
        // Cubemap IBL detail.
        m_cubemapLodBias = std::clamp(q.cubemapLodBias, -2.0f, 4.0f);
        m_cubemapStreamBudget = std::clamp(q.cubemapStreamBudget, 0u, 64u);
        // Motion blur / DOF detail.
        m_motionBlurSamples = std::clamp(q.motionBlurSamples, 1, 32);
        m_motionBlurMaxRadius = std::max(q.motionBlurMaxRadius, 0.0f);
        m_motionBlurStrength = std::clamp(q.motionBlurStrength, 0.0f, 2.0f);
        m_motionBlurTileDilation = q.motionBlurTileDilation;
        m_dofHqBokeh = q.dofHqBokeh;
        m_dofFocusDistance = std::max(q.dofFocusDistance, 0.1f);
        m_dofFocusRange = std::max(q.dofFocusRange, 0.0f);
        m_dofMaxRadius = std::max(q.dofMaxRadius, 0.0f);
        m_dofBokehMaxRadius = std::max(q.dofBokehMaxRadius, 0.0f);
        m_dofHighlightBoost = std::max(q.dofHighlightBoost, 1.0f);
        m_dofHighlightThreshold = std::max(q.dofHighlightThreshold, 0.0f);
    }
    // Headless postfx pins (the Configure snapshot): same "scene settings
    // lose" contract as the volumetric ones — called at startup Configure
    // AND after the per-scene PushPostfxEnv seed (scene load/rebind would
    // otherwise stomp a headless pin).
    void ApplyHeadlessPostfxOverrides();

    WorldRendererConfig& Passes() {
        return m_passes;
    }
    // Scene id (host-provided): names the GI bake files (gi/<id>.sggi/
    // .sglm/.regmanifest/.cvmanifest, superseded by the loaded world's
    // Gi bindings) and gates the sponza check-scene extras (preset
    // splats). The pak host passes the pak stem.
    void SetSceneId(const std::string& id) {
        m_sceneId = id;
    }
    // Project root: when the scene lives in a project, the project root
    // mounts into the content VFS below the bundled content/ (project
    // files win on collisions) so project-side cook/bake files
    // (gi/<stem>.*, cubemaps, …) resolve exactly where the cooker wrote
    // them. Empty = no project mount.
    void SetProjectRoot(const std::string& dir) {
        m_projectRoot = dir;
    }
    // --no-vfs: mute the loose VFS discovery mounts (MountContentVfs
    // skips project root + content/), leaving the pak backend mounted
    // by the host as the only scene-content source.
    void SetNoVfs(bool v) {
        m_noVfs = v;
    }
    // Present-mode request: the HOST owns the swapchain — this forwards
    // to it (the pump applies it at the next frame's rebuild check; see
    // App::SetPresentMode / RequestSwapchainRebuild).
    void SetPresentMode(smvk::PresentMode m) {
        m_host.SetPresentMode(m);
    }
    // (Bench freeze (--disable_control) + bench flight (--bench_move)
    // moved to WorldRendererElement: they gate the CAMERA DRIVE, which
    // is the element's. See SetDisableControl/SetBenchMoveSpeed there.)
    // Host-owned demo content (the APP host opts in): seeds the demo
    // particle emitters at init and the sponza preset decal splats at
    // scene load. Default OFF — the renderer never seeds content
    // on its own. Transitional: once decals/particles become world
    // entities this gate dies and the host seeds through the world
    // instead.
    void SetDemoContentEnabled(bool v) {
        m_demoContent = v;
    }
    // Bench determinism: fixed manual exposure (no eye adaptation), so
    // captures from different runs are directly comparable. main.cpp
    // forces this off for --bench; X toggles it back live.
    void SetAutoExposureEnabled(bool v) {
        m_autoExposureEnabled = v;
    }
    // Seed-proof variant for --bench (see m_autoExposurePin): applied in
    // ResolveSceneLights after the seed + headless overrides; the
    // plain setter above does not survive the seed. X still toggles live
    // afterwards.
    void SetAutoExposurePinned(bool v) {
        m_autoExposurePin = v ? 1 : 0;
    }
    // CLI override (main.cpp --no-dlss): force the DLSS mode (Off skips
    // the feature passes entirely). Pairs with
    // smvk::DlssSetStartupEnabled(false), which keeps the Streamline
    // interposer out of the Vulkan call chain for RenderDoc captures.
    void SetDlssMode(smvk::DlssMode mode) {
        m_dlssMode = mode;
    }
    // Cubemap debug view (same modes as the App panel combo + the
    // TOURMALINE_CUBEMAP_DEBUG headless switch): 0 off, 1 raw cubemap
    // (no Fresnel/roughness — which probe serves each pixel), 2 probe
    // blend weight as heat. The frame reads it through FrameUniforms.
    void SetCubemapDebug(int mode) {
        m_cubemapDebug = (mode < 0) ? 0 : ((mode > 2) ? 2 : mode);
    }
    // ---- Runtime renderer settings (the App's debug panel) ----
    // The App drives these through its debug panel. The m_passes
    // SHAPE stays untouched (Configure owns the pipeline shape) — these
    // are the runtime toggles every pass gates on.
    void SetBloomEnabled(bool v) {
        m_bloomEnabled = v;
    }
    bool BloomEnabled() const {
        return m_bloomEnabled;
    }
    void SetMotionBlurEnabled(bool v) {
        m_motionBlurEnabled = v;
    }
    bool MotionBlurEnabled() const {
        return m_cinematicLens ? m_cinematicLens->motionBlur > 0 : m_motionBlurEnabled;
    }
    void SetDofEnabled(bool v) {
        m_dofEnabled = v;
    }
    bool DofEnabled() const {
        return m_cinematicLens ? m_cinematicLens->blurRadius > 0
                               : m_dofEnabled || (m_physicalCamera.enabled && m_useLensFocus);
    }
    void SetSsrEnabled(bool v) {
        m_ssrEnabled = v;
    }
    bool SsrEnabled() const {
        return m_ssrEnabled;
    }
    void SetVolumetricEnabled(bool v) {
        m_volumetricEnabled = v;
    }
    bool VolumetricEnabled() const {
        return m_volumetricEnabled;
    }
    // Match the shader early-out (envZoneFlags bit 1). The global
    // density is resolved separately from local volume overrides.
    [[nodiscard]] bool ZoneVolumetricFogLive() const {
        return m_envTilesPublished && m_envTiles.HasLocalFog();
    }
    // World voxel fields (Engine/WorldFields): renderers/passes needing
    // CPU-side access (e.g. a wind consumer feeding physics) reach the
    // system here; GPU consumers go through FrameUniforms::worldFields +
    // world_field.hlsli instead.
    tour::worldfields::WorldFieldSystem& WorldFields() {
        return m_worldFields;
    }
    const tour::worldfields::WorldFieldSystem& WorldFields() const {
        return m_worldFields;
    }
    // The World Map's fog heat layer evaluates the engine's PROCEDURAL
    // fog reference; that evaluation is only truthful while the fog
    // field's installed brick source IS that reference (a cooked or
    // alternate source would make the layer a lie, so the UI disables
    // it). These expose exactly the two pieces the layer needs without
    // leaking the source object itself.
    bool FogFieldUsesProceduralReference() const;
    static float ProceduralFogDensity01(glm::vec3 p);
    // The renderer hosts exactly one runtime World and one active authored
    // Map. WorldId names the spatial distribution, NOT another World.
    // The host must install its borrowed SceneTileProvider on this partition
    // after renderer attachment, and detach before provider destruction.
    void SetActiveMapId(tour::worldpartition::WorldId id) {
        m_activeMapId = id;
    }
    tour::worldpartition::WorldId ActiveMapId() const {
        return m_activeMapId;
    }
    tour::worldpartition::WorldPartition& StreamingPartition() {
        return m_worldPartition;
    }
    // The application host (never the renderer) owns pak discovery and
    // supplies immutable cooked metadata plus a thread-safe page reader.
    // Request callback runs off the render thread; completions are adopted
    // at the next WorldPartition frame publication point.
    using EnvPageReader =
        std::function<bool(tour::worldpartition::WorldSubcellKey, std::vector<uint32_t>&)>;
    bool InstallCookedEnvironment(tour::worldpartition::WorldId world,
                                  glm::vec2 gridMin,
                                  uint32_t dimX,
                                  uint32_t dimZ,
                                  const tour::worldpartition::EnvTileRecord* records,
                                  const smvk::envzones::EnvZoneGpu* shapes,
                                  uint32_t recordCount,
                                  const uint32_t* farCandidates,
                                  uint32_t farCount,
                                  EnvPageReader reader);

    void SetMapStreamingRadius(double metres) {
        if (std::isfinite(metres) && metres >= 0.0)
            m_mapStreamingRadius = metres;
    }
    void SetSkydomeEnabled(bool v) {
        m_skyEnabled = v;
    }
    bool SkydomeEnabled() const {
        return m_skyEnabled;
    }

  protected:
    // Host (the App this renderer rides on): the frame-sync owner
    // (context + swapchain) and the bench budget the [perf] split keys
    // on. Borrowed — the element (which owns this renderer) is added to
    // the host's stack and detached before teardown. NO Input here: the
    // element owns the input and drives the camera; this class never
    // polls it (the gamepad widgets below read m_inputUi, a UI-config
    // back-pointer the element installs).
    tour::App& m_host;
    WorldRenderTimingMailbox m_timingMailbox;
    WorldRenderTiming m_renderTiming{};
    // Borrowed graphics members (onAttach resolves them off the host —
    // they exist by then). The rendergraph + world below are the
    // ELEMENT's own (its passes record into its own graph; the world
    // arrives through the host's WorldSource).
    smvk::ResourceManager* m_context = nullptr;
    smvk::Swapchain* m_swapchain = nullptr;
    tour::LinearPtr<smvk::RenderGraph> m_rendergraph;
    // The WORLD the frame reads (owned OR borrowed — see the WORLD
    // SOURCE contract): owned = the moved-in source result (below),
    // borrowed = the host's live pointer (kept alive by the host).
    tour::World* m_world = nullptr;
    // Persistent, per-flight scene database — no render consumer yet.
    // Separate opt-in vegetation path: never overrides the GPU-scene
    // validation culler or the renderer's normal scene draw list.
    struct TerrainPlacementLayer;
    std::vector<std::unique_ptr<TerrainPlacementLayer>> m_terrainPlacementLayers;
    void LoadTerrainPlacement();

  public:
    static constexpr uint32_t MaxPlacementLayers = 8;
    static constexpr uint32_t MaxPlacementTiles = 128;

  private:
    struct PlacementBinding {
        tour::PlacementWorldRuntime* runtime = nullptr;
        tour::PlacementStreamProvider provider;
        std::array<tour::PlacementIndirectCmd, 3 * 8> seeds{}; // Near, reduced and octahedral
        uint32_t seedCount = 0;
        uint32_t material = UINT32_MAX;
        float radius = 64.f;
        bool ready = false;
        bool casts = false;
        uint32_t mirrorSlice = UINT32_MAX;
    };
    // Stable storage for WorldPartition provider pointers across registrations.
    std::array<PlacementBinding, MaxPlacementLayers> m_placementBindings{};
    size_t m_bindingCount = 0;
    bool m_placementAttached = false;
    std::span<PlacementBinding> PlacementLayers() {
        return {m_placementBindings.data(), m_bindingCount};
    }
    tour::PlacementDrawPrograms* m_gpuPlacementDraw = nullptr;
    tour::PlacementDrawPrograms m_placementSurfaceDraw;
    // Shading debug-view twins for the procedural draw paths (placement
    // instanced + mesh particles): the procedural VS paired with the shared
    // debug FS module (m_resources.debugFsModules), plus a wireframe twin
    // over the shared wire FS (default_wire consumes only SV_Position, so it
    // links with either procedural VS). Built lazily in RenderFrame once the
    // procedural VS module and the view's FS module are both loaded; a
    // missing FS keeps the slot shaderCount 0 and the view falls back to the
    // lit/surface program at record time. Mirrors m_gpuSceneTaskDebugPrograms.
    std::array<smvk::ShaderProgram, size_t(DebugFs::Count)> m_placementDebugPrograms{};
    std::array<smvk::ShaderProgram, size_t(DebugFs::Count)> m_meshParticleDebugPrograms{};
    smvk::ShaderProgram m_placementWireProgram{};
    smvk::ShaderProgram m_meshParticleWireProgram{};
    // Placement-only identity-view programs (placement VS + a placement-ID
    // debug FS): Ecotopes colors by prototype/species palette, RandomId by
    // the per-instance stableLow hash. NOT part of DebugFs (the scene's
    // default.vert carries no placement id, so these FSs only pair with the
    // placement VS). Modules + programs built lazily in RenderFrame.
    smvk::Holder<smvk::ShaderModuleHandle> m_placementEcotopeFsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_placementRandomIdFsModule;
    smvk::ShaderProgram m_placementEcotopeProgram{};
    smvk::ShaderProgram m_placementRandomIdProgram{};
    smvk::LogicalBufferHandle m_gpuPlacementViewLogical{};
    uint64_t m_gpuPlacementTerrainRevision = 0;
    bool m_gpuPlacementReady = false;
    // Baked placement (the authored PointInstancer cloud): a static, host-
    // owned runtime fed the pre-bucketed tiles + resolved proto geometry.
    // No terrain deps / regeneration — the renderer only uploads resident
    // tiles and drives the per-tile PR03 chain + draw loop. A vector: one
    // runtime per prespecified baked placement cloud (each .geometry family
    // that carried a PointInstancer).
    struct BakedPlacementInstance {
        std::unique_ptr<tour::BakedPlacementRuntime> runtime;
        float interestRadius = 64.0f;
    };
    std::vector<BakedPlacementInstance> m_bakedPlacementInstances;
    bool m_bakedPlacementReady = false;
    tour::gpu_scene::RenderDatabase m_gpuSceneDatabase;
    tour::gpu_scene::TextureFootprints m_textureFootprints;
    tour::gpu_scene::WorldSynchronizer m_gpuSceneSync;
    tour::gpu_scene::Uploader m_gpuSceneUploader;
    tour::gpu_scene::IndexedGeometryPublisher m_gpuSceneIndexedGeometry;
    tour::gpu_scene::PersistentGeometryRegistry m_gpuScenePersistentRegistry;
    tour::gpu_scene::PersistentIndexedGeometryPublisher m_gpuScenePersistentGeometry;
    tour::gpu_scene::RasterViewPublisher m_gpuSceneRasterView;
    // Feature-gated CPU/GPU instance visibility parity only. Separate
    // per-flight buffers, never used to create production draw commands.
    tour::gpu_scene::CandidateValidator m_gpuSceneValidator;
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneCullModule{};
    smvk::ShaderProgram m_gpuSceneCullProgram{};
    // Three deterministic verdict-compaction stages (count/prefix/scatter).
    // Only loaded by the explicit GPU-scene validation path.
    std::array<smvk::Holder<smvk::ShaderModuleHandle>, 3> m_gpuSceneCompactModules{};
    std::array<smvk::ShaderProgram, 3> m_gpuSceneCompactPrograms{};
    // Per-flight GPU work generation: resident LOD select, prefix and
    // stable per-submesh expansion. Still validation-only.
    std::array<smvk::Holder<smvk::ShaderModuleHandle>, 3> m_gpuSceneWorkModules{};
    std::array<smvk::ShaderProgram, 3> m_gpuSceneWorkPrograms{};
    // Hierarchical production work prefix (block counts, block bases, add).
    void EnsureGpuSceneWorkScanPrograms();
    bool m_workScanProfileLogged = false;
    std::array<smvk::Holder<smvk::ShaderModuleHandle>, 3> m_gpuSceneWorkScanModules{};
    std::array<smvk::ShaderProgram, 3> m_gpuSceneWorkScanPrograms{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterBuildModule{};
    smvk::ShaderProgram m_gpuSceneRasterBuildProgram{};
    // Compact-meshlet chain (dense candidates -> #301 PSO compaction ->
    // indirect-count bins). Four dedicated kernels + the unchanged #301
    // scan; the three-stage work scan programs are REUSED over the
    // meshlet counts.
    std::array<smvk::Holder<smvk::ShaderModuleHandle>, 4> m_gpuSceneMeshletModules{};
    std::array<smvk::ShaderProgram, 4> m_gpuSceneMeshletPrograms{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuScenePsoScanModule{};
    smvk::ShaderProgram m_gpuScenePsoScanProgram{};
    // Flat multi-view visibility supports both validation and production.
    tour::gpu_scene::GpuVisibilityRuntime m_gpuVisibilityRuntime;
    std::array<smvk::Holder<smvk::ShaderModuleHandle>, 3> m_gpuVisibilityModules{};
    std::array<smvk::ShaderProgram, 3> m_gpuVisibilityPrograms{};
    // P1 fused-expand bridge: per-instance fused verdicts -> dense cull
    // verdicts, feeding the existing compact/work/raster chain (production).
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuVisibilityExpandModule{};
    smvk::ShaderProgram m_gpuVisibilityExpandProgram{};
    // CPU placement selection is reused after upload. GPU scratch is per flight.
    tour::gpu_scene::HierarchySelection m_hierarchySelection{};
    bool m_hierarchyOverflowWarned = false;
    bool m_hierarchyFallbackWarned = false;
    smvk::Holder<smvk::ShaderModuleHandle> m_hierarchyExpandModule{};
    smvk::ShaderProgram m_hierarchyExpandProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_hierarchyInstanceCullModule{};
    smvk::ShaderProgram m_hierarchyInstanceCullProgram{};
    struct HierarchyScratch {
        smvk::Holder<smvk::BufferHandle> ranges, expanded, view;
        smvk::LogicalBufferHandle expandedLogical{}, rangesLogical{};
        size_t rangesCapacity = 0, expandedCapacity = 0;
    };
    std::array<HierarchyScratch, smvk::limits::MaxFramesInFlight> m_hierarchyScratch{};
    uint64_t m_hierarchyExpandedBda = 0;   // per-frame BDA of the expanded instance buffer
    uint32_t m_hierarchyExpandedCount = 0; // per-frame row count of the expanded buffer
    bool m_hierarchyRenderActive = false;  // this frame runs the hierarchy production path

    // When the hierarchy production path owns the draw, the raster/work stages
    // read the transient expanded instance buffer (flat non-cell root rows
    // copied verbatim + composed placement*local cell rows) instead of the
    // persistent flat instance table.
    [[nodiscard]] uint64_t GpuSceneInstanceBda(uint32_t flight) const {
        return m_hierarchyRenderActive
                   ? m_hierarchyExpandedBda
                   : m_gpuSceneUploader.DeviceAddresses(*m_context, flight).instances;
    }
    [[nodiscard]] uint32_t GpuSceneInstanceCount() const {
        return m_hierarchyRenderActive ? m_hierarchyExpandedCount
                                       : m_gpuSceneDatabase.instances.Size();
    }
    // Opt-in GPU Scene task/amplification + mesh raster path.
    // CPU admission keeps the indexed renderer as an all-scene fallback:
    // no partial submesh ownership or double draws.
    tour::gpu_scene::TaskMeshRuntime m_gpuSceneTaskMeshRuntime{};
    std::array<smvk::Holder<smvk::ShaderModuleHandle>, 3> m_gpuSceneTaskComputeModules{};
    std::array<smvk::ShaderProgram, 3> m_gpuSceneTaskComputePrograms{};
    // Candidate E (atomic append) kernels for the task/mesh group producer:
    // the counter clear + the single wave-aggregated append replacing the
    // count -> scan -> scatter chain.
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneTaskAppendModule{};
    smvk::ShaderProgram m_gpuSceneTaskAppendProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneTaskClearModule{};
    smvk::ShaderProgram m_gpuSceneTaskClearProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneTaskAsModule{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneTaskMsModule{};
    smvk::ShaderProgram m_gpuSceneTaskMainProgram{};
    smvk::ShaderProgram m_gpuSceneTaskDepthProgram{};
    smvk::ShaderProgram m_gpuSceneTaskGbufferProgram{};
    smvk::ShaderProgram m_gpuSceneTaskMaskedDepthProgram{};
    smvk::ShaderProgram m_gpuSceneTaskMaskedGbufferProgram{};
    smvk::ShaderProgram m_gpuSceneTaskMaskedA2cProgram{};
    // Flat debug twin of the task/mesh Main program: same AS + MS, but the
    // gfxmesh_debug.frag FS (per-meshlet flat color, no lighting) for the
    // Meshlets (F3) view, so the debug view renders the real GPU Scene cull
    // survivors instead of bypassing the chain.
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneTaskDebugFsModule{};
    smvk::ShaderProgram m_gpuSceneTaskDebugProgram{};
    smvk::ShaderProgram m_gpuSceneIndexedPaletteProgram{};
    // Per-view shading-debug twins of the task/mesh Main program: same AS +
    // MS, but the view's REAL debug FS (default_unlit/cascade/vertexcolor/
    // uv/pom/normals/PBR/...) instead of the lit body — so F2/F4/F6/F9/F10/
    // F11 and the combo views render their readout on the canonical GPU
    // Scene path instead of a silent lit downgrade. Index = DebugFs. A slot
    // whose FS module failed to load stays shaderCount 0 and the view falls
    // back to Lit at record time.
    std::array<smvk::ShaderProgram, size_t(DebugFs::Count)> m_gpuSceneTaskDebugPrograms{};
    bool m_gpuSceneTaskMeshActive = false;
    tour::gpu_scene::TaskMeshDispatchPlan m_gpuSceneTaskMeshPlan{};
    // Cached tight per-instance group bound (TaskMeshInputs::totalGroups):
    // recomputed only when the world topology revision changes (streaming
    // loads/unloads districts), never per frame. See the "tighter per-instance
    // sum" note in gpu_scene_task_mesh_runtime.h.
    uint64_t m_gpuSceneTaskTotalGroups = 0;
    uint64_t m_gpuSceneTaskTotalGroupsRevision = ~uint64_t(0);
    // Tight per-instance group bound (TaskMeshInputs::totalGroups): sum of
    // ceil(clusterCount/32) over every live instance, resolving each
    // instance's mesh -> resident LODs -> submeshes -> gfx cluster count.
    // Cached by m_gpuSceneTaskTotalGroupsRevision. See ComputeTaskMeshTotalGroups.
    uint64_t ComputeTaskMeshTotalGroups(const tour::State& gfx) const;
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneTaskTemporalClearModule{};
    smvk::ShaderProgram m_gpuSceneTaskTemporalClearProgram{};
    tour::gpu_scene::TaskMeshTemporalFrame m_gpuSceneTaskTemporalFrame{};
    bool m_gpuSceneTaskTemporalReady = false;
    // Per-frame compact publication state (the frame's meshlet plan; set
    // when the dense path engages, else the four-bin path runs).
    bool m_gpuSceneMeshletCompactActive = false;
    smvk::BufferHandle m_gpuSceneMeshletCommands{};
    smvk::BufferHandle m_gpuSceneMeshletClassCounts{};
    uint32_t m_gpuSceneMeshletCandidateCapacity = 0;
    uint32_t m_gpuSceneMeshletBinOffsets[4] = {};
    uint32_t m_gpuSceneMeshletBinCapacities[4] = {};
    // The classCounts buffer is DEVICE-read by the indirect-count draws:
    // it needs a rendergraph logical like the command buffer itself.
    std::array<smvk::BufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneMeshletClassCountsBacking{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneMeshletClassCountsLogical{};
    // Per-flight cull-view upload (origin + 6 relative frustum planes) for
    // the candidate scatter's conservative sphere/cone tests.
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuSceneMeshletViewBuffers{};
    // Indexed-meshlet temporal visibility (seed/remainder/Main at cluster
    // granularity). Shares the clear program with task/mesh but keeps its
    // keyed history separate from the task group's visibility mask format.
    bool m_gpuSceneMeshletTemporalActive = false;
    tour::gpu_scene::TaskMeshTemporalFrame m_gpuSceneMeshletTemporalFrame{};
    tour::gpu_scene::CandidateValidator::MeshletCompactPlan m_gpuSceneMeshletPlan{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterVsModule{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterFsModule{};
    smvk::ShaderProgram m_gpuSceneRasterProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterStdFsModule{};
    smvk::ShaderProgram m_gpuSceneRasterStdProgram{};
    bool m_materialTableMayLayer = true;
    // ProjectLit family twin: the SAME indexed raster VS with the
    // project-authored lit FS (gfxmesh_project_lit). Admitted ProjectLit
    // materials bin into classes 4-7 and bind this program for Main shading;
    // depth/G-buffer/motion keep the shared family-agnostic programs.
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterProjectLitFsModule{};
    smvk::ShaderProgram m_gpuSceneRasterProjectLitProgram{};
    // GI-specific lit FS twins for the SAME indexed/task GPU Scene work.
    // The base mesh-lit FS does not sample the scene's baked convex volumes.
    // Index = GIVariant (0 none, 2 regular probes, 3 convex volumes).
    std::array<smvk::Holder<smvk::ShaderModuleHandle>, 4> m_gpuSceneGiFsModules{};
    std::array<smvk::ShaderProgram, 4> m_gpuSceneRasterGiPrograms{};
    std::array<smvk::ShaderProgram, 4> m_gpuSceneTaskGiPrograms{};
    std::array<smvk::Holder<smvk::ShaderModuleHandle>, 4> m_gpuSceneGiA2cFsModules{};
    std::array<smvk::ShaderProgram, 4> m_gpuSceneRasterGiA2cPrograms{};
    std::array<smvk::ShaderProgram, 4> m_gpuSceneTaskGiA2cPrograms{};
    smvk::ShaderProgram m_gpuSceneRasterDepthProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterGbufferFsModule{};
    smvk::ShaderProgram m_gpuSceneRasterGbufferProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterMaskedDepthFsModule{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterMaskedGbufferFsModule{};
    smvk::ShaderProgram m_gpuSceneRasterMaskedDepthProgram{};
    smvk::ShaderProgram m_gpuSceneRasterMaskedGbufferProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterMaskedA2cFsModule{};
    smvk::ShaderProgram m_gpuSceneRasterMaskedA2cProgram{};
    // Independent per-RenderView GPU visibility and indirect shadow work.
    // The main-camera visible list is NOT valid for shadow caster raster.
    std::array<tour::gpu_scene::CandidateValidator, smvk::kMaxCascades>
        m_gpuSceneCascadeValidators{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneShadowVsModule{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneShadowFsModule{};
    smvk::ShaderProgram m_gpuSceneShadowDepthProgram{};
    smvk::ShaderProgram m_gpuSceneShadowMaskedProgram{};
    struct GpuSceneCascadeFlight {
        smvk::Holder<smvk::BufferHandle> viewBuffer{};
        smvk::LogicalBufferHandle viewLogical{};
        smvk::Holder<smvk::BufferHandle> cullViewBuffer{}; // hierarchy instance-cull view
        smvk::BufferHandle indirectBacking{};
        smvk::LogicalBufferHandle indirectLogical{};
        smvk::BufferHandle workBacking{};
        smvk::LogicalBufferHandle workLogical{};
    };
    std::array<std::array<GpuSceneCascadeFlight, smvk::limits::MaxFramesInFlight>,
               smvk::kMaxCascades>
        m_gpuSceneCascadeFlights{};
    // PCF depth survives across frames in the persistent atlas. A tile is
    // reusable only with identical raster, culling and material inputs.
    struct CascadeDepthInputs {
        const tour::World* world = nullptr;
        smvk::ImageHandle atlas{};
        smvk::ShaderModuleHandle vs{}, fs{};
        uint64_t topology = 0, geometry = 0, transforms = 0, instances = 0;
        uint64_t meshes = 0, lods = 0, submeshes = 0;
        uint64_t materials = 0, materialTopology = 0, registry = 0, textures = 0;
        glm::mat4 lightVP{1.0f};
        glm::vec3 eye{}, sun{};
        glm::vec4 depthCull{};
        std::array<glm::vec4, 12> receiverPlanes{};
        uint32_t receiverCount = 0, viewportHeight = 0;
        float lodBudget = 0, density = 0, minTexels = 0, farSplit = 0;
        bool lodEnabled = false;
        bool operator==(const CascadeDepthInputs&) const = default;
    };
    std::array<CascadeDepthInputs, smvk::kMaxCascades> m_cascadeDepthInputs{};
    uint32_t m_validCascadeDepth = 0;
    // A dense cascade can span several independent compute dispatches. Keep
    // scratch alive until its own flight fence, just like the first dispatch.
    struct CascadeOverflowBatch {
        tour::gpu_scene::CandidateValidator validator;
        std::array<GpuSceneCascadeFlight, smvk::limits::MaxFramesInFlight> flights{};
    };
    std::vector<std::unique_ptr<CascadeOverflowBatch>> m_cascadeOverflowBatches;
    // Per-cascade shadow-caster statistics buffers (benchmark): the draw-build
    // atomically accumulates submitted triangles + casters; the CPU zeroes
    // them before each cascade and reads them back for TOURMALINE_SHADOW_CASTERS_DIAG.
    std::array<std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>,
               smvk::kMaxCascades>
        m_shadowStatsBuffers{};
    // Last-frame per-cascade caster statistics (read back before the buffer is
    // cleared each frame; printed by TOURMALINE_SHADOW_CASTERS_DIAG).
    std::array<tour::gpu_scene::ShadowCasterStats, smvk::kMaxCascades> m_shadowStatsLast{};
    // Batched GPU-scene motion vectors: reuses the indexed raster work/
    // instance/indirect streams with a motion VS + FS. The previous-frame
    // transforms + camera-relative view are snapshotted at the end of each
    // frame and uploaded to per-flight buffers (generation-validated, so a
    // recycled instance slot never ghosts motion).
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneMotionVsModule{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneMotionFsModule{};
    smvk::ShaderProgram m_gpuSceneMotionProgram{};
    // Batched motion via the task/mesh path (reuses the task shader + motion
    // FS; the mesh stage emits pos + prevClip). 3 stages: task + mesh + FS.
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneMotionMeshMsModule{};
    smvk::ShaderProgram m_gpuSceneMotionMeshProgram{};
    bool m_gpuSceneMotionMeshAttempted = false;
    smvk::ImageHandle m_pendingMotionDump{};
    void FlushMotionDump();
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuScenePrevTransformBuffers{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuScenePrevTransformLogicals{};
    std::array<size_t, smvk::limits::MaxFramesInFlight> m_gpuScenePrevTransformCapacities{};
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuScenePrevViewBuffers{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuScenePrevViewLogicals{};
    // CPU snapshot of the previous frame's instance transforms + view.
    tour::gpu_scene::GpuScenePrevTransform* m_prevGpuSceneTransforms = nullptr;
    size_t m_prevGpuSceneTransformCapacity = 0;
    uint32_t m_prevGpuSceneTransformCount = 0;
    const tour::World* m_motionSnapshotWorld = nullptr;
    uint64_t m_motionSnapshotTopology = 0;
    uint64_t m_motionSnapshotGlobals = 0;
    uint64_t m_motionSnapshotInstances = 0;
    uint64_t m_motionSnapshotSerial = 0;
    std::array<uint64_t, smvk::limits::MaxFramesInFlight> m_motionUploadedSerial{};
    tour::gpu_scene::RasterViewData m_prevGpuSceneViewData{};
    bool m_prevGpuSceneViewValid = false;
    // Terrain seeds camera motion from opaque depth before mesh replay.
    // Only the opt-in static shortcut can replace replay altogether.
    // See docs/hybrid_motion_vectors.md.
    smvk::Holder<smvk::ShaderModuleHandle> m_motionCameraVsModule{};
    smvk::Holder<smvk::ShaderModuleHandle> m_motionCameraPsModule{};
    smvk::ShaderProgram m_motionCameraProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_ddgiInspectVs{}, m_ddgiInspectPs{};
    smvk::ShaderProgram m_ddgiInspectProgram{};
    bool m_giInspectionEmitted = false;
    // Match the camera by default so clay and its indirect component can be compared.
    float m_giClayEv = 0.f;
    uint64_t m_prevGpuSceneTopologyRevision = ~uint64_t(0);
    // True when the GPU-scene sync reconciled any instance this frame (a
    // transform/material/userdata change). Gates the depth-reconstructed
    // static shortcut. Changed instances still require geometry replay.
    bool m_gpuSceneAnyInstanceChanged = false;
    // The validation-only verdict target is a BDA write. Register its
    // per-flight physical buffer with the rendergraph so compute writes are
    // represented in graph synchronization and not just a raw device address.
    std::array<smvk::BufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneVerdictLogicalBacking{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneVerdictLogical{};
    // P1 flat GPU leaf visibility (validation-only): the fused verdict BDA
    // write is registered with the rendergraph so its compute writes are
    // represented in graph synchronization, mirroring the cull verdict target.
    std::array<smvk::BufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuVisibilityVerdictLogicalBacking{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuVisibilityVerdictLogical{};
    // Canonical source-key admission table (AppArena-owned records). The
    // mixed renderer will use this same mapping for complementary GPU and
    // legacy submission. Until those submission masks are connected, the
    // existing whole-world opt-in guard remains authoritative.
    tour::gpu_scene::CanonicalRasterOwnership m_gpuSceneRasterOwnership;
    tour::gpu_scene::RasterOwnershipEntry* m_gpuSceneRasterEntries = nullptr;
    size_t m_gpuSceneRasterEntryCapacity = 0;
    // Transparent (AlphaMode::Blend) work generated from the canonical
    // ownership snapshot: one entry per admitted transparent source (node +
    // mesh + material). The sorted BLEND pass computes per-frame depth and
    // orders these back-to-front; the legacy transparent leg skips exactly
    // these sources so every transparent surface is submitted once.
    struct GpuSceneTransparentSource {
        ::tour::NodeId node;
        uint32_t meshId;
        uint32_t materialId;
        // Resolved GPU-scene instance identity (for the GPU cull/depth path):
        // the world node -> instance slot/generation, looked up at admission so
        // the GPU shader reads the instance table directly instead of a node map.
        uint32_t instanceSlot = 0;
        uint32_t instanceGeneration = 0;
        // Dense Database.leaves slot the owning instance belongs to (for the
        // broad-phase leaf cull). InvalidIndex = no leaf membership (fail open).
        uint32_t leafSlot = tour::gpu_scene::InvalidIndex;
    };
    static_assert(sizeof(GpuSceneTransparentSource) == 24);
    GpuSceneTransparentSource* m_gpuSceneTransparentSources = nullptr;
    // The front of the snapshot contains bucket-compatible sources. The
    // remaining sorted-only blends fill its unused tail, in drawItems order.
    uint32_t m_sortedOnlyBlendCount = 0;
    struct SortedBlendFlight {
        smvk::Holder<smvk::BufferHandle> commands, work, scratch, overrides;
        smvk::LogicalBufferHandle commandsLogical{}, workLogical{}, scratchLogical{},
            overridesLogical{};
        size_t commandCapacity = 0, workCapacity = 0, scratchBytes = 0, overrideBytes = 0;
    };
    std::array<SortedBlendFlight, smvk::limits::MaxFramesInFlight> m_sortedBlendFlights{};
    struct SortedBlendRun {
        // Keep the pipeline key alongside the range for rebinds.
        uint32_t first, count, material;
        smvk::CullMode cull;
    };
    struct BlendSourceKey {
        const tour::World* world = nullptr;
        uint64_t topology = 0, geometry = 0, transforms = 0, instances = 0;
        uint64_t materials = 0, materialTopology = 0;
        uint32_t count = 0, stream = 0;
        bool operator==(const BlendSourceKey&) const = default;
    };
    BlendSourceKey m_blendSourceKey{};
    SortedBlendRun m_blendRun{};
    smvk::ShaderProgram m_blendOrderProgram;
    smvk::Holder<smvk::ShaderModuleHandle> m_blendOrderModule;
    smvk::Holder<smvk::BufferHandle> m_blendSources;
    smvk::LogicalBufferHandle m_blendSourcesLogical{};
    // Persistent ordinals. Only LOD selection needs the CPU streaming journal.
    std::vector<uint32_t> m_blendLodSources;
    std::function<void()> m_pendingBlendAudit;
    uint32_t m_gpuSceneTransparentSourceCount = 0;
    size_t m_gpuSceneTransparentSourceCapacity = 0;
    // Stage B (gpu_scene_transparent_{bin,count,scan,scatter}): the uploaded
    // source stream + the depth-bucket ordering chain buffers. Validation-only
    // for now; the indirect build + draw land next.
    smvk::ShaderProgram m_gpuTransparentBinProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuTransparentBinModule{};
    smvk::ShaderProgram m_gpuTransparentCountProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuTransparentCountModule{};
    smvk::ShaderProgram m_gpuTransparentScanProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuTransparentScanModule{};
    smvk::ShaderProgram m_gpuTransparentScatterProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuTransparentScatterModule{};
    smvk::ShaderProgram m_gpuTransparentSelectProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuTransparentSelectModule{};
    smvk::ShaderProgram m_gpuTransparentDrawBuildProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuTransparentDrawBuildModule{};
    smvk::ShaderProgram m_gpuTransparentCompactScanProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuTransparentCompactScanModule{};
    smvk::ShaderProgram m_gpuTransparentCompactScatterProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuTransparentCompactScatterModule{};
    smvk::Holder<smvk::BufferHandle> m_gpuTransparentSourceBuffer{};
    size_t m_gpuTransparentSourceBufferBytes = 0;
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentBucketBuffers{};
    size_t m_gpuTransparentBucketBufferBytes = 0;
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentBlockCountBuffers{};
    size_t m_gpuTransparentBlockCountBytes = 0;
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentBlockBaseBuffers{};
    size_t m_gpuTransparentBlockBaseBytes = 0;
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentBucketTotalBuffers{};
    size_t m_gpuTransparentBucketTotalBytes = 0;
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentOrderedBuffers{};
    size_t m_gpuTransparentOrderedBytes = 0;
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentWorkBuffers{};
    size_t m_gpuTransparentWorkBytes = 0;
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentWorkOrderedBuffers{};
    size_t m_gpuTransparentWorkOrderedBytes = 0;
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentCommandBuffers{};
    size_t m_gpuTransparentCommandBytes = 0;
    // Compaction scratch: per-block valid counts/bases + the dense surviving
    // source-index list + the indirect-dispatch group counts.
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentValidBlockCountBuffers{};
    size_t m_gpuTransparentValidBlockCountBytes = 0;
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentValidBlockBaseBuffers{};
    size_t m_gpuTransparentValidBlockBaseBytes = 0;
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentDenseBuffers{};
    size_t m_gpuTransparentDenseBytes = 0;
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentDispatchBuffers{};
    size_t m_gpuTransparentDispatchBytes = 0;
    // Per-frame per-leaf-slot visibility mask (broad-phase leaf cull).
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentLeafMaskBuffers{};
    std::array<size_t, smvk::limits::MaxFramesInFlight> m_gpuTransparentLeafMaskBytes{};
    // Render-graph logical wrappers for the three buffers that cross the
    // compute -> Main boundary (command stream, reordered work, draw count).
    std::array<smvk::BufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentCommandLogicalBacking{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentCommandLogical{};
    std::array<smvk::BufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentWorkOrderedLogicalBacking{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentWorkOrderedLogical{};
    std::array<smvk::BufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentBucketTotalLogicalBacking{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuTransparentBucketTotalLogical{};
    // Stage-B chain frame data (filled by PrepareTransparentGpuChain, consumed
    // by RecordTransparentGpuChain). Programs are member-owned; the pushes carry
    // the per-flight BDA addresses. Public so the free RecordTransparentGpuChain
    // and the rendergraph FrameData table can instantiate it.
  public:
    struct TransparentGpuChainFrame {
        smvk::ShaderProgram* select = nullptr;
        smvk::ShaderProgram* bin = nullptr;
        smvk::ShaderProgram* count = nullptr;
        smvk::ShaderProgram* scan = nullptr;
        smvk::ShaderProgram* scatter = nullptr;
        smvk::ShaderProgram* drawBuild = nullptr;
        smvk::ShaderProgram* compactScan = nullptr;
        smvk::ShaderProgram* compactScatter = nullptr;
        tour::gpu_scene::TransparentSelectPush selectPush{};
        tour::gpu_scene::TransparentBinPush binPush{};
        tour::gpu_scene::TransparentCountPush countPush{};
        tour::gpu_scene::TransparentScanPush scanPush{};
        tour::gpu_scene::TransparentScatterPush scatterPush{};
        tour::gpu_scene::TransparentDrawBuildPush drawBuildPush{};
        tour::gpu_scene::TransparentCompactScanPush compactScanPush{};
        tour::gpu_scene::TransparentCompactScatterPush compactScatterPush{};
        smvk::BufferHandle dispatchBuffer{};
        uint32_t sourceCount = 0;
        uint32_t blockCount = 0;
    };

  protected:
    // Stage B: load the six programs, upload the source stream, ensure the
    // chain buffers and fill `out` with the programs + push ABIs + dispatch
    // dims. `inwardPlanes` are the 6 camera-relative frustum half-spaces
    // (normal.xyz, d); the validation harness passes all-pass planes. Returns
    // false on any resource/shader failure (direct stays active).
    bool PrepareTransparentGpuChain(uint32_t frameIndex,
                                    const glm::dvec3& camPos,
                                    const glm::vec3& camFwd,
                                    float nearPlane,
                                    float farPlane,
                                    const std::array<glm::vec4, 6>& inwardPlanes,
                                    TransparentGpuChainFrame& out);
    // Stage B: prepare + declare the non-blocking producer pass (bin -> select
    // -> count -> scan -> scatter -> drawbuild) whose command buffer + count
    // Main consumes via DrawIndexedIndirectCount.
    bool BuildTransparentGpuChain(uint32_t frameIndex,
                                  const glm::dvec3& camPos,
                                  const glm::vec3& camFwd,
                                  float nearPlane,
                                  float farPlane,
                                  const std::array<glm::vec4, 6>& inwardPlanes);
    // Stage B validation: run the chain (blocking) and read back its buckets +
    // ordered indices + work rows + commands to compare against CPU oracles.
    void RunTransparentBinValidation(uint32_t frameIndex,
                                     const glm::dvec3& camPos,
                                     const glm::vec3& camFwd,
                                     float nearPlane,
                                     float farPlane);
    // Stage B broad-phase diagnostic: run the bin (blocking) and compare its
    // buckets against the CPU leaf-cull + sphere-cull + depth oracle.
    void RunTransparentLeafCullDiag(uint32_t frameIndex,
                                    const glm::dvec3& camPos,
                                    const glm::vec3& camFwd,
                                    float nearPlane,
                                    float farPlane,
                                    const std::array<glm::vec4, 6>& inwardPlanes);
    // One immutable generation mask per acquired flight. A zero entry is
    // legacy-owned; other entries are admitted instance generations. Its
    // BDA is an extra compute input, never a second draw source.
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterOwnerMaskBuffers{};
    std::array<size_t, smvk::limits::MaxFramesInFlight> m_gpuSceneRasterOwnerMaskCapacity{};
    std::array<smvk::BufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterOwnerMaskLogicalBacking{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterOwnerMaskLogical{};
    // Reuse unchanged flight snapshots: transform dirties update instance
    // rows, not source-to-raster ownership. Only topology/geometry changes
    // rebuild the generation array, so steady-state mask uploads are O(0).
    std::array<const tour::World*, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterOwnerMaskWorld{};
    std::array<uint64_t, smvk::limits::MaxFramesInFlight> m_gpuSceneRasterOwnerMaskTopologyRev{};
    std::array<uint64_t, smvk::limits::MaxFramesInFlight> m_gpuSceneRasterOwnerMaskGeometryRev{};

    // Shadow-caster HZB occlusion context (one per flight): the cascade cull
    // reads it to test each caster's swept shadow volume against the main
    // view's reversed-Z MIN pyramid (see GpuSceneShadowHizView).
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuSceneShadowHizBuffers{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneShadowHizLogical{};

    uint32_t m_gpuSceneRasterCompatibleCount = 0;
    // Transparent (AlphaMode::Blend + dithered) instances admitted through
    // the same source ownership: single-authority classification for the
    // sorted BLEND backend (see gpu_scene_render_route.h RasterAlphaMode).
    uint32_t m_gpuSceneTransparentCompatibleCount = 0;
    uint32_t m_gpuSceneRasterDoubleSidedCount = 0;
    uint32_t m_gpuSceneRasterMaskedBackCount = 0;
    uint32_t m_gpuSceneRasterMaskedDoubleSidedCount = 0;
    // Admitted ProjectLit-family instances (raster classes 4-7). Nonzero when
    // the project lit Main program is bound for those bins AND task/mesh is
    // disabled (the meshlet backend has no ProjectLit twins yet).
    uint32_t m_gpuSceneRasterProjectLitCount = 0;
    uint32_t m_gpuSceneRasterLegacyCount = 0;
    // Four-way publication split (Epoch S0). `legacy` above is now
    // unsupported+invalid (fail-closed); HELD items are a streaming-late state
    // that is neither drawn nor aborted, and is retried next frame once the
    // geometry residency reconciles.
    uint32_t m_gpuSceneRasterHeldCount = 0;
    uint32_t m_gpuSceneRasterUnsupportedCount = 0;
    uint32_t m_gpuSceneRasterInvalidCount = 0;
    // Prototype production cutover: only all-supported static/opaque scenes
    // may substitute their Main draws. Unsupported content uses GfxFilter.
    const tour::World* m_gpuSceneRasterEligibilityWorld = nullptr;
    uint64_t m_gpuSceneRasterEligibilityTopologyRevision = ~uint64_t(0);
    uint64_t m_gpuSceneRasterEligibilityGeometryRevision = ~uint64_t(0);
    bool m_gpuSceneRasterEligible = false;
    bool m_gpuSceneRasterDrawActive = false;
    // Per-renderer startup choice. Camera motion can empty a candidate set
    // without changing the configured GPU backend.
    bool m_gpuSceneTaskMeshRequested = true;
    bool m_gpuSceneTaskMeshForced = false;
    bool m_gpuSceneIndexedMeshletsRequested = false;
    bool GpuSceneCookedMeshletsWanted() const;
    bool PlacementCookedMeshletsWanted() const;
    std::string_view m_gpuScenePathLabel = "pending";
    // Live A/B toggle for the GPU-scene cutover (the old static env-only
    // TOURMALINE_GPU_SCENE_RASTER): initialized from the env pin, toggled at
    // runtime by keybind::GPU_SCENE_TOGGLE so a scene can flip GPU-scene vs
    // legacy direct without a relaunch.
    bool m_gpuSceneRasterEnabled = true;
    smvk::BufferHandle m_gpuSceneRasterIndirect{};
    uint64_t m_gpuSceneRasterWorkBda = 0;
    uint32_t m_gpuSceneRasterDrawCapacity = 0;
    std::array<smvk::BufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterLogicalBacking{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterIndirectLogical{};
    std::array<smvk::BufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterWorkLogicalBacking{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterWorkLogical{};
    // GPU-scene temporal visibility, separate from GfxFilter's CPU seed.
    // Per-flight command rings contain CURRENT work, partitioned by the
    // LAST flight's persistent instance (slot,generation) visibility map.
    struct RasterPackScratch {
        smvk::Holder<smvk::BufferHandle> buffer{};
        smvk::LogicalBufferHandle logical{};
        size_t bytes = 0;
    };
    std::array<RasterPackScratch, smvk::limits::MaxFramesInFlight> m_gpuSceneRasterPack{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterPackModule{};
    smvk::ShaderProgram m_gpuSceneRasterPackProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterSeedModule{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterHizCullModule{};
    smvk::Holder<smvk::ShaderModuleHandle> m_gpuSceneRasterHistoryModule{};
    smvk::ShaderProgram m_gpuSceneRasterSeedProgram{};
    smvk::ShaderProgram m_gpuSceneRasterHizCullProgram{};
    // ONE program for both history legs (clear + commit): the shader's
    // mainCS switches on the push `mode` word, so a single pipeline is
    // bound twice per frame with different push constants.
    smvk::ShaderProgram m_gpuSceneRasterHistoryProgram{};
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterSeedBuffers{};
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterRemainderBuffers{};
    std::array<smvk::Holder<smvk::BufferHandle>, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterHistoryBuffers{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterSeedLogicals{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterRemainderLogicals{};
    std::array<smvk::LogicalBufferHandle, smvk::limits::MaxFramesInFlight>
        m_gpuSceneRasterHistoryLogicals{};
    std::array<uint32_t, smvk::limits::MaxFramesInFlight> m_gpuSceneRasterTemporalCommandCapacity{};
    std::array<uint32_t, smvk::limits::MaxFramesInFlight> m_gpuSceneRasterTemporalHistoryCapacity{};
    uint32_t m_gpuSceneRasterLastHistoryFlight = UINT32_MAX;
    const tour::World* m_gpuSceneRasterHistoryWorld = nullptr;
    uint64_t m_gpuSceneRasterHistoryTopologyRevision = ~uint64_t(0);
    uint64_t m_gpuSceneRasterHistoryGeometryRevision = ~uint64_t(0);
    uint32_t m_gpuSceneRasterHistoryWidth = 0;
    uint32_t m_gpuSceneRasterHistoryHeight = 0;

    // GPU-produced compute dispatch arguments plus an indirect work consumer.
    // No indexed graphics draws are changed by this validation-only chain.
    std::array<smvk::Holder<smvk::ShaderModuleHandle>, 2> m_gpuSceneIndirectModules{};
    std::array<smvk::ShaderProgram, 2> m_gpuSceneIndirectPrograms{};
    bool m_gpuSceneDatabaseReady = false;
    // EDGE report latch for the "database publication failed" line below.
    // The GPU-scene tables can legitimately be unpublished for long stretches
    // (an empty/scene-less editor, a world whose streaming ranges have not
    // landed yet) - reporting that once per frame flooded the editor's
    // terminal (836-2050 lines in a 30 s session). One line when the failure
    // streak starts, one when publication recovers; the per-frame state lives
    // in m_gpuSceneDatabaseReady.
    bool m_gpuScenePublishFailureReported = false;
    // Transient gfx registration indices are reassigned on each rebuild.
    // Republish all mesh links when the source registration changes.
    uint64_t m_gpuSceneGeometryRevision = 0;
    // Physically resident World::Surface index/vertex ranges, indexed by
    // the current registration ID. These are the indexed raster authority;
    // GfxRenderer's cluster index heap is only an optional meshlet source.
    std::vector<tour::IndexedRange> m_gpuScenePhysicalIndexedRanges;
    // Revision-local IDs for World base mesh + selected resident LOD, one
    // entry per authored SURFACE. Multi-surface meshes (several primitive
    // ranges) register each surface under its own native suffix ID; the
    // native-only suffix also supports meshes with no cooked meshlet
    // registration.
    std::vector<std::vector<std::vector<uint32_t>>> m_gpuScenePhysicalLodIds;
    bool m_gpuSceneTaskGeometryIdsCompatible = false;
    // True when the current physical registration emitted at least one
    // native-suffix geometry id (a valid World LOD with no cooked meshlet
    // registration). The task/mesh path still engages (drawing only the
    // meshleted ids); the frame uses this to ALSO submit the indexed-raster
    // prepass for the native-suffix subset (mixed path).
    bool m_gpuSceneNativeSuffixPresent = false;
    const tour::World* m_gpuScenePhysicalWorld = nullptr;
    uint64_t m_gpuScenePhysicalTopologyRevision = ~uint64_t(0);
    void RefreshGpuScenePhysicalIndexedRanges(bool nativeOnly = false);
    tour::LinearPtr<tour::World> m_worldOwned; // the source-moved form
    tour::World* m_borrowedWorld = nullptr;    // the embedded-host form

    // (Camera drive + UI-mode switching moved to WorldRendererElement:
    // the element polls the input, accumulates the virtual cursor and
    // moves Camera() — see UpdateCamera/SetUIMode there.)
    // Keeps the projection aspect in sync with the rendered (internal)
    // extent. Must run whenever the swapchain extent or render scale
    // changes (init + resize); otherwise the image stretches and
    // projection-derived data (CSM splits/frusta, selection) uses a stale
    // aspect. Takes the internal extent (not the swapchain): the scene
    // rasterizes at renderExtent, and LOD pixel budgets, the GPU filter
    // dimensions and motion-vector UVs all derive from it, so the aspect
    // must describe the same image (differs from the swapchain ratio by
    // rounding once renderScale != 1).
    // NOTE: Camera::setPerspective forwards to tour::MakeReversedZProjRH, whose
    // fovY is in radians and whose depth maps [near, far] -> [1, 0]
    // (reversed-Z: near maps to depth 1, far to 0, like the old infinite
    // form, whose limit it recovers as far -> infinity).
    float ActiveFovYDeg() const {
        if (m_camFovDegOverride)
            return std::clamp(*m_camFovDegOverride, 1.f, 179.f);
        return m_physicalCamera.enabled && !m_cinematicLens ? m_physicalCamera.verticalFovDeg()
                                                            : m_sceneFovYDeg;
    }
    void UpdateCameraAspect(smvk::Extent2D extent) {
        if (extent.width == 0 || extent.height == 0)
            return;
        // The scene's default-camera lens (m_sceneFovYDeg/
        // m_sceneNearClip/m_sceneFarClip, set by the default-camera
        // framing at load), overridden by the TOURMALINE_FOV pin when set.
        if (m_orthoHalfHeight > 0.f) {
            m_camera.setOrtho3D(m_orthoHalfHeight,
                                float(extent.width) / float(extent.height),
                                m_sceneNearClip,
                                kMainViewFarPlane);
            return;
        }
        m_camera.setPerspective(glm::radians(ActiveFovYDeg()),
                                float(extent.width) / float(extent.height),
                                m_sceneNearClip,
                                kMainViewFarPlane);
    }
    // (m_uiMode/m_virtualMouse/m_disableControl/m_benchMoveSpeed moved to
    // WorldRendererElement — pure control state. The panel footer + gamepad
    // widgets below read the hint/input back-pointers the element pushes.)
    // The element's UI-mode hint (FPS vs UI): panel footer text only.
    bool m_uiModeHint = false;
    // Input back-pointer for the panel's gamepad CONFIG widgets (axis
    // readouts + deadzone sliders) — the renderer never polls input for
    // control; the element installs this at attach.
    Input* m_inputUi = nullptr;
    // Installed extra-UI hook (see SetExtraUi): app-owned overlay draw,
    // invoked inside the ImGui frame build.
    std::function<void()> m_extraUi;
    std::function<void(WorldRenderer&, const DebugUiFrame&)> m_settingsUiCallback;
    // Host-controlled UI frame begin/draw/record; engine rendergraph code
    // only invokes the service and composites its target.
    std::function<void(WorldRenderer&, const DebugUiFrame&)> m_uiFrameService;
    // Caller-owned, optional CPU-only producer; evaluated only when enabled.
    std::function<void(tour::DebugDrawList&)> m_debugDrawSource;
    tour::DebugDrawList m_debugDrawCpu;
    // Persistent authored curve/point instances live independently of the
    // immediate-mode debug producer and its visibility toggle.
    tour::ShapeScene m_shapeScene;
    bool m_debugDrawEnabled = false;
    // Same-frame game HUD, composited before UiComposite; no backend API in games.
    std::function<void(tour::GameUiRenderer&, smvk::Extent2D)> m_extraGameUi;
    tour::GameUiRenderer m_gameUi;

  public:
    const glm::mat4& OverlayViewProjection() const {
        return m_unjitteredViewProj;
    }
    bool UiModeHint() const {
        return m_uiModeHint;
    }
    void SetUiModeHint(bool ui) {
        m_uiModeHint = ui;
    }
    void SetInputForUi(Input* in) {
        m_inputUi = in;
    }
    // Host-installed extra UI hook (app-owned overlays): drawn inside
    // the frame's ImGui build, after the debug panel + floating tools,
    // right before the UI pass records. Lets app hosts draw through the
    // renderer's ImGui pass (the sponza invaders HUD) without a
    // renderer subclass. No-op unless installed; runs only when the UI
    // pass runs (m_passes.ui + a live overlay).
    void SetExtraUi(std::function<void()> fn) {
        m_extraUi = std::move(fn);
    }
    // Caller is responsible for the producer lifetime. No physics or scene
    // dependency; the list is discarded/rebuilt while drawing is enabled.
    void SetDebugDrawSource(std::function<void(tour::DebugDrawList&)> fn) {
        m_debugDrawSource = std::move(fn);
    }
    // Experimental bridge: the host can own a reusable CPU producer channel
    // without depending on WorldRenderer. Passing nullptr disconnects it.
    // The shared ownership keeps the channel alive through render callbacks;
    // the source's own captured objects must still outlive their use.
    void BindDebugDrawChannel(std::shared_ptr<tour::DebugDrawChannel> channel) {
        SetDebugDrawSource(channel ? [channel = std::move(channel)](
                                         tour::DebugDrawList& draw) { channel->CollectInto(draw); }
                                   : std::function<void(tour::DebugDrawList&)>{});
    }
    // Retained world-space spline and point-cloud instances. Updates retain
    // their handles until explicitly removed or the renderer is destroyed.
    // Kept independent of SetDebugDrawEnabled().
    [[nodiscard]] tour::ShapeScene& Shapes() {
        return m_shapeScene;
    }
    [[nodiscard]] const tour::ShapeScene& Shapes() const {
        return m_shapeScene;
    }
    void SetDebugDrawEnabled(bool enabled) {
        m_debugDrawEnabled = enabled;
    }
    [[nodiscard]] bool DebugDrawEnabled() const {
        return m_debugDrawEnabled;
    }
    // Host-owned game UI callback. Draws through the native render graph,
    // after ImGui and before the scene's UI composite (no SDL renderer).
    void SetExtraGameUi(std::function<void(tour::GameUiRenderer&, smvk::Extent2D)> fn) {
        m_extraGameUi = std::move(fn);
    }

    // Optional GPU-placed vegetation draw feed. Host owns the runtime,
    // its LayerBinding and WorldMaskGrid for the full attachment lifetime.
    // The renderer creates/destroys only its GPU resources, records
    // BeginFrame -> cull/compaction/indirect, and consumes the commands
    // in Main and, for runtimes opting into castDirectionalShadows, each
    // sun cascade. The source meshes MUST already live in the static vertex
    // heap. The optional shared opaque material enables textured sun and
    // sky shading for all seeds. Otherwise the vertex tint path is used.
    // Register before attachment. Each runtime owns independent GPU lists,
    // a camera radius and up to eight prototypes sharing one material.
    // The first host binding is also the mesh-particle prototype palette.
    [[nodiscard]] bool AddGpuPlacementRuntime(tour::PlacementWorldRuntime& runtime,
                                              std::span<const tour::PlacementIndirectCmd> seeds,
                                              float interestRadius = 64.0f,
                                              uint32_t surfaceMaterial = UINT32_MAX);
    // Optional baked-placement draw feed (the authored PointInstancer cloud).
    // The renderer takes ownership of the runtime (its bucketed tiles + resolved
    // BakedProtoGeometry) and records the per-tile cull chain + draw. The source
    // meshes must already live in the static vertex heap (resolved ranges).
    void SetBakedPlacementRuntime(std::unique_ptr<tour::BakedPlacementRuntime> runtime,
                                  float interestRadius = 64.0f) {
        if (!runtime)
            return;
        m_bakedPlacementInstances.push_back(BakedPlacementInstance{
            std::move(runtime), interestRadius > 0.0f ? interestRadius : 64.0f});
    }
    // Auto-loads every prespecified baked placement cloud the WORLD declares
    // (World::LoadBakedPlacement, populated by the world loader). Creates a
    // runtime per cloud + wires it — no per-app placement code.
    void LoadBakedPlacementsFromWorld();
    // Republish the edited atlas rectangle before patch selection. A false
    // result requires a full source refresh at the end of the gesture.
    bool UpdateTerrainHeights(terrain_lod::HeightEdit rect);
    // Rebuild after attachment or a source/layout change.
    bool RefreshTerrainSource();
    // Follow a reflective subject independently of cinematic camera cuts.
    // Passing nullopt restores camera-centered room priority.
    void SetReflectionProbeFocus(std::optional<glm::vec3> position) {
        m_reflectionProbeFocus = position;
    }
    void SetTerrainTracks(std::shared_ptr<TerrainTracks> tracks) {
        m_terrain.tracks = std::move(tracks);
    }
    void InvalidateTerrainMasks(std::span<const uint32_t> tiles,
                                std::span<const uint32_t> stands = {},
                                bool membershipChanged = false);
    void SetTerrainChannelView(TerrainChannelView view, TerrainMatCap matCap = {}) {
        m_terrain.channelView = view;
        m_terrain.matCap = matCap;
    }
    // Invalidate placement only when the source tiles have already been updated.
    void InvalidateGpuPlacementTerrain() {
        ++m_gpuPlacementTerrainRevision;
    }

  protected:
    // Configurable resolution knobs (see "Resolution config" in the .cpp).
    float m_renderScale = 1.0f;
    tour::RenderScaleEdit m_renderScaleEdit;
    float m_uiScale = 1.0f;
    float m_uiDpiScale = 1.0f; // synced from ImGuiOverlay at init (auto = monitor DPI)
    // Frame timing: CPU wall time vs GPU execution time (EMA-smoothed ms
    // for the debug overlay). GPU lags 1-2 frames (retired-frame readback).
    double m_cpuMsSmooth = 0.0;
    double m_gpuMsSmooth = 0.0;
    bool m_gpuTimingValid = false;
    // GPU stage timings (shadow-path instrumentation, both PCF + EVSM —
    // see GpuStageTimer): last retired frame's per-stage ms + validity,
    // EMA-smoothed copies for the UI overlay, and --bench accumulators
    // (avg per measured frame, printed with the [perf] split).
    double m_stageGpuMs[smvk::kGpuStageCount] = {};
    bool m_stageGpuValid[smvk::kGpuStageCount] = {};
    double m_stageGpuMsSmooth[smvk::kGpuStageCount] = {};
    bool m_stageGpuTimingsSupported = false;
    double s_benchStageMs[smvk::kGpuStageCount] = {};
    uint64_t s_benchStageFrames = 0;
    int m_benchReportFrames = 0;
    void FlushBenchmarkReport();
    // Capture only scalar values and static names. Printing during uniform
    // preparation makes a blocked diagnostic stream look like rendering work.
    // Mirror the small set of lighting inputs published for shading. This is
    // CPU-side metadata, independent of the requested mode and any GPU readback.
    struct DdgiPublication {
        uint32_t liveGrids = 0;
        uint32_t bakedPages = 0;
        bool farField = false;
    };
    DdgiPublication m_ddgiPublished{};
    struct LightingSample {
        uint64_t frame;
        const char* profile;
        const char* source;
        float temperature, storm, rain, wind, extinction, heat, ibl;
        bool ssr, ssgi, grid;
        int steps;
        DdgiPublication ddgi;
        void Print() const;
    };
    std::vector<LightingSample> m_benchLighting;
    // Acquire wait (in-flight fence + vkAcquireNextImageKHR) plus the
    // vkQueuePresentKHR throttle (vsync-paced under FIFO): idle time,
    // reported separately so CPU stays busy-only.
    double m_waitMsSmooth = 0.0;
    // ---- GPU memory stats (VMA budgets, refreshed at most 1 Hz, UI only) ----
    std::vector<smvk::GpuMemoryHeap> m_gpuMemHeaps{};
    double m_gpuMemLastQuerySec = -1e9;             // throttle: max 1 Hz
    double m_gpuMemLastLogSec = -1e9;               // console: max ~1 per 10 s (when enabled)
    double m_gpuMemQueryUs = 0.0;                   // last query wall time (µs, shown in UI)
    bool m_gpuMemShowAllHeaps = false;              // collapsed by default: VRAM heap only
    bool m_gpuMemConsoleAutoLog = false;            // periodic stderr snapshot; button always works
    void RefreshGpuMemoryStats(bool force = false); // throttled query
    void LogGpuMemoryToConsole();                   // fprintf(stderr) one snapshot
    // Text-only stats HUD (top-left overlay): framerate, GPU, camera,
    // filter culls, LODs, exposure, streaming. No-op unless m_showHud.
    // Reads the same members as the panel rows it replaces (see the
    // Stats tab + panel header); the panel keeps controls, explanations
    // and detail breakdowns.
    void DrawHudOverlay(const DebugUiFrame& frame);
    // Debug-view hint (auto-visible while a debug visualization is
    // active): a small top-center textbox naming the active view and its
    // COLOR CODING — the compact replacement for the per-view
    // explanation blocks the old Debug tab carried (the legends live
    // where the view is, not four tabs away). NoInputs: pure annotation.
    void DrawDebugViewHint();

    // (The per-frame CONTROL block — Update()/HandleShortcuts(): keybind
    // polling, feature toggles, decal autosplat, camera-drive gating,
    // bench flight — moved to WorldRendererElement (its onUpdate). This
    // class is the pure frame builder; see WorldRendererElement.h.)

  public:
    FrameUniforms UpdateFrameUniforms(uint32_t currentFrame,
                                      smvk::Extent2D renderExtent,
                                      smvk::Extent2D swapExtent,
                                      const smvk::EnvironmentSettings& env);
    smvk::GpuDirectionalLightDescription UpdateLights(uint32_t currentFrame,
                                                      const smvk::EnvironmentSettings& env);
    void UpdateMaterials(uint32_t currentFrame);
    // RHI texture POOL index -> bindless descriptor slot for the world's
    // cluster textures (see UpdateMaterials: the pool==bindless identity
    // only holds by creation-order luck, and live worlds churn the\r\n\t// bindless pool across
    // re-imports). Rebuilt per call (cheap: one pass over the clusters' registered textures) so
    // live editor texture edits are picked up without a rebind.
    using FrameBindlessMap =
        std::unordered_map<uint32_t,
                           uint32_t,
                           std::hash<uint32_t>,
                           std::equal_to<uint32_t>,
                           tour::LinearAllocatorSTL<std::pair<const uint32_t, uint32_t>>>;
    FrameBindlessMap BuildPoolToBindlessMap() const;

    // Procedural Forward+ demo lights (no scene nodes; see UpdateForwardPlusLights).
    uint32_t UpdateForwardPlusLights(uint32_t currentFrame,
                                     const FrameUniforms& frame,
                                     bool& lightsReachFog);

    // ---- Forward+ decals (tiled projected splats; world entities, see
    // ::tour::SceneDecal + scene.decalForNode + smvk::ForwardPlusDecal) ----
    // Single gate for every consumer (FrameUniforms decalCount/BDAs, the
    // decal leg of the forward+ tile cull, Main read hints) so the shader
    // flag and the GPU lists can never disagree. Requires the forward+
    // tile buffers: the cull dispatch refreshes the decal lists (storing
    // 0 per tile with no decals), so decals ride the same pass as lights —
    // including when the deferred-shadow pipeline owns the LIGHT lists
    // (lightCount=0 cull; decals keep working). The world carries the
    // CONTENT (decal entities in cluster pools); this is only visibility
    // + machinery.
    bool DecalsActive() const {
        return m_decalsEnabled && m_passes.forwardPlusCull &&
               m_viewportResources.forwardPlus.Valid() && !m_resources.decalsBuffer.empty() &&
               m_world && !m_world->decalLocations.empty();
    }
    // Re-derives the GPU decal list from the WORLD's decal entities
    // (decalForNode -> decalLocations -> WorldPage decals pool; textures
    // resolve through the cluster pools like light cookies) and uploads
    // the flight-sliced ring; returns the live count. Runs before
    // UpdateFrameUniforms (which reads the count via m_decalFrameCount).
    // Per-frame re-derivation: dynamically-created decals (app presets,
    // J spawns) appear the same frame without any refresh call.
    uint32_t UpdateDecals(uint32_t currentFrame);
    // World voxel fields (Engine/WorldFields): registers the frame's
    // field set ONCE (onAttach, after the world resolves — field ids are
    // registration order, fog first per WORLD_FIELD_ID_* in
    // world_field.hlsli). v1 registers the TOURMALINE_WORLD_FIELDS=1
    // checkerboard shakedown field; fog/wind register here as their
    // consumers land. The field set closes at the first GPU publish.
    void InitWorldFields();
    // J: lazily builds the CPU pick BVH (scene triangle soup, see
    // tour::BuildTraceSceneFromCluster) and raycasts the camera
    // center ray; on hit spawns a blood-splat ENTITY (World::
    // CreateDecalAt into the dynamic cluster).
    void SpawnDecalAtCrosshair();
    // One-shot particle burst at a world position (the Asteroids game
    // host's death/hit pops): `count` particles spawn over a short fixed
    // window as a TRANSIENT emitter row (sphere volume, outward
    // velocity, gravity + drag, additive emissive tint), then the row
    // removes itself. Framerate-independent — the rate spreads the count
    // over the window and the GPU's fractional carry lands the remainder
    // exactly. Bursts stack with the demo emitters up to the emitter
    // cap; overflow drops the oldest burst. No-op when the particle pass
    // cannot run (ParticlesActive gates the upload; queued bursts age
    // out on the next active frame).
    // External graph-produced emitter rows. Stable source node order is
    // retained across frames; the renderer owns a copy (no borrowed editor data).
    // The GPU cap is shared with demo rows and transient bursts.
    void SetExternalParticleEmitters(std::vector<smvk::ParticleEmitterGpu> rows) {
        m_externalParticleEmitters = std::move(rows);
    }
    // Mesh rows refer to the same indexed geometry prototype bins supplied
    // by AddGpuPlacementRuntime. GPU particles are not scene nodes.
    void SetExternalMeshParticleEmitters(std::vector<smvk::MeshParticleEmitterGpu> rows) {
        m_externalMeshParticleEmitters = std::move(rows);
    }
    // Lazy world/view playback. Call between frames on the graphics owner.
    motion::EffectPlayer& Effects();
    // Explicit GPU simulation tick, independent of rendering. Between
    // frames on the graphics owner thread; dt is not clamped.
    [[nodiscard]] bool SubmitParticleStep(float dt, uint32_t tick, const glm::vec3& camera);
    void SpawnParticleBurst(const glm::vec3& pos,
                            const glm::vec3& color,
                            float speed,
                            float size,
                            float life,
                            uint32_t count);
    // Lazy CPU pick scene (same triangle soup the GI baker sees): shared
    // by crosshair picking and the probe-overlay occlusion cull. Builds
    // once (one-time glTF re-import hitch, noted on console); true when
    // the BVH is ready for raycasts.
    bool EnsurePickScene();
    // Headless J (TOURMALINE_DECAL_AUTOSPLAT=<frame>): auto-runs the
    // crosshair spawn at the given frame so capture/A-B runs verify the
    // pick path without window focus. -1 = off.
    int m_decalAutoSplatAtFrame = -1;
    // Decal visibility (UI checkbox + TOURMALINE_DECALS env): a render
    // toggle over whatever entities the world carries, never content.
    bool m_decalsEnabled = true;
    // Unresolved decal texture URIs already warned about (warn-once-until-
    // resolved, so a dangling ref doesn't spam per frame).
    std::unordered_set<std::string> m_decalTexWarnedUris;

    // ---- Deferred shadows (Square-Enix-style tiled/zBin pipeline, see
    // smvk::DeferredShadows) ----
    // Single gate for every consumer (FrameUniforms dsEnabled, phase-1
    // uploads, phases 2-4 dispatch, Main read hints) so they can never
    // disagree and feed the lighting pass stale buffer contents.
    bool DsActive() const {
        return m_passes.deferredShadows && m_dsEnabled &&
               m_viewportResources.deferredShadows.Valid() &&
               m_viewportResources.deferredShadows.ShadersValid();
    }
    // Phases 2-4 compute passes (called after the Forward+ tile cull
    // spot, i.e. over complete depth).
    void AppendDeferredShadowPhases(uint32_t frameIndex,
                                    uint64_t frameUniformsAddress,
                                    uint64_t fpLightsAddress,
                                    uint64_t spotShadowBufferAddress,
                                    uint32_t fpLightCount,
                                    smvk::LogicalImageViewHandle depthView,
                                    smvk::LogicalBufferHandle fpLightsLogical);

    void RebuildSwapViews();
    // By reference: RenderGraph::Execute publishes the async-split second
    // graphics part (G2 CB + compute wait) back through fb for
    // EndAndPresent. By value would drop it and G1's CB would be ended +
    // submitted twice (GPU hang on lights-off, when the split engages).
    void RenderFrame(smvk::Framebuffer& fb);

    // Error-driven LOD selection (see Engine/Asset/mesh_optimizer.h): the
    // scene references LOD0; cooked "/lodN" siblings are picked per instance
    // from their world-space simplifier error projected to pixels at the
    // instance distance. Returns the LOD mesh (LOD0 fallback when disabled
    // or uncooked). `outLod` receives the selected index for stats.
    tour::StaticMesh* LodMeshForNode(::tour::NodeId node,
                                     uint32_t worldMesh,
                                     uint32_t* outLod = nullptr);
    // Cheap LOD index for filter/direct split decisions (cached chains, no
    // mesh fetch). Returns 0 when LODs are disabled or uncooked.
    uint32_t LodIndexForNode(::tour::NodeId node, uint32_t worldMesh) const;

    // ---- Transparent list (AlphaMode::Blend + dithered) ---------------
    // Shared by Main's transparent leg and the SSR  redraw so
    // both draw the same geometry against the same cull view: items are
    // Renderable|Transparent|StaticVertexFmt, frustum-tested against the
    // frozen transparent cull view (conservative LOD union, matching
    // FilterMainView). sortBackToFront orders by distance-to-camera for
    // the classic AlphaBlend leg; the pane pass passes false (its Max
    // blend is order-independent).
    struct TransparentDrawItem {
        ::tour::NodeId node;
        uint32_t meshId;
        uint32_t materialId;
        float dist2;
        uint32_t slot = UINT32_MAX;
        uint32_t generation = 0;
    };
    tour::FrameVector<TransparentDrawItem> CollectTransparentDraws(
        const smvk::RenderView& cullView,
        bool sortBackToFront,
        std::optional<glm::vec3> sortCamPos = std::nullopt);
    // GPU Scene transparent work: the admitted transparent sources (built by
    // the raster ownership snapshot) frustum-tested against the same cull
    // view and ordered back-to-front for the sorted BLEND backend. This is
    // the single submission path for GPU Scene-owned transparent geometry;
    // CollectTransparentDraws skips exactly these sources.
    tour::FrameVector<TransparentDrawItem> CollectGpuSceneTransparentDraws(
        const smvk::RenderView& cullView,
        bool sortBackToFront,
        const glm::dvec3& sortCamPos,
        bool sortedOnly = false);

    void ResetLodStats();
    // ---- Shader LODs (per-level shading programs) -------------------
    // Runtime LOD switch: pixel budget for the projected simplifier error
    // (~1px = conservative, higher = more aggressive). Disabled = always LOD0.
    // Per-node decisions are cached in the World and refreshed EVERY frame
    // (full rate, the default; halfrate parity opt-out — see World::
    // LodIndexForNode and m_lodFullRate); m_lodFrameInputs.frameId is the
    // monotonic key. Selection matches the GPU-scene work-select (stateless
    // threshold, Frobenius radius); TOURMALINE_LOD_HYSTERESIS>0 restores the
    // sticky anti-flicker band on the CPU legs.
    bool m_lodEnabled = true;
    tour::LodFrameInputs m_lodFrameInputs{};
    float m_lodPixelBudget = 1.0f;       // mirrors m_lodFrameInputs.pixelBudget
    float m_lodViewportHeight = 1080.0f; // mirrors m_lodFrameInputs.viewportHeight
    // Shadow-caster LOD budget (the cascade work-select's pixel budget). A
    // COARSER budget than m_lodPixelBudget (higher px) so shadow maps draw
    // fewer triangles than the lit view. Shares the Main camera + distance
    // (monotonic, so the shadow LOD is never finer than the view LOD —
    // coherent silhouettes, no peter-panning), and a coarser budget also
    // reduces LOD transitions. TOURMALINE_SHADOW_LODBUDGET overrides.
    float m_shadowLodPixelBudget = 4.0f;
    // Final-cascade distance fade fraction (0 = hard cutoff): over the last
    // this fraction of the far cascade's depth band, the shadow fades to lit.
    // TOURMALINE_SHADOW_FADE overrides.
    float m_shadowFadeFraction = 0.0f;
    // LOD-selection hysteresis (mirrors m_lodFrameInputs.hysteresis). 0 =
    // the GPU-scene canonical stateless threshold; TOURMALINE_LOD_HYSTERESIS
    // restores the sticky CPU band (kLodSelectHysteresis) as an opt-in.
    float m_lodHysteresis = 0.0f;
    uint64_t m_lodFrameId = 0;        // monotonic per-frame counter
    float m_lodBudgetApplied = -1.0f; // budget at last InvalidateLodCache
    // LOD refresh cadence: true (default) = every node recomputes every
    // frame; false = the World's halfrate parity split (perf A/B; also
    // TOURMALINE_LODFULL=0 at startup).
    bool m_lodFullRate = true;
    // Debug: TOURMALINE_SPLIT=0 forces the legacy depth assembly (full
    // prepass before the HZB + remainder pass) even when the seed primed
    // depth bisects regressions between the split and the rest.
    bool m_splitDisabled = false;
    // Debug: one-shot [GfxAudit] dump at this frame (TOURMALINE_AUDIT=N;
    // same stderr dump as the UI button; stalls the GPU).
    int m_auditAtFrame = -1;
    // (Per-frame LOD draws/switched counters removed: they only fired on
    // the DIRECT legs (LodMeshForNode), reading 0/0/0 with the gfx filter
    // on - the default. The live numbers are World-level per-frame decision
    // stats now (World::LodStatDraws/LodStatSwitched - every leg's first
    // query counts once; see World::LodIndexForNode).)
    uint32_t m_lodChainMeshes = 0; // world meshes with a cooked chain (per frame)
    uint32_t m_lodChainLods = 0;   // total cooked siblings (per frame)
    // The farthest level of a cooked chain shades with the vertex-lit
    // program instead of full PBR when the material allows it (same
    // coarsest geometry — see World::UseVertexLitShaderAt). Toggle =
    // pure fallback: off/A/B (UI checkbox or TOURMALINE_SHADERLOD=0)
    // keeps every level full-lit.
    bool m_lodShaderEnabled = false;
    uint64_t m_lodShaderDraws = 0; // Main far-shading draws this frame (vertex-lit + specialized)
    // Effective decision for an instance's selected level + material
    // (see World::FarShadingAt): vertex-lit substitution, specialized
    // lit, or default full-lit. Shares the halfrate LOD cache with every
    // geometry consumer, so shading and geometry always resolve off the
    // SAME level within a frame. Full-lit when LODs/shader-LODs are
    // disabled, uncooked, or the program is missing.
    tour::World::FarShading FarShadingForNode(::tour::NodeId node,
                                              uint32_t worldMesh,
                                              uint32_t material) const;
    // Far-level specialized lit twins (see ShaderLodQuality):
    // mainProgram / mainProgramA2C modules + the material's quality spec
    // payload on the fragment stage. Keyed by quality bits (specular?1:0
    // | normalMap?2:0); the default quality never queries (the plain
    // twins bind instead), so entries are exactly the non-default combos
    // in use. Module handles are shared (no duplication); pipelines key
    // on the spec payload, so each combo mints its own PSOs on first
    // bind. The m_resources twins are init-once, so cached entries never
    // go stale within a run.
    struct FarSpecPrograms {
        smvk::ShaderProgram main{};
        smvk::ShaderProgram a2c{};
    };
    std::unordered_map<uint32_t, FarSpecPrograms> m_farSpecPrograms;
    // Specialized pair for a far-level quality (builds + caches on miss).
    // Programs are empty when the base twins are missing — the caller
    // falls back to the plain twins then. Never null (unordered_map
    // nodes stay put, so the pointer survives later inserts).
    FarSpecPrograms* FarSpecProgramsFor(const tour::ShaderLodQuality& quality);
    // True when prog is one of the cached far-level specialized twins
    // (for the wireframe twin swap — they shade through the lit FS
    // family like mainProgram, so they take the same flat twin).
    bool IsFarSpecProgram(const smvk::ShaderProgram& prog) const {
        for (const auto& [key, pair] : m_farSpecPrograms)
            if (&pair.main == &prog || &pair.a2c == &prog)
                return true;
        return false;
    }
    // Any program whose vertex stage is the main VS (stock lit, ProjectLit,
    // the shading-debug FS swaps, the GI variants and the cached spec
    // variants all pair with it). Wireframe swaps the whole set to the
    // flat-line twin, so a program that escapes renders textured on line
    // pixels (the misapplied/copied texture bug).
    bool IsMainLitProgram(const smvk::ShaderProgram& prog) const {
        if (prog.shaderCount < 2)
            return false;
        return prog.shaders[0].module ==
               static_cast<smvk::ShaderModuleHandle>(m_resources.vertShader);
    }
    bool ShaderLodActive() const {
        return m_lodShaderEnabled && m_resources.vertexLitProgram.shaderCount == 2;
    }

    static constexpr float default_near_clip = 0.01f;
    static constexpr float kCameraFovYDegrees = 45.0f;
    // Finite far plane for the MAIN VIEW projection (reversed-Z). The scene
    // far clip (m_sceneFarClip, fitted to the framed bounds at load) stays
    // per-scene for shadows/LOD; only the projection is finite, so
    // unprojecting far/sky depth yields finite
    // positions and the frustum far plane is functional.
    static constexpr float kMainViewFarPlane = 100000.0f;

    WorldRendererConfig m_passes{};
    WorldRendererSettings m_settings{};
    daynight::Lighting m_clockLighting{};
    DetailProvider m_detailProvider;
    gpu_scene::InstanceBlocks m_detailBlocks;
    // Host world loader (see SetWorldSource): called once during
    // onAttach (after the context exists).
    WorldSource m_worldSource;
    // Scene id: names the GI bake files (gi/<id>.sggi/.sglm/.regmanifest/
    // .cvmanifest, superseded by the loaded world's Gi bindings) and
    // gates the sponza check-scene extras (preset splats).
    std::string m_sceneId;
    // Scene far clip (shadow splits, LOD distances, DLSS depth scale),
    // fitted to the framed bounds at load (generic framing parks the
    // camera radius*2.2 away unless TOURMALINE_CAM_POS/FWD pin it).
    float m_sceneFarClip = 2000.0f;
    // Scene lens (default-camera framing only — see the World settings'
    // camera.default typed field): when the scene carries an authored
    // DEFAULT CAMERA, its perspective lens replaces the App defaults in
    // UpdateCameraAspect (generic framing leaves these untouched).
    PhysicalCamera m_physicalCamera;
    bool m_useLensFocus = true;
    std::optional<CinematicLens> m_cinematicLens;
    glm::mat4 m_lastDepthInvProj{1.f};
    struct {
        uint64_t ticket = 0;
        glm::mat4 invProj{1.f};
        glm::vec2 uv{};
    } m_focusPixel;
    float m_sceneFovYDeg = kCameraFovYDegrees;
    float m_orthoHalfHeight = 0.f;
    float m_sceneNearClip = default_near_clip;
    // TOURMALINE_FOV override (degrees): applied over the authored lens
    // after scene framing (Configure stores it; the framing block applies
    // it so an explicit pin wins over the authored camera like CAM_POS).
    std::optional<float> m_camFovDegOverride;
    // Project root for the content VFS (see SetProjectRoot).
    std::string m_projectRoot;
    // --no-vfs (host opt-in, see SetNoVfs): mute the loose VFS discovery
    // mounts so the pak backend is the only scene-content source.
    bool m_noVfs = false;
    // (Camera-control freeze + bench-flight speed moved to
    // WorldRendererElement with the camera drive.)
    // Host demo-content opt-in (see SetDemoContentEnabled). Default OFF.
    bool m_demoContent = false;

    // The control element owns the overlay; this pointer is borrowed.
    UiTextureService m_uiTextureService{};
    // GPU material publication: world slot is the shader's raw material index.
    // smvk owns the per-flight dirty journal; the existing RHI buffer owns
    // physical storage and retains its BDA and fixed MaxMaterials stride.
    tour::Materials m_materialRows;
    const tour::World* m_materialObservedWorld = nullptr;
    uint64_t m_materialObservedTopology = ~uint64_t(0);
    uint64_t m_materialObservedTextureEpoch = ~uint64_t(0);
    uint64_t m_materialObservedRegistryEpoch = ~uint64_t(0);
    bool m_materialObservedOverride = false;
    float m_materialObservedMetallic = 0.0f;
    float m_materialObservedRoughness = 0.5f;
    uint32_t m_materialLogicalCount = 0;
    std::unordered_map<uint32_t, uint32_t> m_materialCachedBindless;
    std::vector<uint32_t> m_materialTexturedSlots;
    std::vector<uint8_t> m_materialHasTextures;
    // Append each index at most once until world topology is rebuilt.
    std::vector<uint8_t> m_materialTextureListed;
    std::array<bool, smvk::limits::MaxFramesInFlight> m_materialForceFull{};
    // Latest ticket per flight covers earlier uploads on the same ordered
    // queue timeline; one status query per fenced flight reuse.
    std::array<smvk::UploadTicket, smvk::limits::MaxFramesInFlight> m_materialUploadTickets{};
    AppResources m_resources{};
    ViewportResources m_viewportResources{};
    // Resolved KHR_lights_punctual set for the loaded scene (snapshotted
    // once in ResolveSceneLights after Resolve; refreshed silently by
    // RefreshSceneLights on editor edits — see world_renderer.cpp).
    // If the scene carries ANY lights, they render — no enable toggle.
    ResolvedSceneLights m_sceneLights{};
    void ResolveSceneLights();
    // Light resolve shared by the bind-time path (log + env-sun seeding)
    // and silent per-edit refreshes (pack only - no env writes, no world
    // mutation, no log). Reads the LIVE world, so edits apply.
    // seedEnvSun: write the elected sun into a sceneless env (bind time
    // only - the edit path must not stomp user retouches).
    void RefreshSceneLights(bool log, bool seedEnvSun);
    bool m_lightsDirty = false;
    // Unresolved cookie URIs already warned about (warn-once-until-
    // resolved, so a dangling cookie doesn't spam per refresh).
    std::unordered_set<std::string> m_cookieWarnedUris;
    bool HasSceneLights() const {
        return m_sceneLights.hasLights();
    }
    // Spot-shadow selection for the resolved spot lights: per-light opt-in
    // comes from the authored cast-shadow flag; the frame selection below
    // ranks requesters by the screenspace/distance heuristic and uploads
    // the top-N atlas tiles (upper limit + hard camera-distance cutoff).
    bool m_spotShadowsEnabled = true;
    int m_spotShadowMax = 8;               // upper limit, clamped to kMaxSpotShadows (16)
    float m_spotShadowMaxDistance = 45.0f; // hard cutoff on camera->light distance (m)
    // Point-shadow selection (same shape, six tiles per light): the
    // per-light opt-in is the same authored cast-shadow flag; each selected
    // point claims 6 consecutive atlas tiles (cube faces) + 6 depth passes,
    // so the budget stays at kMaxPointShadowLights.
    bool m_pointShadowsEnabled = true;
    int m_pointShadowMax = 1;               // shadowed points, clamped to kMaxPointShadowLights
    float m_pointShadowMaxDistance = 45.0f; // hard cutoff on camera->light distance (m)
    bool m_showLightPoints = false;
    bool m_showLightNumbers = false;
    float m_lightPointSize = 6.0f; // ImGui circle radius (px)
    int m_maxLightLabels = 256;    // cap text draws (points are all drawn)

    // ---- Forward+ decals (world entities; see the decl block above) ----
    uint32_t m_decalFrameCount = 0; // live decal count (set by UpdateDecals,
                                    // read by UpdateFrameUniforms)
    uint32_t m_decalSpawnSeed = 1;  // splat yaw RNG stream (Pcg32)
    // Lazy crosshair-pick acceleration (J): full scene triangle soup +
    // CPU BVH, built on first use from the resolved world clusters.
    // 0 = not built, 1 = ready, -1 = unavailable (cooked worlds carry no
    // CPU triangle soup — consumers fail open).
    int m_decalPickState = 0;
    std::unique_ptr<tour::GiTraceScene> m_decalPickScene;
    // ---- GPU particles (compute emitters, see ParticleDemo + smvk::Particles) ----
    // Single gate for every consumer (Ensure, emitter ring upload, emit/sim
    // dispatches, draw pass) so the flag and the GPU state can never
    // disagree. Requires the Forward+ light pipeline only for the TILED
    // lighting path — the draw shader falls back to a brute-force light
    // loop when the tile lists are not fresh (deferred shadows own them).
    bool m_particlesEnabled = true;
    ParticleDemo m_particleDemo{};
    std::unique_ptr<EffectEmitters> m_effectEmitters;
    std::unique_ptr<motion::EffectPlayer> m_effectPlayer;
    bool UsesTerrainSpritePass() const;
    std::vector<smvk::ParticleEmitterGpu> m_externalParticleEmitters;
    std::vector<smvk::MeshParticleEmitterGpu> m_externalMeshParticleEmitters;
    tour::PlacementDrawPrograms m_meshParticleDraw;
    bool m_meshParticlesReady = false;
    float m_meshParticleTailSeconds = 0.0f; // simulate until last emitted particle expires
    bool m_spriteParticlesSubmitted = false;
    // Transient one-shot burst emitters (SpawnParticleBurst): full rows
    // with a TTL. UpdateParticles appends them after the demo rows,
    // ages the TTL (drops expired) and trims overflow (oldest first) so
    // demo + bursts never exceed PARTICLE_MAX_EMITTERS.
    struct ParticleBurst {
        smvk::ParticleEmitterGpu row;
        float ttl = 0.0f;
    };
    std::vector<ParticleBurst> m_particleBursts;
    uint32_t m_particleBurstSeed = 1; // per-burst RNG stream salt
    bool ParticlesActive() const {
        return m_passes.particles && m_particlesEnabled && m_viewportResources.particles.Valid() &&
               m_viewportResources.particles.ShadersValid();
    }
    // Re-uploads the emitter parameter ring slice (every frame; carry lives
    // GPU-side) and returns the live emitter count.
    uint32_t UpdateParticles(uint32_t currentFrame,
                             float dt,
                             const glm::vec3& cam,
                             std::span<const smvk::ParticleEmitterGpu> weather = {},
                             std::span<smvk::ParticleContactGpu> contacts = {});
    // Demo default emitters (embers + drifting motes at the scene origin).
    void SeedParticleEmitters();

    // ---- Forward+ light crowd (the light-spawner stress tool) ----
    // Procedural point lights appended to the frame's light list in
    // UpdateForwardPlusLights (after the scene lights, before the probe
    // tail): no scene nodes, no editor entities - the GPU-side twin of
    // the particle demo. Purpose: STRESS the Forward+ tile lists (a
    // dense crowd in a small disc saturates every tile's light budget
    // and the per-tile cap; the fallback brute-force loop lights the
    // rest). Deterministic: a fixed golden-angle spiral seeds the
    // placement, and the optional animation advances with the frame time
    // (fixed dt headless - byte-identical captures, like the particles).
    // TOURMALINE_LIGHT_CROWD=<n> pins the crowd headless for benches.
  public:
    struct LightDemo {
        bool enabled = false; // off by default (stress tool, not content)
        int count = 32;       // lights in the crowd (capped on upload)
        float radius = 10.0f; // spawn spiral radius around `center`
        float height = 2.5f;  // base height above `center`
        float bob = 1.2f;     // animated height oscillation (m)
        // Candela per light. Physically-scaled: the default sun is 10000
        // lux, so a tens-of-cd bulb is invisible outdoors (the original 24
        // read as "the crowd does not spawn"). 20k cd reads clearly in
        // sunlit scenes and is still sane in a night scene.
        float intensity = 20000.0f;
        float range = 6.0f;                 // per-light cutoff radius (m)
        float speed = 0.35f;                // orbit rad/s (0 = frozen crowd)
        float hueSpread = 0.55f;            // per-light hue spread around baseHue
        float baseHue = 0.08f;              // base hue (0.08 = warm ember)
        glm::vec3 center{0.0f, 0.0f, 0.0f}; // crowd center (world)
        // Crowd shadow participation: when on, the first `shadowCount`
        // crowd lights (strided across the spiral for even spatial spread)
        // carry the kForwardPlusFlag_CastShadow request so the SAME
        // point-shadow selection + six-cube-face-tile atlas picks them up
        // like authored point lights. The cap keeps a 96-light crowd from
        // claiming the whole point atlas budget (the global m_pointShadowMax
        // still tops the selection; a flagged crowd light costs SIX
        // cube-face tiles + six depth passes per frame). Requires the Point
        // shadows toggle in Spot Shadows (the atlas gate).
        bool castShadows = false; // off by default (stress tool, not content)
        int shadowCount = 2;      // crowd lights requesting shadows (stride-spread)
    };
    LightDemo& LightCrowdSettings() {
        return m_lightDemo;
    }
    uint32_t LightCrowdCount() const {
        return m_lightCrowdCount;
    }
    bool DebugPanelOpen() const {
        return m_debugPanelOpen;
    }

  private:
    LightDemo m_lightDemo{};
    // Crowd lights actually appended this frame (spawned-report readout;
    // the count caps at FP_MAX_BUILD_LIGHTS minus the scene lights).
    uint32_t m_lightCrowdCount = 0;

    // The live Forward+ point/spot set the frame built (the scene's
    // lights; the spawn helper appends to it directly - one list, one
    // count, no separate light category).
    uint32_t m_fpLightCount = 0;
    smvk::CubemapLibrary m_cubemaps{}; // reflection cubemaps for IBL
    // ---- Reflection cubemap UI + cached probe rows ----
    // Probe data rides the Forward+ light buffer as type-2 entries
    // (smvk::kForwardPlusProbe, appended post-selection in
    // UpdateForwardPlusLights): no probe storage buffer, no parallel tile
    // lists. m_cubemapProbes is the upload source (widest-first order, so
    // tile overflow keeps the widest entries); the overlay reads it too.
    bool m_cubemapEnabled = true;     // specular IBL on/off (UI)
    float m_cubemapIntensity = 1.0f;  // specular IBL scale (UI, FrameUniforms)
    float m_cubemapLodBias = 0.0f;    // added to roughness LOD (UI, FrameUniforms)
    int m_cubemapDebug = 0;           // 0 off, 1 cubemap-only, 2 probe weight (UI)
    bool m_cubemapShowProbes = false; // overlay: probe positions + influence rings (UI)
    // Chrome-ball visualization of the LOADED cubemap probes (see
    // Rendergraph/probeball.h): one lit sphere per baked capture, sampling
    // its own cubemap - a renderer-owned debug pass (zero scene footprint),
    // toggled from the App's panel (off by default: the clean look).
    bool m_cubemapShowBalls = false;
    smvk::probeball::ProbeBallVisual m_probeBalls{};
    // GI probe spheres (Rendergraph/giprobe.h - the ImGui probe-dot
    // overlay's 3D successor): the hardcoded icosphere + programs; the
    // pass gates on ShadersValid (a missing .spv only skips the
    // spheres). The per-volume instance tables are built lazily (see
    // EnsureGiProbeInstances).
    smvk::giprobe::GiProbeVisual m_giProbeVisual{};
    bool m_giProbeInstancesBuilt = false;

    // ---- DDGI (dynamic diffuse GI, Rendergraph/ddgi.h) ----------------
    // One probe VOLUME per occupied 64 m world subcell: each owns its
    // persistent irradiance + distance-moment buffers (double-buffered
    // history), the ray scratch, and the static DDGITrace + DDGIBlend
    // compute programs. The lit body finds the volume containing a pixel
    // via the VolumeDesc list (FrameUniforms::ddgiVolumes).
    std::vector<smvk::ddgi::Volume> m_ddgiVolumes;

    // ---- GPU probe pre-mix -------------------------------------------
    // The Remember Me architecture, GPU-only selection: the weights pass
    // reads the RESIDENT probe tail (the Forward+ light buffer - the GPU
    // system we already have; NO CPU classification anywhere) and blends
    // the top-K captures into ONE cubemap at the point of interest; the
    // material's single-fetch branch samples the blend with the dominant
    // probe's box parallax (read straight from the GPU-owned selection
    // buffer via the FrameUniforms BDA). The per-pixel walk stays as the
    // A/B comparison path (TOURMALINE_PROBE_PREMIX=0|1; the material
    // falls back to it whenever the pre-mix is off or the selection is
    // empty - the fallback is the zero-regression contract).
    uint8_t m_probeSweepKey = 0;
    float m_previousStorm = -1.f;
    glm::vec3 m_previousClimateScale{1.f};
    std::optional<glm::vec3> m_reflectionProbeFocus;
    bool m_probePremixEnabled = true;
    smvk::probepremix::ProbePremix m_probePremix{};
    // ---- JHFAA-style shading-normal validity correction ----------------
    // (shading_normal_fix.hlsli + docs/jhfaa_normal_fix.md; the
    // TOURMALINE_NORMAL_FIX / TOURMALINE_NORMAL_FIX_DEBUG pins). The
    // correction constrains the final shading normal (and therefore every
    // reflection vector derived from it) to physically valid directions
    // at silhouette pixels — the frame flags are the only consumer state.
    // Experimental: OFF by default while the A/B evaluation runs; the
    // pins exist so headless captures can compare the baseline and the
    // corrected image under identical conditions.
    bool m_normalFixEnabled = false;
    bool m_normalFixDebug = false;
    // GPU SKINNING (the Northlight compute box; Rendergraph/skinning.h):
    // the compute shader + the per-flight palette buffers. The driver
    // (the skinning block near the probe pre-mix append) runs per frame
    // over the world's skinned clusters.
    smvk::skinning::SkinVisual m_skinning{};
    // One parity pair per view, covering all resident skinned pages.
    smvk::Holder<smvk::BufferHandle> m_skinOutput;
    uint64_t m_skinHalfCapacity = 0;
    uint32_t m_skinHeapParity = 0;
    SkinOutputSpan m_skinLastSpan{};
    const tour::World* m_skinLastWorld = nullptr;
    uint64_t m_skinLastTopology = 0;
    bool m_skinFailed = false;
    // TMP-DIAG (TOURMALINE_SKINBOUNDS_DUMP=<frame>): the last ok skin push's
    // deformed half (handle + parity offset + bytes) for the post-Execute
    // sanity dump in DrawFrame — settles garbage-vs-legit for the far-out
    // cone axes + the knight's missing chunks (in the unlit view too ->
    // shared legs). Remove when the investigation closes.
    smvk::BufferHandle m_skinDumpBuf{};
    uint64_t m_skinDumpOff = 0;
    uint64_t m_skinDumpBytes = 0;
    float m_cubemapOverlayMaxDist = 80.0f; // overlay distance cutoff, meters (UI)
    uint32_t m_cubemapSampler = 0;         // clamp sampler for TextureCube (created once)
    struct CubemapProbeGpu {
        glm::vec4 posInfluence{0.0f}; // xyz = center (world), w = influence radius
        glm::vec4 fadeCubemap{0.0f};  // fade, day index, mip levels, night index (-1 if absent)
        glm::vec4 boxMinPad{0.0f};    // xyz = box min, w = resident pair weight
        glm::vec4 boxMaxPad{0.0f};    // xyz = depth-fitted box max (world), w = pad
    };
    static_assert(sizeof(CubemapProbeGpu) == 64);
    tour::ArenaFlatArray<CubemapProbeGpu> m_cubemapProbes;
    void LoadCubemaps();
    // Per-view GPU state, separate from the world's immutable spatial index.
    // A pin or a streamed row always owns both endpoints as one unit.
    struct ResidentCubemap {
        uint32_t row;
        smvk::CubemapEntry day, night;
        gi::ProbePair keys{};
        bool failed = false;
    };
    // Snapshot of the mounted level, refreshed only while inspecting the census.
    gi::ProbeCensus m_probeInventory{};
    void RefreshProbeInventory();
    void DrawProbeCensus();
    const tour::World* m_inventoryWorld = nullptr;
    std::weak_ptr<const worldchannels::CubemapField> m_inventoryField;
    uint64_t m_inventoryFrame = 0;
    size_t m_inventoryPageCount = 0;
    std::shared_ptr<const worldchannels::CubemapField> m_cubemapField;
    std::unique_ptr<worldchannels::DiffuseProbeGrid> m_diffuseGrid;
    bool m_hasDiffuseCaptures = false;
    bool m_solarProbes = false;
    gi::ProbePair CurrentSolarPair() const {
        return m_settings.TimeOfDay().blendProbes ? gi::SolarPair(m_clockLighting)
                                                  : gi::ProbePair{};
    }
    std::vector<ResidentCubemap> m_cubemapResidents;
    std::vector<ResidentCubemap> m_retiringCubemaps;
    std::optional<ResidentCubemap> m_stagedCubemap;
    std::vector<uint8_t> m_cubemapFailed;
    size_t m_cubemapFailureCount = 0;
    bool LoadCubemapRow(uint32_t row);
    bool RetargetCubemap(ResidentCubemap& entry, gi::ProbePair pair, bool pace = false);
    void UpdateProbeWeights(gi::ProbePair solar);
    float CubemapNightWeight() const {
        return m_clockLighting.active && m_settings.TimeOfDay().blendProbes
                   ? m_clockLighting.probeAlpha
                   : 0.0f;
    }
    uint32_t m_cubemapStreamBudget = 48; // resident non-pinned rows (UI)
    uint32_t m_cubemapStreamLoadsPerUpdate = 1;
    float m_cubemapStreamEvictRankSlack = 8.0f;
    float m_cubemapStreamEvictRangeMargin = 4.0f; // meters past fade
    bool m_cubemapStreamPrimed = false;           // first update fills synchronously
    void UpdateCubemapStreaming(const glm::vec3& eye);
    void RebuildCubemapProbeRows();
    // Probe entries appended to the FP light upload this frame (0 when
    // disabled or nothing loaded). The dispatch gate + the freshness bit
    // share this so shader and GPU lists can never disagree.
    uint32_t ProbeEntryCount() const {
        if (!m_cubemapEnabled || m_cubemapProbes.empty())
            return 0;
        return static_cast<uint32_t>(
            std::min<size_t>(m_cubemapProbes.size(), smvk::kForwardPlusMaxProbes));
    }
    // Single gate for the tile-bucketed probe path: the forward+ tile cull
    // files probe entries into the shared light tile lists, and
    // FrameUniforms.probeTileFresh publishes 1/0 so the lit shader and the
    // read hints can never disagree with the dispatch below.
    bool ProbeTileListsWanted() const {
        return ProbeEntryCount() > 0 && m_passes.forwardPlusCull &&
               m_viewportResources.forwardPlus.Valid();
    }
    uint32_t m_spotShadowCount = 0;    // shadowed spots this frame (tiles used)
    int32_t m_spotShadowMapIndex = -1; // bindless spot atlas, -1 = none
    tour::ArenaFlatArray<smvk::GpuCascadeDescription>
        m_spotShadowTiles; // spot tiles this frame (feed the spot RenderViews)
    // Point-light shadows (six cube-face tiles per light, same atlas):
    // frame numbering is spots first, faces after, so the combined tile
    // index of face f of light k is m_spotShadowCount + k*6 + f.
    uint32_t m_pointShadowLightCount = 0; // shadowed points this frame
    uint32_t m_pointShadowTileCount = 0;  // 6 * light count (face tiles used)
    tour::ArenaFlatArray<smvk::GpuCascadeDescription>
        m_pointShadowTiles; // face tiles this frame (feed the face RenderViews, CubemapFace order
                            // per light)
    // Total local-light shadow tiles this frame (spots + point faces): the
    // pc.spotShadowCount / DsPhasePush.spotShadowCount the shaders guard
    // tile indexing against (the array bound is kMaxLocalShadowTiles).
    uint32_t LocalShadowTileCount() const {
        return m_spotShadowCount + m_pointShadowTileCount;
    }
    // Shadow contribution culling: during shadow map rendering, cull casters
    // that can never shadow the MAIN camera's view. CASCADE views test
    // against m_casterContributionView - the main frustum swept toward the
    // sun (MakeCasterContributionView): the RAW frustum dropped casters
    // outside the camera that still cast INTO it (oblique sun - shadow pop
    // at the screen edges while moving the camera). SPOT views skip the
    // test entirely: the spot cone (their own view planes) is the exact
    // bound, and a sun-shaped sweep is the wrong geometry for a spot origin.
    bool m_shadowContributionCulling = true;
    // Per-frame caster contribution volume (built where the frame's views
    // are allocated, from mainRenderView + the sun's direction; see
    // MakeCasterContributionView). Consumed by BOTH caster paths: the
    // direct item-level cull (RecordShadowCastersDirect) and the indirect
    // mesh-bound discard (tour::BeginShadowView's contributionView).
    LocalShadowCandidates m_localShadowCandidates;
    smvk::RenderView m_casterContributionView{};
    bool m_casterContributionViewValid = false;
    // ---- EVSM (Exponential Variance Shadow Maps, prefiltered async) ----
    // Opt-IN (default OFF; the ImGui checkbox or TOURMALINE_EVSM=1). When
    // enabled (and the device supports RG32F 2xMSAA moments), the
    // main view's cascade/spot depth passes are replaced by EVSM moment
    // passes (RG32F 2xMSAA + resolve) followed by separable Gaussian blur
    // passes marked AsyncCompute. The blur runs on the dedicated compute
    // queue (G1/C/G2 split submit, SameFrame default — no shadow lag); the
    // OneFrameLag pipeline stays available in the UI. shadow_map_index
    // fields then address the blurred atlas; FrameUniforms.evsmMode tells
    // shaders. Falls back to PCF automatically when unsupported/invalid.
    // MAIN-view only: the multiview secondary views always keep their PCF
    // depth atlases (the moment atlases are per-view memory giants).
    bool m_evsmEnabled = false; // user toggle (ImGui); effective only if supported
    // SameFrame default: moments are blurred on the true-async compute
    // queue and consumed by this frame's lighting (no shadow lag/wobble).
    // OneFrameLag remains in the ImGui combo for overlap comparison.
    smvk::EvsmPipelineMode m_evsmPipeline = smvk::EvsmPipelineMode::SameFrame;
    // Directional sampling descriptors for OneFrameLag: the blurred atlas
    // read by lighting trails one flight slot, so it was baked with LAST
    // frame's cascade fit — the sampling copy of
    // GpuDirectionalLightDescription must trail one frame too or the
    // receiver projection disagrees with the stale map content (EVSM-only
    // acne under camera motion). SameFrame uploads the current fit.
    smvk::GpuDirectionalLightDescription m_dirSamplePrev{};
    bool m_dirSamplePrevValid = false;
    // Soft shadows: artistic scalar over the physical penumbrae —
    // directional uses the sun disc angular radius (environment
    // sunDiscSizeDeg) projected per cascade; spots use the emitting-sphere
    // diameter (m_evsmSpotLightSize) with PCSS similar-triangles. 0 = hard.
    float m_evsmSoftness = 1.0f;
    float m_evsmSpotLightSize = 0.35f; // m, matches the demo PCSS light size
    uint32_t m_evsmDirTileLimit = 0;   // 0 = mirror the PCF cascade resolution
    uint32_t m_evsmLocalTileLimit = 0; // 0 = mirror the PCF spot resolution
    uint32_t EvsmDirTileResolution() const {
        return CappedEvsmTileResolution(m_cascadeResolution, m_evsmDirTileLimit);
    }
    uint32_t EvsmLocalTileResolution() const {
        return CappedEvsmTileResolution(m_spotShadowResolution, m_evsmLocalTileLimit);
    }
    // ---- Directional CSM tuning (UI, Quality tab) ----
    // Tile resolution recreates the depth + EVSM moment atlases on change
    // (one-time hitch via the idempotent per-frame Ensure).
    shadow_pages::Mode m_shadowMaps = shadow_pages::Mode::Cascades;
    float m_shadowPageMetres = 40.f;
    shadow_pages::Table m_shadowTable;
    shadow_pages::Request m_shadowReadback;
    bool VirtualShadows() const {
        return m_shadowMaps != shadow_pages::Mode::Cascades && m_passes.directionalShadows &&
               !EvsmActive() && !m_rayTracedSunShadowsEnabled;
    }
    uint32_t m_cascadeResolution = 1024;   // per-cascade tile (512..4096; canon = PS5-quality 1024)
    uint32_t m_spotShadowResolution = 512; // per-spot tile (256..1024; canon = PS5-quality 512)
    // Split blend for ComputeCascadeSplits: 0 = linear, 1 = logarithmic.
    float m_cascadeLambda = 0.8f;
    // Shadow range cap (m). 0 = scene farClip; otherwise clamped to
    // [near + 1, scene farClip] and used as the split far plane, so the
    // cascades concentrate where the slider says.
    float m_cascadeMaxDistance = 0.0f;
    // Multipliers over the engine's per-cascade auto bias (texel-scaled:
    // normalBias = 1 world-space texel; depth bias = 0.5 texel / actual Z range).
    float m_cascadeDepthBiasScale = 1.0f;
    float m_cascadeNormalBiasScale = 1.0f;
    // Effective split far plane (see m_cascadeMaxDistance). The default
    // (no slider) caps the CSM coverage at a sane near-range distance
    // instead of the full far clip: a multi-km open-world far clip would
    // stretch the cascades over the whole island and rasterize every caster
    // (the shadow map spends its texels on kilometres of nothing). Small
    // scenes keep their far clip unchanged (min of the two).
    float CascadeFar() const {
        if (m_cascadeMaxDistance > 0.0f)
            return std::clamp(m_cascadeMaxDistance, default_near_clip + 1.0f, m_sceneFarClip);
        return std::min(m_sceneFarClip, 1200.0f);
    }
    // Live tile extent (atlas after Ensure; falls back to the selected
    // resolution before the first Ensure).
    smvk::Extent2D CascadeTileExtent() const {
        const auto& atlas = m_viewportResources.directionalShadows;
        if (atlas.tileExtent.width != 0 && atlas.tileExtent.height != 0)
            return atlas.tileExtent;
        return {m_cascadeResolution, m_cascadeResolution};
    }
    // Last built per-cascade splits + applied biases (filled by
    // UpdateLights every frame; read by the shadow UI sections).
    float m_cascadeSplitsDbg[5] = {};
    float m_cascadeBiasDbg[4] = {};
    float m_cascadeNormalBiasDbg[4] = {};
    // Per-cascade shadow-map texel density (tileExtent / orthoWidth, texels per
    // world unit). The shadow work-select uses this (light-space texel
    // footprint) for LOD selection instead of the main-view pixel metric.
    float m_cascadeTexelDensity[4] = {};
    // ---- SDSM (Sample Distribution Shadow Maps) ----
    // GPU-driven, distribution-based cascade fitting:
    //  - sdsm_stats.cs.hlsl reduces the CURRENT frame's render depth every
    //    frame (decimated min/max + a 64-bin log2 view-depth histogram per
    //    group; a dedicated one-pass reduce because the occlusion HZB is
    //    min-only + sky-poisoned and the MAX pyramid is SSR-conditional).
    //  - The stats ride an OWN async readback ticket submitted every
    //    frame (not the shared every-4th batch) -> ONE-FRAME latency:
    //    current-frame measurement, next-frame fit.
    //  - UpdateLights merges the 256 partial histograms on the CPU and
    //    fits the split range from the 1%/99% PERCENTILE range (the
    //    histogram point: one tiny distant object must not dictate the
    //    whole range), padded and clamped to [nearClip, CascadeFar()].
    //  - Temporal stabilization: the applied range follows the measured
    //    range with asymmetric hysteresis (instant expand — never clip a
    //    receiver; slow contract ~2%/frame — projections don't swim) and
    //    is quantized to 0.25 m steps (tiny distribution changes don't
    //    move the light projections at all).
    //  - CUT/discards: a camera teleport (per-frame position jump), stale
    //    stats, or a measured range escaping the applied one by >30%
    //    discards the hysteresis history. A teleport additionally cools
    //    down on the fixed heuristic range for 2 frames — the 1-frame-old
    //    stats describe the OLD view, so they are wrong for the new one;
    //    the fresh post-cut stats snap in after the cooldown.
    static constexpr uint32_t kSdsmGroups = 256; // must match SDSM_GROUPS (sdsm_stats.cs.hlsl)
    static constexpr uint32_t kSdsmBins = 64;    // must match SDSM_BINS (sdsm_stats.cs.hlsl)
    static constexpr uint32_t kSdsmGroupBytes =
        2 * sizeof(float) + kSdsmBins * sizeof(uint32_t); // 264: must match HLSL SdsmGroupStats
    static constexpr uint32_t kSdsmStatsBytes = kSdsmGroups * kSdsmGroupBytes;
    static constexpr uint32_t kShadowFeedbackBytes = shadow_pages::Bins * sizeof(uint32_t);
    static constexpr uint32_t kSdsmCapacity = kSdsmStatsBytes + kShadowFeedbackBytes;
    struct SdsmStatsPush {
        uint64_t stats = 0; // BDA of the per-flight SdsmStatsOut buffer
        uint32_t depthIndex = UINT32_MAX;
        float zNear = 0.01f;
        float zFar = 100.0f;
        uint32_t width = 0;
        uint32_t height = 0;
        uint32_t stride = 1;
        uint32_t feedback = 0;
        uint32_t reserved[3]{};
        glm::vec4 pageX{}, pageY{}, pageW{};
    };
    static_assert(offsetof(SdsmStatsPush, pageX) == 48 && sizeof(SdsmStatsPush) == 96);

    // ---------------------------------------------------------------
    // Static record functions (compiled render graph ABI). Non-capturing
    // RecordFns: the immutable config is the WorldRenderer (PassData::config
    // = this); per-frame data rides a per-flight slot (PassFrameData<T>).
    // ---------------------------------------------------------------
    struct MeshParticlesCullFrame {
        smvk::MeshParticlesCullPush push{};
    };
    struct MeshParticlesPrefixFrame {
        smvk::MeshParticlesPrefixPush push{};
    };
    struct MeshParticlesScatterFrame {
        smvk::MeshParticlesScatterPush push{};
    };
    struct MeshParticlesBuildFrame {
        tour::PlacementDrawBuildPush push{};
    };
    struct SdsmFrame {
        smvk::ShaderProgram* program = nullptr;
        SdsmStatsPush push{};
    };
    static void RecordMeshParticlesCull(smvk::CommandBuffer&,
                                        const smvk::FrameContext&,
                                        const smvk::PassData&);
    static void RecordMeshParticlesPrefix(smvk::CommandBuffer&,
                                          const smvk::FrameContext&,
                                          const smvk::PassData&);
    static void RecordMeshParticlesScatter(smvk::CommandBuffer&,
                                           const smvk::FrameContext&,
                                           const smvk::PassData&);
    static void RecordMeshParticlesBuild(smvk::CommandBuffer&,
                                         const smvk::FrameContext&,
                                         const smvk::PassData&);
    static void RecordSdsm(smvk::CommandBuffer&, const smvk::FrameContext&, const smvk::PassData&);
    struct ParticlesEmitFrame {
        smvk::ParticlesEmitPush push{};
        uint32_t contactCount = 0;
    };
    struct ParticlesSimFrame {
        smvk::ParticlesSimPush push{};
    };
    struct MeshParticlesEmitFrame {
        smvk::MeshParticlesEmitPush push{};
    };
    struct MeshParticlesSimFrame {
        smvk::MeshParticlesSimPush push{};
    };
    static void RecordParticlesEmit(smvk::CommandBuffer&,
                                    const smvk::FrameContext&,
                                    const smvk::PassData&);
    static void RecordParticlesSim(smvk::CommandBuffer&,
                                   const smvk::FrameContext&,
                                   const smvk::PassData&);
    static void RecordMeshParticlesEmit(smvk::CommandBuffer&,
                                        const smvk::FrameContext&,
                                        const smvk::PassData&);
    static void RecordMeshParticlesSim(smvk::CommandBuffer&,
                                       const smvk::FrameContext&,
                                       const smvk::PassData&);
    struct ParticlesDrawFrame {
        smvk::ParticlesDrawPush push{};
        bool mixed = false;
    };
    static void RecordParticlesDraw(smvk::CommandBuffer&,
                                    const smvk::FrameContext&,
                                    const smvk::PassData&);
    struct SnapshotCopyFrame {
        size_t slot = 0;
        smvk::Extent2D outExtent{};
    };
    static void RecordSnapshotCopy(smvk::CommandBuffer&,
                                   const smvk::FrameContext&,
                                   const smvk::PassData&);
    struct FogShadowFrame {
        IRenderer::PushConstants fogPC{};
    };
    static void RecordFogShadow(smvk::CommandBuffer&,
                                const smvk::FrameContext&,
                                const smvk::PassData&);
    // GPU-scene cascade draw helper (hoisted from WorldRendererGpuSceneCascades.inl
    // so the shadow record functions can reach it as a member).
    struct GpuCascadeSubmission {
        // An empty selection owns its GPU casters without any buffers.
        // Leave ready false so it cannot enqueue indirect reads or draws.
        bool culledAll = false;
        bool ready = false;
        bool counted = false;
        smvk::BufferHandle commands{};
        tour::gpu_scene::RasterVsPush vs{};
        uint32_t capacity = 0;
        smvk::LogicalBufferHandle indirectLogical{}, workLogical{}, viewLogical{};
        smvk::LogicalBufferHandle expandedLogical{};
        std::span<const GpuCascadeSubmission> additional{}; // frame arena, same cascade
    };
    void RecordGpuCascade(smvk::CommandBuffer& cmd,
                          const IRenderer::PushConstants& scenePC,
                          const GpuCascadeSubmission& sub,
                          const smvk::MSAASettings& msaa,
                          uint32_t batchIndex = 0,
                          uint32_t batchCount = 1);
    static void HintGpuCascade(smvk::RenderPass& pass, const GpuCascadeSubmission& sub);
    struct ShadowCascadeFrame {
        IRenderer::PushConstants cascadePC{};
        uint32_t casterViewIndex = UINT32_MAX;
        uint32_t placementFlight = 0;
        uint32_t placementCascade = UINT32_MAX;
        bool tsBegin = false;
        bool tsEnd = false;
        bool evsm = false;
        uint32_t batchIndex = 0;
        uint32_t batchCount = 1;
        GpuCascadeSubmission gpuCascade{};
    };
    static void RecordShadowCascade(smvk::CommandBuffer&,
                                    const smvk::FrameContext&,
                                    const smvk::PassData&);
    struct ShadowCasterFrame {
        smvk::ShaderProgram* program = nullptr;
        IRenderer::PushConstants pc{};
        uint32_t casterViewIndex = UINT32_MAX;
        bool tsBegin = false;
        bool tsEnd = false;
        bool evsm = false;
    };
    static void RecordShadowCaster(smvk::CommandBuffer&,
                                   const smvk::FrameContext&,
                                   const smvk::PassData&);
    struct MotionFrame {
        bool cameraSeeded = false;
        IRenderer::PushConstants motionPC{};
        bool gpuSceneMotionActive = false;
        bool motionOwnsGpuSources = false;
        tour::gpu_scene::TaskMeshGpuPush taskMeshPush{};
        smvk::BufferHandle taskMeshIndirect{};
        uint64_t renderViewsAddress = 0;
        uint32_t mainRenderView = 0;
        uint64_t frameUniformsAddress = 0;
        smvk::RenderView liveMainCullView{};
        bool motionRasterTwoSided = false;
        bool motionRasterMasked = false;
        bool motionRasterMaskedTwoSided = false;
        // Indexed-raster (non-task/mesh) batched motion: reuse the raster
        // work/instance/indirect streams with the motion VS, so the indexed
        // leg submits a few indirect draws instead of a per-node walk.
        bool rasterMotionActive = false;
        smvk::BufferHandle rasterMotionCommands{};
        uint32_t rasterMotionPackedOffset = 0;
        uint32_t rasterMotionCommandCount = 0;
        tour::gpu_scene::RasterMotionVsPush rasterMotionPush{};
        // The task/mesh motion leg must re-rasterize the SAME set the Main
        // pass drew: mirror Main's temporalPhase (3 = temporal survivor set,
        // 0 = normal cull) so the task shader keeps identical meshlets.
        bool sceneTaskTemporalActive = false;
    };
    static void RecordMotion(smvk::CommandBuffer&,
                             const smvk::FrameContext&,
                             const smvk::PassData&);
    // Publishes the previous frame's instance transforms + camera-relative
    // view to the per-flight GPU buffers the batched motion VS reads. The
    // task/mesh prep publishes these inline; the indexed-raster motion leg
    // (no task/mesh plan) calls this from the motion-pass construction so its
    // RasterMotionVsPush carries valid prevTransforms/prevView BDAs. No-op
    // when there is no history (first frame / camera cut).
    void PublishGpuScenePrevTransforms(uint32_t flight);
    // CPU-authored debug line range (hoisted from RenderFrame so the Main
    // record function can carry it as an arena span).
    struct DebugDrawRange {
        uint32_t first = 0, count = 0;
        glm::vec3 color{1.0f};
        tour::DebugDepthMode depth = tour::DebugDepthMode::Tested;
        smvk::PrimitiveTopology topology = smvk::PrimitiveTopology::LineList;
    };
    struct MainFrame;
    bool PrepareGpuBlendOrder(uint32_t flight, const smvk::RenderView& view, uint32_t giVariant);
    void AuditGpuBlendOrder(uint32_t flight, const smvk::RenderView& view);
    bool EnsureBlendOutput(uint32_t flight,
                           size_t commandBytes,
                           size_t workBytes,
                           size_t scratchBytes = 0,
                           size_t overrideBytes = 0);
    bool PrepareSortedBlends(uint32_t flight, smvk::RenderPass& pass, MainFrame& frame);
    struct MainFrame {
        IRenderer::PushConstants pc{};
        // The settings UI can switch views after graph setup but before
        // recording. Bind only the variants prepared for this frame.
        ViewMode debugView = ViewMode::Lit;
        bool rayRaster = false;
        bool rayContextGround = false;
        uint32_t rayRasterLayers = 0;
        uint32_t rayHullOpacity = 255;
        int meshletMode = 0;
        bool wireframe = false;
        uint32_t waterReflection = UINT32_MAX;
        bool useMsaa = false;
        bool writeOpaqueDepth = true;
        uint32_t gfxSlot = UINT32_MAX;
        bool sceneRasterActive = false;
        bool sceneTaskActive = false;
        bool sceneNativeSuffix = false;
        uint32_t sceneGiVariant = 0;
        bool sceneTaskTemporalActive = false;
        bool maskedDepthReplay = false;
        tour::gpu_scene::TaskMeshDispatchPlan sceneTaskPlan{};
        bool sceneRasterTwoSided = false;
        bool sceneRasterMasked = false;
        bool sceneRasterMaskedTwoSided = false;
        bool sceneRasterProjectLit = false;
        smvk::BufferHandle sceneRasterCommands{};
        uint32_t sceneRasterPackedOffset = 0;
        uint32_t sceneRasterCommandCount = 0;
        tour::gpu_scene::RasterVsPush sceneRasterVsPush{};
        // Stage-B transparent GPU draw (gpu_bucket): the drawbuild's command
        // buffer + GPU-resident far-to-near count + the reordered work BDA for
        // the raster VS. The count is consumed by DrawIndexedIndirectCount (no
        // host readback).
        bool sceneTransparentActive = false;
        bool sortedBlends = false;
        bool countedBlends = false;
        uint32_t sortedBlendLimit = 0;
        std::span<const SortedBlendRun> sortedBlendRuns{};
        smvk::BufferHandle sceneTransparentCommands{};
        smvk::BufferHandle sceneTransparentCountBuffer{};
        uint64_t sceneTransparentCountOffset = 0;
        uint32_t sceneTransparentMaxCount = 0;
        tour::gpu_scene::RasterVsPush sceneTransparentVsPush{};
        uint64_t renderViewsAddress = 0;
        uint32_t mainRenderView = 0;
        uint32_t selectionLineVerts = 0;
        glm::mat4 frameViewProj{1.0f};
        float debugGain = 1.f; // Inverse of the exposure captured for tonemapping.
        std::span<const DebugDrawRange> debugDrawRanges;
        uint32_t debugDrawFlight = 0;
        smvk::RenderView transparentCullView{};
        smvk::RenderView relativeBlendView{};
        smvk::RenderView liveMainCullView{};
        uint64_t mainSkinBda = 0;
        uint32_t mainSkinBase = UINT32_MAX;
        bool mainSkinValid = false;
        uint32_t placementFlight = 0;
    };
    static void RecordMain(smvk::CommandBuffer&, const smvk::FrameContext&, const smvk::PassData&);
    // Must mirror the HLSL SdsmGroupStats (264 bytes).
    struct SdsmGroupStats {
        float minV = 0.0f;
        float maxV = 0.0f;
        uint32_t bins[kSdsmBins] = {};
    };
    static_assert(sizeof(SdsmGroupStats) == kSdsmGroupBytes,
                  "SDSM group stats must mirror the HLSL SdsmGroupStats (264 bytes)");
    // Raw measured range (from the last completed stats readback).
    bool m_sdsmEnabled = false;    // TOURMALINE_SDSM=0/1 override at init; UI toggle
    bool m_sdsmStatsValid = false; // a completed readback exists
    float m_sdsmMin = 0.0f;        // measured true min/max view depth
    float m_sdsmMax = 0.0f;
    float m_sdsmPctMin = 0.0f; // measured 1%/99% percentile range
    float m_sdsmPctMax = 0.0f;
    uint64_t m_sdsmMeasureFrame = 0; // frame whose depth the consumed stats measured
    bool m_sdsmLogged = false;       // one-shot fit log
    // Hysteresis state (the APPLIED range; see the block comment above).
    bool m_sdsmAppliedValid = false;
    float m_sdsmAppliedMin = 0.0f;
    float m_sdsmAppliedMax = 0.0f;
    uint32_t m_sdsmCutCooldown = 0; // teleport cooldown: heuristic range frames
    glm::vec3 m_sdsmLastCamPos{0.0f};
    bool m_sdsmLastCamPosValid = false;
    // Sun light direction (from the sun toward the scene, -SunDirectionToSun).
    // Cached here so the GPU-scene shadow cascade cull can use it for the
    // fast "furthest visible depth" early-out (shadow-away-from-camera test).
    glm::vec3 m_sunLightDir{0.0f, -1.0f, 0.0f};
    // Cached merged shadow-caster AABB (UpdateLights' caster-aware cascade
    // depth fit). Topology-stable: recomputed only when the world's topology
    // revision advances (the same signal the GPU scene uses), so the per-frame
    // full-caster walk is O(1) for static scenes instead of O(casters).
    // Dynamic/rigid-moving casters are out of scope (see World::ComputeSceneBounds).
    smvk::ShadowCasterFitBounds m_casterFitBoundsCache{};
    uint64_t m_casterFitBoundsRevision = 0;
    // Per-flight stats buffers + the readback plumbing (own ticket).
    smvk::Holder<smvk::BufferHandle> m_sdsmStatsBuffers[2]{};
    tour::ArenaFlatArray<uint8_t> m_pendingSdsmStats; // kSdsmCapacity; readback destination
    uint64_t m_sdsmReadbackTicket = 0;                // own 1-in-flight async ticket
    uint32_t m_sdsmReadbackSlot = 0;                  // flight slot the ticket copies
    bool m_sdsmStatsArmed = false;                    // the stats pass ran this frame
    bool EvsmActive() const {
        return m_evsmEnabled && m_viewportResources.evsmDir.Valid() &&
               m_viewportResources.evsmDir.ShadersValid() && m_viewportResources.evsmSpot.Valid() &&
               m_viewportResources.evsmSpot.ShadersValid();
    }
    // Sun contact shadows: THE shared frame-uniform-publish + pass-emission
    // gate. Both sites must call this same predicate - the probe-premix
    // lesson: if the publish (frame.contactShadowIndex) and the emission
    // disagree, Main's lit body samples a stale or never-written
    // visibility texture. frameUniformsAddress is asserted at AddPass
    // instead (it is computed after the uniform fill).
    // The debug-view term: the OTHER views replace Main's lit FS (the
    // march's output would be unwritten cargo), but THIS effect's own
    // contribution view SAMPLES the visibility - the pass stays live
    // under it (the Ssgi-views-keep-their-inputs pattern; the SSR
    // contribution view chose re-tracing instead - this is cheaper).
    bool RayTracedSunShadowsActive() const {
        return (m_rayTracedSunShadowsEnabled || RayCamera()) && m_context &&
               m_context->SupportsRayQueries() && m_context->RayTracingWorldReady() &&
               m_viewportResources.contactShadows.RayShadersValid();
    }
    smvk::ContactShadowDesc SunShadowTraceDesc() const {
        smvk::ContactShadowDesc d{};
        const bool ray = RayTracedSunShadowsActive();
        const bool wantsRay = (m_rayTracedSunShadowsEnabled || RayCamera()) && m_context &&
                              m_context->SupportsRayQueries() &&
                              m_viewportResources.contactShadows.RayShadersValid();
        d.maxDistance = ray ? m_rayTracedSunShadowDistance : m_contactShadowMaxDistance;
        d.thickness = m_contactShadowThickness;
        d.startBias = ray ? m_rayTracedSunShadowBias : m_contactShadowStartBias;
        d.steps = uint32_t(m_contactShadowSteps);
        d.resolutionDivisor = uint32_t(wantsRay ? m_rayTracedSunShadowResolutionDivisor
                                                : m_contactShadowResolutionDivisor);
        return d;
    }
    bool TerrainScreenShadows() const {
        return m_passes.terrain && m_terrainEnabled && m_terrain.valid &&
               !RayTracedSunShadowsActive() && !RayCamera() &&
               m_debugView != ViewMode::ContactShadows;
    }
    bool ContactShadowsActive() const {
        return m_passes.contactShadows &&
               (m_contactShadowsEnabled ||
                ((m_rayTracedSunShadowsEnabled || RayCamera()) && m_context &&
                 m_context->SupportsRayQueries() &&
                 m_viewportResources.contactShadows.RayShadersValid())) &&
               m_viewportResources.contactShadows.Valid() &&
               m_viewportResources.renderDepth.bindlessIndex != UINT32_MAX &&
               !m_viewportResources.renderDepth.logicalView.empty() &&
               (!DebugVisualizationActive() || m_debugView == ViewMode::ContactShadows ||
                RayCamera());
    }
    // The TLAS, tracing passes and lit bindings share the same selection.
    // Capture data opts a scene into near GI independently of terrain SH9.
    bool HasNearGiSource() const {
        return m_hasDiffuseCaptures || m_ddgiBakedPagesLoaded;
    }
    bool BakedDdgiAvailable() const;
    bool HasNearbyBakedDdgi() const;
    const char* DebugViewUnavailable(ViewMode mode) const;
    // Keep baked page publication independent of live capability. Explicit
    // headless source selections retain their legacy behavior.
    DdgiPolicy ActiveDdgiPolicy() const {
        if (m_ambientMode != AmbientMode::All || m_headlessPins.ambient || m_headlessPins.gi ||
            m_headlessPins.ddgi || m_headlessPins.ddgiBakedOnly || m_headlessPins.iblKilled)
            return DdgiPolicy::Default;
        return m_ddgiPolicy;
    }
    bool NearDdgiRequested() const {
        const auto policy = ActiveDdgiPolicy();
        if (policy != DdgiPolicy::Default)
            return policy == DdgiPolicy::Hybrid && m_settings.NearDdgiEnabled();
        if (m_ambientMode == AmbientMode::DdgiHybrid)
            return m_settings.NearDdgiEnabled();
        return m_ambientMode == AmbientMode::All && HasNearGiSource() &&
               m_settings.NearDdgiEnabled() && m_headlessPins.ddgi != OnOffPin::Off;
    }
    bool DdgiRequested() const {
        return ActiveDdgiPolicy() != DdgiPolicy::Default || m_ambientMode == AmbientMode::Ddgi ||
               m_ambientMode == AmbientMode::DdgiBaked ||
               m_ambientMode == AmbientMode::DdgiHybrid || NearDdgiRequested() ||
               (m_ambientMode == AmbientMode::All && m_headlessPins.ddgiBakedOnly);
    }
    bool LiveDdgiRequested() const {
        if (ActiveDdgiPolicy() != DdgiPolicy::Default)
            return NearDdgiRequested();
        if (m_ambientMode == AmbientMode::DdgiHybrid)
            return m_settings.NearDdgiEnabled();
        return DdgiRequested() && m_ambientMode != AmbientMode::DdgiBaked &&
               !m_headlessPins.ddgiBakedOnly;
    }
    bool DdgiActive() const {
        return LiveDdgiRequested() && m_context && m_context->SupportsRayQueries() &&
               m_context->RayTracingWorldReady() && m_world != nullptr && !m_ddgiVolumes.empty() &&
               m_ddgiVolumes.front().ready;
    }
    // Direct-path EVSM moment recording: depth-only 2x MSAA through the
    // PCF shadow programs (RecordShadowCastersDirect with Count2 MSAA) —
    // the per-sample resolve (evsm_resolve.cs.hlsl) reconstructs the
    // moments from the MSAA depth right after the caster passes.
    smvk::RenderViewSet
        m_renderViews{}; // per-frame virtual cameras: main view + shadow cascade/spot views
    // Sync owner of a frame: fb.swapchain when the host supplied one
    // (the element contract — the host acquires), else the borrowed
    // host swapchain (init-time sizing). RenderFrame must resolve EVERY
    // per-frame sync property (extent, formats, flights) through these —
    // so the renderer stays oblivious to who acquired the frame.
    smvk::Swapchain* FrameSync(const smvk::Framebuffer& fb) const {
        return fb.swapchain ? fb.swapchain : m_swapchain;
    }
    smvk::Extent2D FrameSwapExtent(const smvk::Framebuffer& fb) const {
        if (const smvk::Swapchain* s = FrameSync(fb))
            return s->GetExtent();
        return smvk::Extent2D{0, 0};
    }
    smvk::Format FrameSurfaceFormat(const smvk::Framebuffer& fb) const {
        if (const smvk::Swapchain* s = FrameSync(fb))
            return s->GetSurfaceFormat();
        return smvk::Format::Undefined;
    }
    smvk::Format FrameDepthFormat(const smvk::Framebuffer& fb) const {
        if (const smvk::Swapchain* s = FrameSync(fb))
            return s->GetDepthFormat();
        return smvk::Format::Undefined;
    }
    uint32_t FrameFlights(const smvk::Framebuffer& fb) const {
        if (const smvk::Swapchain* s = FrameSync(fb))
            return s->framesInFlight();
        return 0;
    }
    // This frame's layer rect clamped into the sync-owner extent (full swap
    // when unset). Swap writes (tonemap / SMAA resolve / UI composite)
    // confine to it via pass SetOffset/SetExtent with Load semantics; the
    // camera aspect + render extent derive from it.
    LayerRect ClampedLayer(const smvk::Framebuffer& fb) const {
        return ClampLayerRect(m_layerRect, FrameSwapExtent(fb));
    }
    LayerRect m_layerRect = LayerRect::Full();
    // The renderer's content overlay (loose content/ + the project root
    // below it), mounted into the CALLER'S
    // vfs (OverlayVfs is non-copyable).
    void MountContentVfs(smvk::OverlayVfs& vfs) const;
    // ---- GeometryFX-style per-view filter (clustered, see App/renderer.h) ----
    tour::GfxRenderer m_gfxRenderer{};
    uint32_t m_selectedNode = UINT32_MAX; // editor selection; no App overlay
    smvk::Holder<smvk::BufferHandle> m_selectionLineBuffer;
    // Temporary debug-line uploads are isolated by frame-in-flight.
    std::vector<smvk::Holder<smvk::BufferHandle>> m_debugDrawGpuLines;
    tour::ArenaFlatArray<uint32_t> m_debugDrawGpuCapacity;
    // Last retained-shape revision uploaded to each flight's buffer;
    // 0 is invalid/uninitialized. Transient game debug streams bypass cache.
    tour::ArenaFlatArray<uint64_t> m_debugDrawGpuRevisions;

    // ProjectLit family fallback diagnostic (see MaterialUsesProjectLit):
    // the "family modules not loaded" report fires once per session, not
    // per material per frame.
    bool m_projectLitFallbackWarned = false;
    // HOT-SWAP regression pin (TOURMALINE_SHADER_SWAP=<frame>): forces a
    // full lit-family swap at that frame's boundary — same-byte modules,
    // fresh handles, fresh pipelines — proving the swap's frame safety
    // headless (the TOURMALINE_GI_HOTSWAP discipline). -1 = off.
    int m_shaderSwapFrame = -1;
    // Task-less mesh-shader main leg (opaque ranges, mesh
    // FS twins for base/sg/gi variants). False or unsupported device =
    // indexed multi-draws (CPU fallback).
    bool m_useGfxMesh = true;
    // Direct caster recording, both phases (opaque VS-only + masked
    // alpha-test): the full legacy loop when the filter is off, and the
    // unfiltered-caster fallback inside the indirect tile passes
    // (skipFiltered=true skips registered meshes — they are covered by
    // the per-view command list).
    void RecordShadowCastersDirect(smvk::CommandBuffer& cmd,
                                   smvk::ShaderProgram& opaqueProgram,
                                   const IRenderer::PushConstants& pc,
                                   uint32_t casterViewIndex,
                                   bool skipFiltered,
                                   const smvk::MSAASettings& msaa = smvk::MSAASettings{},
                                   bool skipGpuSceneOwned = false);
    // The coarse VOLUMETRIC shadow tile's caster recorder (the fog
    // god-ray pass): ONLY the CastVolumetricShadow-marked items (the
    // scene flag's prefiltered walk - large occluders by design, never
    // the full surface caster set), Opaque-only (buildings have no
    // cutout), front-face-culled depth-only (the cascade passes' own
    // anti-acne program). No per-item frustum cull for v1: the marked
    // set is small by design and the ortho clip handles the rest (the
    // plan's "a CPU-built caster list is acceptable").
    void RecordVolumetricShadowCasters(smvk::CommandBuffer& cmd,
                                       smvk::ShaderProgram& opaqueProgram,
                                       const IRenderer::PushConstants& pc);
    tour::LinearPtr<smvk::ThreadPool> m_shadowWorkers;
    std::vector<std::future<void>> m_shadowFutures;
    // Last main-view consumers, independent of the requested visibility policy.
    tour::VisibilityPlan m_lastVisibility{};
    // Thresholds for the dedicated occluder pass. Shared camera depth and
    // terrain visibility instead follow the per-consumer visibility policy.
    float m_hizOccluderMinPixels = 24.0f; // projected bound-diameter threshold (px)
    float m_hizOccluderMinRadius = 0.5f;  // world-space bound-radius threshold (m)
    bool m_useFilteredMotion = true;      // false = motion stays fully direct
    // ---- Meshlet/cone debug views (see App/renderer.h debug programs) ----
    // m_debugView selects the Main opaque program (F1..F6); anything but Lit
    // bypasses the GPU filter with direct draws so culled data stays visible.
    ViewMode m_debugView = ViewMode::Lit;
    // Text-only stats HUD (top-left overlay, Ctrl+T): framerate, GPU,
    // camera, filter culls, LODs, exposure, streaming. Defaults OFF (a
    // clean frame; the toggle is the light way back). It carries the live
    // numbers removed from the panel header + Stats tab (which keep
    // controls, explanations and detail breakdowns).
    bool m_showHud = false;
    // Regular primitive query slot 0 belongs to GPU Scene indexed draws.
    static constexpr uint32_t TerrainQuerySlot = 1;
    static constexpr uint32_t PlacementQuerySlot = 2;
    static constexpr uint32_t PlacementShadowQuerySlot = 3;
    struct PlacementMeshQuery {
        uint64_t frame = 0;
        uint32_t layer = 0;
        uint32_t cascade = UINT32_MAX;
    };
    tour::PlacementWorldRuntime* SelectPlacementMeshQuery(uint32_t flight,
                                                          uint32_t cascade = UINT32_MAX);
    std::array<PlacementMeshQuery, smvk::limits::MaxFramesInFlight> m_placementMeshQueries{};
    std::array<PlacementMeshQuery, smvk::limits::MaxFramesInFlight> m_placementShadowQueries{};
    // The debug PANEL (the right-hand "Tourmaline - Debug" sidebar): TAB
    // toggles it (keybind::DEBUG_PANEL_TOGGLE; the window's close X flips
    // the same flag). Defaults OFF — hosts render a clean scene by
    // default; the stats HUD above is the light readout when wanted.
    bool m_debugPanelOpen = false;
    // The source-controlled benchmark export is never armed in embedded
    // editors, because their worlds do not have a stable cooked scene path.
    std::vector<std::string> m_benchmarkSourceArgs;
    std::vector<std::string> m_benchmarkAppArgs;
    char m_benchmarkLabel[128] = {};
    char m_benchmarkSubsystem[64] = {};
    char m_benchmarkNotes[256] = {};
    std::string m_benchmarkExportMessage;
    void ExportBenchmarkScenario();
    int m_debugMeshletMode = 0; // 0 = random per meshlet, 1 = cone heat, 2 = PSO bin
    bool m_hideTransparent =
        false; // debug: skip all transparent draws (bisect blending/overdraw out)
    // Wireframe (P): raster override on every scene-triangle bind in the
    // Main pass — PolygonMode::Line + Cull None (see backfaces). Composes
    // with any debug view (lit/unlit/meshlets/LODs) and the transparent
    // leg; skydome, cone-line overlays and the depth prepass stay Fill so
    // lines keep hidden-line removal against the prepass depth.
    bool m_wireframe = false;
    tour::TransparentMode m_transparentMode = tour::TransparentMode::Blended;
    // How blended transparent geometry is ordered/submitted (TOURMALINE_TRANSPARENCY).
    // Both exact modes preserve CPU ordering. Bucket sorting is opt-in.
    tour::TransparentSubmitMode m_transparentSubmitMode = tour::TransparentSubmitMode::GpuSorted;
    bool m_dumpIndirectAudit = false; // one-shot: dump GPU indirect cmds (stderr)
    // Opt-in EVSM atlas debug dump (TOURMALINE_EVSM_DUMP=<frame>): one-shot
    // after Execute — per-stage stats (moments/temp/blurred) + a log-encoded
    // PNG of the cascade-0 tile in exports/ (edge-band width = prefilter
    // width). Same pattern as TOURMALINE_DS_DUMP (stalls; debug only).
    int m_evsmDumpAtFrame = -1;
    void EvsmDumpAtlas(uint32_t frameIndex);
    // Opt-in SSR/volumetric stage dump (TOURMALINE_SSR_DUMP=<frame>): the
    // HDR chain inputs + every SSR/volumetric intermediate at frame N and
    // N+1, with NaN/Inf/garbage stats on stderr and tone-mapped PNGs
    // (NaN/Inf hot-pink) in exports/. Pinpoints WHICH stage turns wrong.
    int m_ssrDumpAtFrame = -1;
    void DumpSsrStages(uint32_t frameIndex);
    // SSR contribution debug attachment (TOURMALINE_SSR_DEBUG=1): arms
    // SsrDesc.debugContrib - the composite binds its .dbg twin and
    // writes the EXACT add term (what the reflections contribute to the
    // final HDR) to the ssrContrib second attachment; the ssrdump's
    // ssr_contrib stage exports it. Wasteful by design (a full-res
    // RGBA16F target + write), debug only.
    bool m_debugSsr = false;
    // Ground-truth depth-view pass (runs when TOURMALINE_SSR_DUMP is armed):
    // samples the depth through the SSR trace's exact bindless path and
    // writes it to the (post-blur dead) raw target for the dump.
    smvk::Holder<smvk::ShaderModuleHandle> m_ssrDepthViewVs;
    smvk::Holder<smvk::ShaderModuleHandle> m_ssrDepthViewPs;
    smvk::ShaderProgram m_ssrDepthViewProgram{};
    // Ground-truth stencil-view twin (TOURMALINE_SSR_DUMP +
    // TOURMALINE_SSR_STENCILVIEW): loads the receiver-material stencil
    // through the trace's exact uintTextures[] path and writes it (raw
    // byte in R, decoded STENCIL_SSR / STENCIL_SSR_METAL flags in G/B)
    // to the (post-composite dead) blurred target for the dump.
    smvk::Holder<smvk::ShaderModuleHandle> m_ssrStencilViewVs;
    smvk::Holder<smvk::ShaderModuleHandle> m_ssrStencilViewPs;
    smvk::ShaderProgram m_ssrStencilViewProgram{};
    // ---- SSSR trace Hi-Z (MAX-reduce over the COMPLETE renderDepth —
    // see hzb_max.cs.hlsl): the tracing twin of the gfx filter's culling
    // HZB. The culling pyramid is MIN-reduced (farthest-surface, the
    // occlusion-cull conservatism) and built over the seed's partial set
    // / Option A crudest-LOD occluders BEFORE the depth passes complete —
    // unusable for ray marching. This one is MAX-reduced (NEAREST surface
    // per block — the ray-trace direction) over the final renderDepth,
    // emitted AFTER all depth passes. The BUFFER + mip layout moved into
    // smvk::Ssgi::hzb (Engine/Rendergraph/ssgi.h) — it became a SHARED
    // screen-space primitive (the SSR trace's mip walk, the SSR
    // blur/compose block reps and the SSGI AO chain all read it); this
    // renderer keeps only the module/program that runs the build passes.
    // The trace's empty-space skip proves "every surface in the covered
    // block is behind the ray's next position" from the block's nearest
    // value — only provably-empty blocks are skipped (a missed reflection
    // at worst, never a see-through).
    smvk::Holder<smvk::ShaderModuleHandle> m_ssrHzbModule;
    smvk::ShaderProgram m_ssrHzbProgram{};
    // ---- SPD HZB build (hzb_spd.cs.hlsl — Phase 1 of the HZB upgrade,
    // docs in the shader header): the single-dispatch twin of the
    // per-mip build above. A/B + validation switches, read ONCE at
    // startup like TOURMALINE_SSR_BLUR so the headless bench matrix can
    // pin them:
    //   TOURMALINE_HZB_SPD=1        — SPD feeds the consumers (default
    //                                  OFF: the multi-mip path stays live
    //                                  until the two produce identical
    //                                  pyramids).
    //   TOURMALINE_HZB_SPD_VERIFY=1 — multipass feeds the consumers; SPD
    //                                  builds a SHADOW pyramid
    //                                  (Ssgi::hzbVerify) from the same
    //                                  depth; post-Execute byte-compare
    //                                  of every mip (stalls — debug
    //                                  only). Forces the proven path for
    //                                  the frame's actual consumers, so a
    //                                  broken SPD cannot corrupt output
    //                                  while it is being validated.
    // Extents beyond 4096 (the tested 64x64-tile upper-level capacity,
    // AMD SPD's documented limit) always fall back to the per-mip path.
    smvk::Holder<smvk::ShaderModuleHandle> m_ssrHzbSpdModule;
    smvk::ShaderProgram m_ssrHzbSpdProgram{};
    bool m_hzbSpd = false;
    bool m_hzbSpdVerify = false;
    bool m_hzbSpdVerifyArmed = false;  // this frame built both pyramids
    uint64_t m_hzbSpdVerifyFrames = 0; // running compare stats (report)
    uint64_t m_hzbSpdVerifyMismatches = 0;
    void CompareHzbSpdVerify();       // post-Execute one-shot (stalls)
    bool m_debugDumpHzb = false;      // one-shot: dump HZB buffer contents (stderr)
    bool m_dumpFirstFrameHzb = false; // opt-in: dump HZB once on the next frame (stalls)
    int m_dumpAtFrame =
        -1; // opt-in (TOURMALINE_DS_DUMP=<frame>): one-shot deferred-shadow dump (stalls)
    void DumpDeferredShadows(uint32_t frameIndex); // post-Execute one-shot (stalls)
    // Headless A/B helpers: auto-capture at a fixed frame (env
    // TOURMALINE_CAPTURE=<n>; -1 = off) keyed on the render-frame counter.
    int m_captureAtFrame = -1;
    struct CullDumpRequest {
        uint32_t flight = UINT32_MAX;
        uint32_t count = 0;
        const char* path = nullptr;
    } m_cullDump;
    uint64_t m_frameCounter = 0;
    // Capture only selection inputs. The live camera still owns projection,
    // shading and shadow receivers. Its depth cannot reject frozen geometry.
    bool m_freezeCullingView = false;
    bool m_frozenViewValid = false;
    // Keep the captured scene flight read-only. Terrain-only depth would
    // otherwise be overwritten by the same frame's scene seed.
    uint32_t m_frozenHizFlight = UINT32_MAX;
    tour::HizResources m_frozenTerrainHiz;
    bool m_frozenTerrainValid = false;
    tour::gpu_scene::RasterViewPublisher m_frozenRasterView;
    smvk::Holder<smvk::ShaderModuleHandle> m_frozenTaskModule{};
    std::array<smvk::ShaderProgram, 4> m_frozenDepthPrograms{};
    glm::mat4 m_frozenViewProj{1.0f};
    glm::mat4 m_frozenRelativeViewProj{1.0f};
    glm::dvec3 m_frozenEye{0.0};
    smvk::Extent2D m_frozenExtent{0, 0};
    tour::ForwardPlusRenderer m_fpRenderer{};
    // ---- Hierarchical forward+ culling (FFXVI tiled/zBin masks on the
    // DEFAULT forward+ path; see forwardplus.h). m_fpMasksEnabled is the
    // live toggle (TOURMALINE_FP_MASKS=0 pins it off headless for the A/B
    // contract: no light that reaches any pixel of a tile may go missing
    // with the masks on — each coarse-mask reject proves zero
    // contribution). The four m_fpMask* members below are the PER-FRAME
    // publish set — written as one group in UpdateForwardPlusLights (all
    // zero = not fresh this frame), copied into the frame context for
    // AppendTileCull. Stale addresses must never publish: lights move
    // every frame, last frame's masks would read as false negatives. ----
    bool m_fpMasksEnabled = true;
    uint64_t m_fpMaskZBins = 0;
    uint64_t m_fpMaskTileMasks = 0;
    uint32_t m_fpMaskLightCount = 0;
    uint32_t m_fpMaskGroupCountX = 0;
    // ---- Deferred shadows (tiled/zBin pipeline; H toggles) ----
    bool m_dsEnabled = true;
    // N cycles ambient sources. R / F8 inspect the selected source.
    DdgiPolicy m_ddgiPolicy = DdgiPolicy::Default;
    AmbientMode m_ambientMode = AmbientMode::Ddgi;
    // R / F8 GI debug view: 0 off, 1 flat irradiance, 2 source, 3 probe
    // distance, 4 visibility wSum, 5 raw SG, 6 redistribution D, 7 dilated
    // coverage (W_dilated).
    int m_giDebug = 0;
    // Debug-only probe-classification sidecar (TOURMALINE_GI_CLASS_VOLUME);
    // empty = off.
    std::string m_giClassVolume;
    int m_giDebugLevel = 0;              // (retired with the octree level debugs —
                                         // feeds the frame's legacy giDebug byte,
                                         // always 0)
    float m_giIntensity = 1.0f;          // ambient scale (FrameUniforms.giIntensity)
    bool m_giShowProbes = false;         // probe-sphere 3D overlay (the coplanarity
                                         // check's successor: instanced icospheres
                                         // colored by each probe's baked directional
                                         // GI - see Rendergraph/giprobe.h)
    float m_giProbePointMaxDist = 40.0f; // overlay: draw probes within N m
    int m_giProbeColorMode = 0;          // probe-sphere color: 0 baked GI,
                                         // 1 visibility (blocked/near/open),
                                         // 2 the pre-bake lattice preview
    // Lattice-mode scratch (mode 2): fixed cap-sized buffers, rows
    // re-uploaded every armed frame (authored volumes move/edit live).
    smvk::Holder<smvk::BufferHandle> m_giProbeDraftBuf[8]{};
    uint64_t m_giProbeDraftBda[8] = {};
    bool m_giShowVolumeBounds = false; // GI volume AABB/OBB wireframe overlay
                                       // (ImGui foreground, on top of the current
                                       // view: regular OBBs + convex grid AABBs,
                                       // no depth test; the legacy octree bounds
                                       // box + the probe-point overlay died with
                                       // the .sggi loader)
    // ---- SG 2D lightmaps (STATIC geometry, cook --lightmap output).
    // Loaded once at scene init from the CLUSTER bake-payload channel
    // (ReadBakeBytes: gi/<scene>.sglm): uploads ONLY the atlas textures
    // (bindless). Chart uvs + chart ids + per-chart atlas transforms +
    // per-mesh lobe counts are COOKED into the pak (texCoord2/chartId,
    // lmChartXforms, StaticMesh::lmChunk riding the draw ring) — no
    // chunk buffer exists at runtime. Default OFF (m_lmEnabled): the
    // lit shader ignores loaded lightmaps until opted in here or via
    // TOURMALINE_LIGHTMAP=1. Missing file = not baked yet (non-fatal).
    bool m_lmLoaded = false;
    bool m_lmEnabled = false;
    tour::SgLightmapAtlas m_lmAtlas; // CPU mirror (chunk table + debug views)
    // Atlas texture mirrors: 12 slots — the uncompressed path fills 9
    // (kLightmapLayerCount RGBA16F stream layers, kind 0), the BC6H
    // path fills scene-lobe-count one-per-lobe textures (kind 1).
    smvk::Holder<smvk::TextureHandle> m_lmLayers[12];
    uint32_t m_lmLayerSlots[12] = {}; // bindless slots (FrameUniforms.lmLayers)
    uint32_t m_lmLayerKind = 0;       // FrameUniforms.lmLayerKind mirror
    bool LmActive() const {
        return m_lmLoaded && m_lmEnabled && LmWanted();
    }
    // Bake-channel load (ReadBakeBytes: pak-embedded or editor-injected;
    // no VFS needed — the channel already resolved it).
    void LoadGiLightmaps();
    // The legacy .sggi octree loader (LoadGiOctree + the grid/dense-layer
    // members) is DELETED — stage 3 of the octree retirement. The
    // FrameUniforms gi* mirror fields stay as the zeroed legacy ABI
    // (the C++/HLSL layout static_asserts never renumber); the giVariant
    // ID 1 (GI_OCTREE) stays reserved. The probe-visibility helpers and
    // the probe-point overlay died with the loader.
    // Ambient-source gating (see AmbientMode): the per-source "wanted"
    // helpers drive the FrameUniforms enable flags; the *Active() gates
    // additionally require the content to be loaded. Sky IBL rides the
    // env flag (All, SkyIbl and dynamic probe fallback) — Baked deliberately EXCLUDES it (the
    // isolation: the sky flag also gates the GI-volume composite's sky
    // base in the lit shader).
    bool IblWanted() const {
        // Use the requested mode even while probes are warming up or a
        // district has no pages. Never flash the sky into missing data.
        if (!m_settings.DdgiSkyFallback() && DdgiRequested())
            return false;
        return m_ambientMode == AmbientMode::All || m_ambientMode == AmbientMode::SkyIbl ||
               m_ambientMode == AmbientMode::Ddgi || m_ambientMode == AmbientMode::DdgiBaked ||
               m_ambientMode == AmbientMode::DdgiHybrid;
    }
    // Regular grids and convex SG volumes belong to the baked and mixed modes.
    bool ProbesWanted() const {
        return m_ambientMode == AmbientMode::All || m_ambientMode == AmbientMode::Baked ||
               m_ambientMode == AmbientMode::Probes;
    }
    bool LmWanted() const {
        return m_ambientMode == AmbientMode::All || m_ambientMode == AmbientMode::Baked;
    }
    // GiActive() — the legacy .sggi octree gate — is DELETED with the
    // loader (stage 3 of the octree retirement): frame.giEnabled is
    // unconditionally 0 and the gi* FrameUniforms block is the zeroed
    // legacy ABI.
    // GI bake names resolved from the loaded clusters' registry (first
    // binding per kind wins + warn). The registry names: legacy paks
    // carry bake STEMS (gi/<stem>.sggi + friends — the loader adds the
    // gi/ prefix + extension); scene-bound paks carry FULL VFS paths
    // (gi/<scene>.sggi — the tour giAsset hard binding, no stem
    // guessing, pak name never involved). Resolved once per scene load,
    // before the GI loaders run. m_giVolumePaths: the per-volume GiVolume
    // bindings (Kind::GiVolume — one FULL vfs path per authored GI
    // volume, the scene's hard identification; manifest-free).
    // (The Probe-kind binding is acknowledged-and-ignored at load: the
    // octree loader is gone; old paks still carry the records.)
    std::string m_giLightmapName, m_giRegName, m_giVolumeManifestName, m_giCubemapName;
    std::vector<std::string> m_giVolumePaths;
    void ResolveGiBakes();
    // Bake-payload channel read (see World::ReadBakeBytes): the bytes at
    // a GI/cubemap VFS path from the world's clusters — dynamic cluster
    // first, so runtime quick-bakes override pak payloads. Empty = miss.
    std::span<const uint8_t> ReadBakeBytes(const std::string& vfsPath) const {
        return m_world ? m_world->ReadBakeBytes(vfsPath) : std::span<const uint8_t>{};
    }
    void CycleAmbientMode() {
        m_ddgiPolicy = DdgiPolicy::Default;
        // N cycles All -> Probes -> SkyIbl -> Off -> Baked -> Ddgi -> DdgiBaked
        // -> DdgiHybrid -> All. (Lightmaps retired: the mode is gone from the
        // cycle, so the modulo-based walk is an explicit switch that skips the gap.)
        switch (m_ambientMode) {
        case AmbientMode::All:
            m_ambientMode = AmbientMode::Probes;
            break;
        case AmbientMode::Probes:
            m_ambientMode = AmbientMode::SkyIbl;
            break;
        case AmbientMode::SkyIbl:
            m_ambientMode = AmbientMode::Off;
            break;
        case AmbientMode::Off:
            m_ambientMode = AmbientMode::Baked;
            break;
        case AmbientMode::Baked:
            m_ambientMode = AmbientMode::Ddgi;
            break;
        case AmbientMode::Ddgi:
            m_ambientMode = AmbientMode::DdgiBaked;
            break;
        case AmbientMode::DdgiBaked:
            m_ambientMode = AmbientMode::DdgiHybrid;
            break;
        case AmbientMode::DdgiHybrid:
            m_ambientMode = AmbientMode::All;
            break;
        }
    }
    // (LoadGiOctree — the legacy .sggi loader — is DELETED; see the
    // members' retirement note above the ambient gating.)
    // (LoadCubemaps declared with the cubemap members above.)
    // SG 2D lightmaps remain an opt-in runtime path (LoadGiLightmaps and
    // LmActive above). Cooked chart payloads (texCoord2/chartId,
    // lmChartXforms) are still used by the GPU filter's vertex shader
    // (see EnsureChartXforms).
    // ---- SG regular 3D probe volumes (DYNAMIC objects, tools/gi_baker
    // --regular-out output; artist OBBs + density, hardware trilinear).
    // Loaded from the CLUSTER bake-payload channel (ReadBakeBytes:
    // gi/<scene>.regmanifest + its rows): up to 8 volumes, each 7
    // RGBA16F 3D textures + one OBB descriptor. Inside a volume's OBB the
    // grid REPLACES the sky-IBL ambient for unflagged (dynamic) draws. ----
    bool m_regLoaded = false;
    bool m_regEnabled = false; // UI toggle (dynamic-object GI)
    struct RegVolume {
        tour::SgRegularVolume volume;                // CPU mirror (OBB; coeffs freed)
        smvk::Holder<smvk::TextureHandle> layers[7]; // RGBA16F 3D
        uint32_t layerSlots[7] = {};                 // bindless slots
    };
    std::vector<RegVolume> m_regVolumes;
    smvk::Holder<smvk::BufferHandle> m_regObbsBuffer;
    uint64_t m_regObbsAddress = 0;
    bool RegActive() const {
        return m_regLoaded && m_regEnabled && ProbesWanted();
    }
    void LoadGiRegularVolumes();
    // ---- GI volumes (Engine/GI/cubemap_volume.h; the probes-only
    // pivot's confined-space path). Loaded from the CLUSTER bake-payload
    // channel (ReadBakeBytes — the scene's hard per-volume bindings, the
    // tour giAsset records): up to 8 volumes, each with 9 BC6H 3D lobe
    // layers or 7 legacy RGBA16F layers (dense probe grid, HW trilinear),
    // plus a descriptor (convex planes, per-plane fades and priority).
    // Volumes blend by priority; the retired .sggi octree is not a
    // compositing source. ----
    bool m_giVolumesLoaded = false;
    int m_giHotSwapAtFrame = -1;     // TOURMALINE_GI_HOTSWAP=<frame>: the
                                     // mid-bench generation swap (the
                                     // frame-safety regression pin)
    bool m_giVolumesEnabled = false; // UI toggle (confined-volume GI)
    struct GiVolumeResources {
        tour::GiVolume volume; // CPU mirror (def; coeffs freed)
        // 9 BC6H 3D layers (the GV6H canon, one per SG lobe) or 7
        // RGBA16F (a legacy GVOL file) — the volume's bc6hFormat picks;
        // unused tail slots stay invalid.
        smvk::Holder<smvk::TextureHandle> layers[9];
        uint32_t layerSlots[9] = {}; // bindless slots
        // Isotropic-mean twin (the volumetric fog's one-fetch path —
        // PackGpuMeanLayer): created under the same failure discipline
        // as the lobe layers (a volume publishes only with all required
        // lobe layers and this mean texture available).
        smvk::Holder<smvk::TextureHandle> meanTex;
        uint32_t meanSlot = UINT32_MAX; // bindless slot
        // Visibility twins (PackGpuVisLayers — the through-wall
        // rejection): 2 RGBA8_UNORM 3D textures (the 6 axis distances +
        // the clean-cell flag). SOFT against the failure discipline:
        // failed vis layers publish with UINT32_MAX slots — the shader
        // treats absent vis as all-clean (the plain hardware trilerp,
        // the pre-visibility behavior) instead of dropping the volume's
        // GI entirely.
        smvk::Holder<smvk::TextureHandle> visLayers[2];
        uint32_t visSlots[2] = {UINT32_MAX, UINT32_MAX};
        // Octahedral diffuse-irradiance atlas (PackGpuOctahedral): one 2D
        // RGBA16F tile atlas in textures[]. UINT32_MAX slot = absent (the
        // shader falls back to the 9-lobe SG path).
        smvk::Holder<smvk::TextureHandle> octaTex;
        uint32_t octaSlot = UINT32_MAX;
        uint32_t octaDimsPacked = 0; // atlasCols | atlasRows << 16
        // Compact rough-specular atlas (PackGpuOctahedralSpecular): 4
        // RGBA16F 2D textures (one per roughness slice) in textures[], each
        // (atlasCols x kGiOctRes) x (atlasRows x kGiOctRes). The stacked
        // 4-slice atlas exceeds the 2D texture dimension limit for dense
        // volumes (bistro is 4.4M voxels), so the slices are separate
        // textures. UINT32_MAX slot = absent (SG specular crossover).
        smvk::Holder<smvk::TextureHandle> specLayers[4];
        uint32_t specSlots[4] = {UINT32_MAX, UINT32_MAX, UINT32_MAX, UINT32_MAX};
        uint32_t specDimsPacked = 0; // atlasCols | atlasRows << 16
        // Debug-only probe-classification volume (GI_DEBUG mode 7,
        // docs/gi_volume_roof_lattice.md): an R8 3D texture carrying the
        // bake's 3-way provenance (0 traced / 127 dilated / 255 unfilled).
        // UINT32_MAX slot = absent — the mode-7 shader reads 0 coverage.
        // Loaded from TOURMALINE_GI_CLASS_VOLUME when it matches the
        // rendered volume's geometry + byte hash.
        smvk::Holder<smvk::TextureHandle> classTex;
        uint32_t classSlot = UINT32_MAX;
        // The probe-sphere instance table (Rendergraph/giprobe.h - the
        // ImGui probe-dot overlay's 3D successor): the strided static
        // lattice subset (position + integer grid coords), built once by
        // EnsureGiProbeInstances on the first arm. The BDA is stable
        // after the build (probes never move).
        smvk::Holder<smvk::BufferHandle> probeInstances;
        uint64_t probeInstancesBda = 0;
        uint32_t probeInstanceCount = 0;
    };
    std::vector<GiVolumeResources> m_giVolumes;
    smvk::Holder<smvk::BufferHandle> m_giVolumesBuffer;
    uint64_t m_giVolumesAddress = 0;
    // ---- GI BLEND (the AssetManager lane - docs/content_as_code.md):
    // the SECOND resident set (the blend destination). Both sets keep
    // their own grids/layouts/textures; only the SCALAR below changes
    // per frame (no re-upload, no rebuild). The B set carries no probe
    // spheres + no tile masks (the visual overlay + the cull hoist stay
    // set-A features; the B walk's per-pixel weights own correctness).
    std::vector<GiVolumeResources> m_giVolumesB;
    smvk::Holder<smvk::BufferHandle> m_giVolumesBufferB;
    uint64_t m_giVolumesAddressB = 0;
    // ---- GI-volume weighted-path telemetry (TOURMALINE_GI_STATS=1):
    // a 64-byte histogram the lit shader accumulates + the host dumps
    // after the bench. Off the timing path when the env pin is absent.
    smvk::Holder<smvk::BufferHandle> m_giVolumeStatsBuffer;
    uint64_t m_giVolumeStatsAddress = 0;
    bool m_giVolumeStatsArmed = false;
    // Stats-specialized lit GI twins (giStatsCompile=1 on the fragment
    // stage): only forged + selected when m_giVolumeStatsArmed, so the
    // normal/timing pipelines stay bit-identical (the spec folds the
    // telemetry out).
    smvk::ShaderProgram m_giStatsProgramGi[4];
    smvk::ShaderProgram m_giStatsProgramGiStd[4];
    // Constant-coefficient diagnostic twins (giCoeffConstCompile=1):
    // forged + selected when TOURMALINE_GI_COEFF_CONST=1.
    bool m_giCoeffConstArmed = false;
    smvk::ShaderProgram m_coeffConstProgramGi[4];
    smvk::ShaderProgram m_coeffConstProgramGiStd[4];
    // Octahedral diffuse-path twins (giOctaCompile=1): forged + selected
    // when TOURMALINE_GI_OCTAHEDRAL=1.
    bool m_giOctahedralArmed = false;
    smvk::ShaderProgram m_octaProgramGi[4];
    smvk::ShaderProgram m_octaProgramGiStd[4];
    // Hybrid twins (giHybridCompile=1): octahedral diffuse + SG rough
    // specular crossover. Forged + selected when TOURMALINE_GI_HYBRID=1.
    bool m_giHybridArmed = false;
    smvk::ShaderProgram m_hybridProgramGi[4];
    smvk::ShaderProgram m_hybridProgramGiStd[4];
    // Compact rough-specular twins (giCompactSpecCompile=1): octahedral
    // diffuse + the baked SG specular response sampled from the compact
    // atlas. Forged + selected when TOURMALINE_GI_COMPACT_SPECULAR=1.
    bool m_giCompactSpecArmed = false;
    // Fixed-envVis diagnostic: a runtime FrameUniforms flag bit
    // (kFrameFlagGiFixedEnvVis), NOT a spec constant (the spec-constant
    // form was non-deterministic). m_giFixedEnvVisArmed only gates the
    // flag write; no dedicated pipeline twins.
    bool m_giFixedEnvVisArmed = false;
    // Constant / raw-envSpec export twins (capture-alignment diagnostics).
    bool m_giExportConstantArmed = false;
    smvk::ShaderProgram m_exportConstantProgramGi[4];
    smvk::ShaderProgram m_exportConstantProgramGiStd[4];
    bool m_giExportEnvSpecArmed = false;
    smvk::ShaderProgram m_exportEnvSpecProgramGi[4];
    smvk::ShaderProgram m_exportEnvSpecProgramGiStd[4];
    // Diagnostic export twins (giExportDiagCompile=1): occlusion/envVis/roughW.
    bool m_giExportDiagArmed = false;
    smvk::ShaderProgram m_exportDiagProgramGi[4];
    smvk::ShaderProgram m_exportDiagProgramGiStd[4];
    // Stage A / C export twins (rawEnvSpec / envSpec*envVis). Forged +
    // selected through the composed m_specCache like the other exports.
    bool m_giExportRawEnvSpecArmed = false;
    bool m_giExportInitSpecArmed = false;
    // Linear-HDR diffuse-irradiance capture twins (giExportIrradianceCompile
    // =1, optionally + giOctaCompile=1): forged + selected when
    // TOURMALINE_GI_EXPORT_IRRADIANCE=1.
    bool m_giExportIrradianceArmed = false;
    smvk::ShaderProgram m_exportProgramGi[4];
    smvk::ShaderProgram m_exportProgramGiStd[4];
    std::string m_giExportIrradianceDir; // capture output directory
    // Specular capture (TOURMALINE_GI_EXPORT_SPECULAR): reads the NORMAL
    // outEnvSpec (ambientSpec x occlusion) — no diffuse spec constant, so
    // the SG roughW crossover vs cubemap-only difference is isolated.
    bool m_giExportSpecularArmed = false;
    bool m_giBlendActive = false;
    float m_giBlendAlpha = 0.0f; // 0 = fully A, 1 = fully B (clamped)
    // The cached path lists (AdoptGiVolumeBlend's residency check).
    std::vector<std::string> m_giSetPathsA;
    std::vector<std::string> m_giSetPathsB;
    bool GiVolumesActive() const {
        return m_giVolumesLoaded && m_giVolumesEnabled && ProbesWanted();
    }
    // Forward+ tile-cull DISPATCH gate — the frame's single source of
    // truth, consumed by the dispatch site AND the FrameUniforms
    // GI-volume-tile-mask publish (the mask address may only go out when the
    // dispatch actually refreshes the masks this frame; a skipped
    // dispatch would leave stale bits masquerading as fresh). Classic
    // forward+ always runs it; under deferred shadows it runs only when
    // a tile-list consumer still needs the lists: decals, probes, or
    // GI-volume masks (the DS pipeline owns the lights then; the
    // volume leg re-runs as live work, like the decal leg).
    bool TileCullWillRun() const {
        if (!m_passes.forwardPlusCull)
            return false;
        if (!DsActive() || IsForwardPlusView(m_debugView))
            return true;
        return (DecalsActive() && m_decalFrameCount > 0) || ProbeTileListsWanted() ||
               GiVolumesActive();
    }
    void LoadGiVolumes();
    // The transactional build core (LoadGiVolumes + the hot swap): the
    // complete volume set into CALLER-OWNED locals - nothing touches
    // the live members, so a failed build leaves the active generation
    // untouched.
    bool BuildGiVolumeSet(std::vector<GiVolumeResources>& built,
                          smvk::Holder<smvk::BufferHandle>& buf,
                          uint64_t& addr);
    // The EXPLICIT-LINES build core (the AssetManager lane's seam): the
    // same transactional build over a CALLER-supplied .givolume VFS
    // path list (a GiKey's manifest rows) instead of the scene-binding
    // channels. False = nothing built (the caller keeps its current
    // state).
    bool BuildGiVolumeSetFromPaths(const std::vector<std::string>& lines,
                                   std::vector<GiVolumeResources>& built,
                                   smvk::Holder<smvk::BufferHandle>& buf,
                                   uint64_t& addr);

  public:
    // ---- THE ASSET-MANAGER GI LANE (docs/content_as_code.md) --------
    // Publish an EXTERNAL GI set (a loaded GiKey's volumes) as the
    // ACTIVE set A - the hot-swap publish pattern (old Holders retire
    // behind the in-flight frames). False = the current set stays.
    bool AdoptGiVolumeSet(const std::vector<std::string>& volumePaths);
    // Publish the BLEND: `from` becomes set A, `to` becomes the B set;
    // alpha 0 = fully from, 1 = fully to (clamped). Each call REBUILDS
    // the sets only when their PATH LIST changed (the cached sets stay
    // resident - repeated SetGI/SetGIBlend calls with the same sets
    // only move the scalar). False = the previous blend state stays.
    bool AdoptGiVolumeBlend(const std::vector<std::string>& fromPaths,
                            const std::vector<std::string>& toPaths,
                            float alpha);
    // Update ONLY the blend scalar (both sets stay resident; no
    // rebuild, no re-upload - the game's per-frame day/night call).
    void SetGiBlendAlpha(float alpha);
    // Drop the blend (the B set retires; set A stays).
    void ClearGiBlend();
    // The cached path lists (the AssetManager's identity check - a
    // repeated SetGI/SetGIBlend with the same GiKey hits the cache).
    const std::vector<std::string>& GiSetPathsA() const {
        return m_giSetPathsA;
    }
    const std::vector<std::string>& GiSetPathsB() const {
        return m_giSetPathsB;
    }
    // HOT-SWAP the GI volumes in the RUNNING renderer (the bake-
    // completion path): generation N+1 built in separate resources,
    // published by the member swap; the old generation's Holders retire
    // through the deferred-destroy queue behind the in-flight frames
    // (per-flight FrameUniforms slabs keep their own slots/BDA). False
    // = the old generation stays.
    bool ReloadGiVolumesHotSwap();

  private:
    // The probe-sphere instance tables (one per volume, strided to the
    // cap, static): built lazily on the first m_giShowProbes arm.
    void EnsureGiProbeInstances();
    // Degrades single-source ambient modes whose source did not load
    // (called once after all three GI loaders at scene init): keeps the
    // isolation states meaningful instead of silently empty.
    void DegradeAmbientForMissingSources();
    // DDGI probe-volume discovery: builds the camera-following cascade
    // volumes (fine + coarse) and publishes the GPU VolumeDesc list. Called
    // on world change. The volumes no longer bake world subcells — they
    // scroll with the camera (see UpdateDdgiCascades).
    void RebuildDdgiVolumes(uint32_t count);
    // Per-frame camera-following update: fits the coarse-cascade spacing to
    // the estimated far depth (SDSM-style slow hysteresis), snaps each
    // cascade's grid to the camera, and re-uploads the VolumeDesc origins.
    void UpdateDdgiCascades(const glm::vec3& camPos);
#if defined(DS_DEBUG_VIZ)
    // ---- Deferred-shadow debug visualizers (paper 5.3/5.4; debug builds
    // only). Mode/light/overlay ride the per-flight DsVizParams ring
    // (FrameUniforms::dsVizParams); the light index refers to the SORTED
    // light buffer (phase 1 sorts by near distance AFTER the spot-shadow
    // selection, so it differs from the ImGui overlay's m_debugLights
    // order). ----
    // near distance AFTER the spot-shadow selection, so it differs from
    // the ImGui overlay's m_debugLights order). ----
    DsTileObserver* m_tileObserver = nullptr;
    uint32_t m_dsLightNode = UINT32_MAX;
    uint32_t m_dsAuthoredIndex = UINT32_MAX;
    uint32_t m_dsSortedIndex = UINT32_MAX;
    DsDebugViz m_dsDebugMode = DsDebugViz::Off;
    int m_dsDebugLight = 0;       // selected light (sorted index)
    bool m_dsDebugOverlay = true; // blend over lit (vs flat replace)
    int m_dsDebugCountCeil = 32;  // count-heat ceiling (lights)
    uint32_t m_dsLightCount = 0;  // sorted lights this frame (UI clamp)
    // Selected light captured post-sort for the ImGui marker (sorted order).
    glm::vec3 m_dsDebugLightPos{0.0f};
    glm::vec3 m_dsDebugLightColor{1.0f};
    int m_dsDebugLightType = 0; // 0=point, 1=spot
    float m_dsDebugLightRange = 0.0f;
    bool m_dsDebugLightValid = false;
#endif
    // Retired-slice counter readback for the debug overlay (list/vis slot
    // peaks, ~2 frames old — same lag as the exposure meter). Includes
    // the phase 3/4 classification histogram (telemetry).
    struct DsStats {
        uint32_t listSlots = 0;
        uint32_t visSlots = 0;
        uint32_t clsAllLit = 0;
        uint32_t clsAllShadow = 0;
        uint32_t clsPenumbra = 0;
        uint32_t sumEarly = 0;
        uint32_t sumFinal = 0;
        uint32_t dbgSpotCone = 0;
        uint32_t dbgSpotClip = 0;
    };
    DsStats m_dsStats{};
    tour::ArenaFlatArray<uint32_t> m_dsZBinStaging; // 4 * kDsZBinCount
    tour::ArenaFlatArray<uint32_t> m_dsMaskStaging; // per-TileGroup mask entries
    // Light count captured at phase-1 upload time (telemetry reference
    // for the async counter readback; see UpdateReadbacks).
    uint32_t m_dsReadbackLightCount = 0;
    // ---- Motion vector pass: previous-frame state + debug view ----
    glm::mat4 m_prevViewProj{1.0f}; // last frame's viewProj (post Y-flip)
    // This frame's viewProj WITHOUT the SMAA T2x subpixel jitter (post
    // Y-flip). 2D ImGui overlays (light markers/labels) must project with
    // this: the UI layer is not jittered or temporally resolved, so the
    // jittered matrix would make every marker buzz +/-0.25 px per frame.
    glm::mat4 m_unjitteredViewProj{1.0f};
    // This frame's projection WITHOUT jitter (post Y-flip): DLSS wants the
    // clip transform unjittered (cameraViewToClip) — jitter travels as the
    // separate pixel-space offset, never inside the matrices.
    glm::mat4 m_unjitteredProj{1.0f};
    // Last frame's m_unjitteredViewProj (same validity as m_prevViewProj):
    // DLSS clipToPrevClip must reproduce the motion-vector pass' camera
    // history without the per-frame jitter.
    glm::mat4 m_prevUnjitteredViewProj{1.0f};
    bool m_prevViewProjValid = false; // false until the first frame completes
    tour::CameraChangeTracker m_cameraChanges;
    bool m_cameraCutThisFrame = false;
    // The camera moved/rotated by a visible amount this frame (well below the
    // CameraChangeTracker's 45-degree/5-metre CUT thresholds). The persistent
    // shadow atlas is keyed to the per-frame light VP, which shifts with any
    // camera motion, so it must reset like a cut on continuous rotation/pan —
    // otherwise the stale tiles (rasterized with last frame's VP) are sampled
    // with this frame's VP and the shadows tear.
    bool m_cameraMovedThisFrame = false;
    glm::dvec3 m_shadowPrevCamPos{0.0f};
    glm::quat m_shadowPrevCamOri{1.0f, 0.0f, 0.0f, 0.0f};
    bool m_shadowPrevCamValid = false;
    // Directional-light direction changed this frame (the cached shadow atlas
    // is stale): clears the persistent cascade tiles like a camera cut.
    bool m_sunChangedThisFrame = false;
    // ---- Temporal jitter bookkeeping (SMAA T2x / DLSS) ----
    // The motion vectors MUST carry the jitter (prevViewProj is jittered)
    // so SMAA T2x / DLSS reproject exactly. Non-temporal consumers (motion
    // blur, the MV debug view, and SMAA's history-attenuation metric) get
    // the known jitter component of the vectors to subtract:
    //   m_currJitterUV  - this record's sample-position offset (UV)
    //   m_prevJitterUV  - the previous record's (snapshotted with prevViewProj)
    //   m_jitterDeltaUV - (prev - curr): the jitter's contribution to the
    //                     MV texture (prevUV - currUV); zero when still
    //                     warming up (prevViewProj == viewProj) or no jitter.
    glm::vec2 m_currJitterUV{0.0f};
    glm::vec2 m_prevJitterUV{0.0f};
    glm::vec2 m_jitterDeltaUV{0.0f};
    tour::ArenaFlatArray<glm::mat4> m_prevGlobalTransforms; // last frame's node transforms
    // Motion vectors are a DEBUG VIEW now (ViewMode::MotionVectors, the
    // V key / combo / env) — the tonemap's debug view renders them and
    // REPLACES the scene composite; the old "overlay" checkbox is
    // retired with the member that drove it (m_showMotionDebug).
    float m_motionDebugScale = 16.0f; // debug view velocity amplification
    // ---- Motion blur pass (HDR velocity gather, see motionblur.h) ----
    bool m_motionBlurEnabled = true;      // runs after Main, before Bloom/Tonemap (M)
    int m_motionBlurSamples = 12;         // gather taps 1..32
    float m_motionBlurMaxRadius = 24.0f;  // blur clamp (px)
    float m_motionBlurStrength = 1.0f;    // shutter scale
    bool m_motionBlurTileDilation = true; // CoD:AW tile max + 5x5 dilate prepasses
    // ---- Depth-of-field pass (HDR, post-motion-blur, pre-bloom) ----
    bool m_dofEnabled = false; // opt-in: off keeps the reference sharp look
    bool m_dofHqBokeh = false; // false = low single-pass Poisson, true = CoC + 48-tap hex bokeh
    float m_dofFocusDistance = 8.0f;      // in-focus plane (m, view distance)
    float m_dofFocusRange = 2.0f;         // sharp half-depth around focus (m)
    float m_dofMaxRadius = 12.0f;         // low-pass clamp (px)
    float m_dofBokehMaxRadius = 24.0f;    // HQ bokeh clamp (px)
    float m_dofHighlightBoost = 1.5f;     // HQ bright-tap weight multiplier
    float m_dofHighlightThreshold = 1.0f; // HQ pre-exposure luminance knee
    // ---- Screen-space reflections (HDR composite, post-DOF, pre-bloom) ----
    // Receiver materials come from the THIN G-BUFFER (full-res RGBA8 oct
    // normal + roughness + metal, written by the Forward+ prepass when
    // SSR OR AO wants it — see fc.ssrGbufferWanted). Every depth read in
    // the blur/composite goes through the SHARED final-depth MAX-HZB
    // (smvk::Ssgi::hzb, built by the SSGI block after Main + particles:
    // mip0 = the exact 1:1 depth copy, mip1 = nearest-of-2x2 block reps);
    // the pyramid is a hard requirement now — frames without a built
    // pyramid skip SSR entirely (the old linear-march fallback died with
    // the depth-load blur). The pane/glass A/B layer is gone (the pane
    // pass was removed long before the SSGI rework; its knob + dead
    // program went with it).
    // Bistro shopfront glass at street grazing angles is the calibration
    // case (default Bistro view looks down the road at it). Presented in
    // the UI as SSGI reflections (it rides the SSGI block's shared HZB);
    // the builder/code tokens stay SSR. Default ON.
    // Host-managed planar capture is intentionally opt-in: no capture means
    // no extra targets, shader loads, or rendergraph passes.
    std::optional<smvk::PlanarReflectionCapture> m_planarReflectionCapture;
    std::optional<smvk::PlanarReflectionSettings> m_planarReflectionSettings;
    tour::HizResources m_mirrorHiz[smvk::limits::MaxFramesInFlight];
    tour::PlanarDrawBounds m_planarDrawBounds;
    std::optional<uint64_t> m_planarSourceRevision;
    struct PlanarCaptureFrame {
        IRenderer::PushConstants pc{};
        uint32_t placementFlight = 0;
        bool reflectPlacement = false;
        bool placementsOnly = false;
        smvk::RenderView cullView{};
        glm::vec3 eye{};
        float maxDistance = 0;
        uint32_t maxDraws = 0;
        bool includeMasked = false;
    };
    static void RecordPlanarCapture(smvk::CommandBuffer&,
                                    const smvk::FrameContext&,
                                    const smvk::PassData&);
    // Keep imported aliases alive until teardown: an in-flight graph may
    // still reference a previous physical capture after a host swap.
    std::vector<std::pair<smvk::ImageViewHandle, smvk::LogicalImageViewHandle>>
        m_planarCaptureImports;
    bool m_ssrEnabled = true;
    int m_ssrSteps = 32;              // raymarch steps 1..128 (half-res trace)
    int m_ssrRefineSteps = 4;         // binary refine iterations 0..8
    float m_ssrMaxDistance = 50.0f;   // ray length (m)
    float m_ssrThickness = 0.3f;      // depth acceptance band (m)
    float m_ssrIntensity = 1.0f;      // reflection strength
    float m_ssrF0 = 0.04f;            // dielectric base reflectance (glass)
    float m_ssrBlurSharpness = 10.0f; // bilateral depth edge weight (higher = tighter)
    // Blur filter (see smvk::SsrBlurMode): 0 = the original 2D bilateral
    // (quality baseline), 1 = the separable H+V candidate (same bilateral
    // weights as two 1D passes through the ssrBlurTemp intermediate).
    // Per-recording — no target rebuild on a flip; the temporal history
    // invalidates instead (m_ssrLastBlurMode below).
    int m_ssrBlurMode = 0;
    int m_ssrLastBlurMode = 0; // live-switch detector -> SSR TAA history reset
    // ---- Debug material override (the SSR blur-bucket test rig) ----
    // Overwrites EVERY uploaded material's metallic/roughness (UpdateMaterials:
    // params.y/z + the metallicRoughness texture slot disabled so the
    // slider IS the final value). One knob re-skins the whole scene — the
    // lit path, the thin G-buffer and the SSR blur radius buckets
    // (metal + 0.35/0.7 roughness thresholds) all read the same table.
    bool m_debugMaterialOverride = false;
    float m_debugMaterialRoughness = 0.5f;
    float m_debugMaterialMetallic = 0.0f;
    // Procedural checker debug-texture override (TOURMALINE_TEX_OVERRIDE=1):
    // every material texture slot is remapped to this one bindless image so
    // a stray/stale texture index shows up as the un-overridden source.
    smvk::Holder<smvk::ImageHandle> m_debugTexImage;
    smvk::Holder<smvk::ImageViewHandle> m_debugTexView;
    smvk::Holder<smvk::BindlessImageHandle> m_debugTexBindless;
    uint32_t m_debugTexBindlessIndex = UINT32_MAX;
    // ---- SSR temporal filter (TAA of the reflection layer only) ----
    // Motion-vector-reprojected accumulation of the half-res reflection
    // layer (see SsrTaaState in ssr.h). The base HDR is never filtered.
    // Needs the motion-vector target; without it (or on invalid history)
    // the record falls back to the spatial-only path.
    bool m_ssrTaaEnabled = true; // temporal accumulation of the SSR layer
    float m_ssrTaaBlend = 0.9f;  // history weight 0..0.98 (attenuated by motion)
    // Record-sequence state (same discipline as m_smaaT2x): parity picks
    // the history slot the next temporal record writes; invalidated on
    // target rebuild, SSR/motion loss and AA-mode changes (jitter shift).
    smvk::SsrTaaState m_ssrTaa;
    // True when this record emitted the temporal chain (end-step input).
    bool m_ssrFrameRanTemporal = false;
    // Requested = UI toggle only; the emission gate additionally needs
    // valid motion vectors (checked at the SSR site, like SmaaActive).
    bool SsrTaaRequested() const {
        return m_ssrTaaEnabled;
    }
    // ---- Raymarched volumetric fog lit by the SG-GI probes (see
    // volumetric.h). Single-scatter HDR composite after SSR: extinction +
    // probe-ambient in-scatter + HG sun scatter. Off by default (opt-in;
    // zero density/intensity is a copy-through). Quality preset drives
    // march steps (full-res composite; hand edits flip to Custom). ----
    CloudLayerParams m_cloudLayers{};
    smvk::Holder<smvk::TextureHandle> m_cloudCoverage, m_cloudShape;
    bool m_volumetricEnabled = false;
    smvk::VolumetricQuality m_volumetricQuality = smvk::VolumetricQuality::Medium;
    int m_volumetricSteps = 16;            // march steps 4..128
    float m_volumetricMaxDistance = 80.0f; // ray clamp (m)
    float m_volumetricDensity = 0.015f;    // extinction (1/m)
    float m_volumetricIntensity = 1.0f;    // scattering multiplier
    float m_volumetricAnisotropy = 0.4f;   // HG g -0.9..0.9
    float m_volumetricSun = 1.0f;          // sun scatter strength
    float m_volumetricGi = 1.0f;           // probe ambient strength
    bool m_volumetricUseGi = true;         // sample SG-GI probes (else sky-IBL fallback)
    bool m_volumetricUseSun = true;        // analytic sun single-scatter
    // Fog-GI quality switch: GI volumes stack into the fog ambient
    // (default, matches the lit path). Off = octree/sky only — the fog
    // bypasses the per-refresh volume walk entirely (A/B knob for heavy
    // fog configs; UI checkbox + TOURMALINE_VOLUMETRIC_GI_VOLUMES=0 headless).
    bool m_volumetricUseGiVolumes = true;
    float m_volumetricJitter = 1.0f;        // IGN dither 0..1 (banding guard)
    float m_volumetricHeightFalloff = 0.0f; // extra height falloff (1/m, 0=off)
    float m_volumetricHeightBase = 0.0f;    // reference height (m)
    // The perf-plan cadence knobs (the split integrate shader): the
    // baked-GI base refresh interval (was the hardcoded 0.75) and the
    // world-field DENSITY sampling interval (the lerp cadence - two
    // cached samples). Headless pins: TOURMALINE_VOLUMETRIC_GI_REFRESH /
    // TOURMALINE_VOLUMETRIC_FIELD_CADENCE.
    float m_volumetricGiRefresh = 1.5f;    // m (ambient radiance - coarser safe)
    float m_volumetricFieldCadence = 1.0f; // m (extinction-grade accuracy)
    // ---- Sun occlusion for the fog: a THREE-WAY mode (the A/B matrix -
    // CSM only / coarse tile only / off; multiplying the two visibility
    // forms would darken the fog twice, so they are never combined and
    // the screen-space god-ray leg composites ADDITIVELY either way).
    // 0 = off, 1 = the CSM fog sun shadows (SampleFogSunCSM inside the
    // march - PCF mode only: under EVSM the raw atlas is not written),
    // 2 = the COARSE volumetric shadow tile (the dedicated sun-oriented
    // 512-class tile + the marked-large-occluder caster set; reads the
    // RAW atlas it renders itself, so it works under EVSM too - the
    // fog sun-occlusion fallback in that mode).
    int m_fogSunShadowMode = 1;
    // The eligible marked-caster count this frame (the enabled gate's
    // CPU twin - 0 = no coarse tile content, the shader falls back).
    uint32_t m_fogShadowCasterCount = 0;
    // The coarse tile's light VP + validity for the RENDERVIEW
    // allocation (shadow.vert takes the VP from the view at
    // renderViewIndex - the single source of truth for every shadow
    // pass; a dedicated view carries the fog ortho).
    glm::mat4 m_fogShadowViewVP{};
    bool m_fogShadowViewValid = false;
    // (2) The screen-space god rays (godrays.h - the Dishonored-style
    // sun occlusion mask + radial scatter). Reads ONLY the scene depth,
    // so it runs in PCF and EVSM modes alike - the fog sun-occlusion
    // FALLBACK under EVSM. Subtle intensity by design (an
    // approximation stacked over the fog). ----
    int m_godraysDebug = 0; // 1 mask, 2 raw, 3 filtered, 4 contribution
    bool m_godraysEnabled = true;
    float m_godraysIntensity = 0.5f;  // the additive strength
    int m_godraysSamples = 32;        // the radial kernel length 4..64
    float m_godraysDecay = 0.97f;     // the per-sample illumination decay
    float m_godraysGlowOuter = 0.12f; // the mask's sun glow radius (uv)
    float m_godraysReach = 1.0f;      // the march length (fraction of the sun distance)
    // ---- (3) Sun contact shadows (contact_shadow.h - the pre-Main
    // depth raymarch toward the sun, min'd with the CSM/EVSM factor in
    // the lit body). The initial tuning table's values: 0.35 m / 12
    // steps / 0.03 m thickness / 0.01 m bias / HALF resolution - every
    // knob is live (the panel sliders + the TOURMALINE_CONTACT_SHADOWS*
    // env pins), these are starting points, not authority. ----
    bool m_contactShadowsEnabled = false;
    float m_contactShadowMaxDistance = 0.35f; // march length (m)
    float m_contactShadowThickness = 0.03f;   // thin-occluder acceptance band (m)
    float m_contactShadowStartBias = 0.01f;   // ray start + self-hit floor (m)
    int m_contactShadowSteps = 12;            // march samples 4..32
    int m_contactShadowResolutionDivisor = 2; // 1 full | 2 half (benchmark both)
    // Optional hardware ray-query shading (full-scene TLAS, not a
    // screen-space depth march). Contact remains the baseline fallback.
    bool m_rayTracedSunShadowsEnabled = false;
    bool m_opacityMicromapsEnabled = true;
    // ---- DDGI runtime state (the mode switch + update bookkeeping).
    // All adds near DDGI in probe scenes. Ddgi requests both cascades. Dynamic probes replace
    // the resident baked far field where valid, never add to it.
    // m_ddgiWriteSlot ping-pongs the history buffers, m_ddgiUpdateIndex
    // rotates the ray set, m_ddgiReset clears history on the first frame
    // and after a world/grid change. Dynamic VolumeDesc values are embedded
    // in the per-flight DdgiParams slab.
    std::vector<smvk::ddgi::VolumeDesc> m_ddgiVolumeDescs;
    float m_ddgiStrength = 1.0f; // blend strength (0 = baked/sky, 1 = full DDGI)
    // Live-tunable quality/control knobs (UI sliders/checkboxes, env-seeded):
    // Secondary path scale, direct-sun scale, trace-all, temporal blend.
    float m_ddgiIndirectScale = 1.0f;
    float m_ddgiSunScale = 1.0f;
    bool m_ddgiTraceAll = false;
    float m_ddgiHysteresis =
        0.88f;                  // EMA history weight (lower = faster camera tracking, less swim)
    bool m_ddgiRelocate = true; // run the TLAS probe relocation pass
    bool m_ddgiFreeze = false;  // freeze the camera-following grid (diagnostic)
    // DDGI irradiance flat view is now a ViewMode (DdgiIrradiance), selected
    // from the Debug-view dropdown; no standalone checkbox member.
    uint32_t m_ddgiWriteSlot = 0;
    uint32_t m_ddgiUpdateIndex = 0;
    bool m_ddgiReset = true;
    uint32_t m_ddgiBuiltCascadeCount = 0;
    const void* m_ddgiCachedWorld = nullptr;
    // Camera-following distance fit (SDSM-style, SLOW hysteresis): the far
    // depth the coarse cascade must reach, driving its spacing ladder. Expands
    // instantly (never leave the scene uncovered), contracts ~1%/frame,
    // quantized to 0.5 m, snapped to the coarse spacing ladder.
    float m_ddgiFar = 40.0f;
    bool m_ddgiFarValid = false;
    float m_ddgiCoarseSpacing = 6.0f;
    // User-tunable cascade distances (the Debug panel sliders).
    float m_ddgiFineSpacing = 1.5f;       // fine cascade probe spacing (m)
    float m_ddgiFarOverride = 45.0f;      // manual coarse reach (m); <0 = auto (SDSM fit)
    float m_ddgiBuiltFineSpacing = -1.0f; // fine spacing the volumes were built with
    bool m_ddgiFineOnly = true;
    float m_ddgiCrossFade = 0.45f; // fine->coarse cross-fade start (fraction of fine reach)
    // DDGI probe-grid visualization (the "Probe debug view"): the dynamic
    // probe positions as lattice markers over the scene (reuses giprobe.h's
    // mode-2 lattice, no bake fetch). Strided to the draw cap; rebuilt when
    // the volumes change (m_ddgiProbesDirty).
    bool m_ddgiShowProbes = false;
    // Per-cascade lattice instance tables (key-7 debug draw): one buffer per
    // cascade so each can carry its own marker color.
    smvk::Holder<smvk::BufferHandle> m_ddgiProbeInstances[smvk::ddgi::kDdgiCascadeCount];
    uint64_t m_ddgiProbeBda[smvk::ddgi::kDdgiCascadeCount] = {0, 0};
    uint32_t m_ddgiProbeCount[smvk::ddgi::kDdgiCascadeCount] = {0, 0};
    bool m_ddgiProbesDirty = true;
    // ---- Baked DDGI pages (ddgi_bake_page.h): immutable, fixed world-space
    // probe fields GPU-baked by the interactive bake and persisted to disk.
    // Loaded from gi/<scene>.ddgimanifest (the same bake-payload channel as
    // the regular grids); both VolumeDesc history slots point at the same
    // published data. They carry DDGI-mode diffuse on non-RT devices
    // (the dynamic field needs ray queries) and are the far-field base. ----
    struct BakedDdgiPage {
        smvk::ddgi::BakePageHeader header;
    };
    std::vector<BakedDdgiPage> m_ddgiBakedPages;
    // Shader order is fine to coarse, independent of physical pool slots.
    std::vector<smvk::ddgi::VolumeDesc> m_ddgiPageDescriptors;
    std::string m_pageBakeStem;
    const std::string& DdgiStem() const {
        const auto& stem = m_pageBakeStem.empty() ? m_sceneId : m_pageBakeStem;
        return m_world ? m_world->DdgiStem(stem) : stem;
    }
    // Append pools in bounded chunks so existing device addresses stay valid
    // when the editor registers additional pages.
    struct DdgiPagePool {
        smvk::Holder<smvk::BufferHandle> irradiance, distance;
        uint64_t irrBda = 0, distBda = 0;
        size_t first = 0, count = 0;
    };
    std::vector<DdgiPagePool> m_ddgiPagePools;
    smvk::Holder<smvk::BufferHandle> m_ddgiBakedPageDescBuf;
    uint64_t m_ddgiBakedPageDescBda = 0;
    bool m_ddgiBakedPagesLoaded = false;
    uint32_t m_ddgiLoggedKeys = UINT32_MAX;
    // A fixed-light page can only be used under its own sun. Solar pages
    // have all keys resident and select a fresh pair in each frame slab.
    uint64_t m_ddgiPageSun = 0;
    uint64_t m_ddgiBakeSun = 0;
    bool m_ddgiBakedPagesEnabled = true;
    void LoadBakedDdgiPages();
    std::shared_ptr<DdgiPageWindow> m_ddgiWindow;
    void EnsureDdgiFarField();
    void StreamDdgiPages(uint32_t flight, smvk::ddgi::DdgiParams& params);
    void FillDdgiBakeFingerprints(smvk::ddgi::BakePageHeader& header);
    std::shared_ptr<DdgiBakeFingerprintCache> m_ddgiBakeFingerprintCache;
    void UploadDdgiParams(uint32_t flight,
                          bool dynamicReady,
                          const smvk::EnvironmentSettings& dry,
                          float daylight);
    // ---- Interactive DDGI page baking (ddgi_bake_pages.h +
    // ddgi_bake_service.h). The renderer owns one working volume,
    // a per-frame iteration budget, and the blocking readback +
    // immutable-publish pipeline. The editor owns the CPU side (page
    // registration + dirty invalidation via RegisterBakePage /
    // InvalidateBakeRegion / InvalidateBakeAll). One page iteration records a
    // full fixed-grid trace/blend into the frame's rendergraph; a converged
    // page downloads its history through the synchronous buffer-download API and is
    // published as an immutable snapshot (never sampled mid-write). ----
    smvk::ddgi::BakePageQueue m_ddgiBakeQueue;
    const char* m_pageBakeFault = nullptr;
    bool m_ddgiBakeEnabled = false;
    // Solar bakes accumulate a single page across all keys before publication.
    std::optional<gi::SolarDdgiBake> m_ddgiSolarBake;
    uint32_t DdgiPageIterations() const {
        return m_ddgiBakeIterations * (m_ddgiSolarBake ? gi::SolarKeyCount : 1u);
    }
    uint32_t m_ddgiBakeIterations = 16; // iterations until a page converges
    static constexpr float m_ddgiBakeSpacing = gi::kDdgiPageSpacing;
    static constexpr uint32_t m_ddgiBakeDims[3] = {gi::kDdgiPageDim,
                                                   gi::kDdgiPageDim,
                                                   gi::kDdgiPageDim};
    uint32_t m_ddgiBakeRays = 64; // rays per probe iteration
    float m_ddgiBakeMaxDistance =
        60.0f; // probe trace max distance (m) — must match the coarse cascade (60 m) or the bake's
               // short rays miss the geometry and read sky-blue vs the live field's sun/warm
    // Single reusable working volume (the bounded pool; bake is serialized,
    // one page's download pipeline at a time).
    smvk::ddgi::Volume m_ddgiBakeVolume;
    uint64_t m_ddgiBakeTopology = 0;
    smvk::ddgi::BakePageKey m_ddgiBakeKey{}; // page currently being baked
    // Final iteration remains in flight until the synchronous readback succeeds.
    std::optional<smvk::ddgi::BakePageQueue::Job> m_ddgiBakePendingDownload;
    uint32_t m_ddgiBakeDownloadSlot = 0; // history slot to download
    std::vector<uint8_t> m_ddgiBakeDownloadIrr;
    std::vector<uint8_t> m_ddgiBakeDownloadDist;

    // Editor-facing bake API (public): page registration + invalidation +
    // enable/progress, called from the editor's edit hooks and GI panel.
  public:
    // A batch is admitted as a whole. Loaded and previously requested pages
    // share one budget. The estimate covers published GPU payloads, excluding
    // the reusable working volume and the CPU-side immutable snapshots.
    struct PageBatch {
        uint64_t bytes{};
        uint32_t slots{}, added{}, keys{};
        const char* error{};
    };
    PageBatch PlanBakePages(std::span<const smvk::ddgi::BakePageKey> keys,
                            bool solar,
                            uint64_t byteLimit) const;
    PageBatch StartBakePages(std::span<const smvk::ddgi::BakePageKey> keys,
                             bool solar,
                             uint64_t byteLimit,
                             uint32_t iterations);
    // Source worlds have no pak stem. Set before attach, using the
    // independent world name that Cook will put in the recipe.
    void SetPageBakeStem(std::string stem) {
        m_pageBakeStem = std::move(stem);
    }
    const char* ExportBakePages(const std::string& directory);
    bool BakeRayReady() const {
        return m_context && m_context->RayTracingWorldReady();
    }
    uint32_t BakePublishedCount() const {
        return uint32_t(m_ddgiBakedPages.size());
    }
    bool BakeSolar() const {
        return bool(m_ddgiSolarBake);
    }
    uint32_t BakeSolarKey() const {
        return m_ddgiSolarBake ? m_ddgiSolarBake->key : 0;
    }
    const char* BakeFault() const {
        return m_pageBakeFault;
    }
    uint8_t PageClimate(smvk::ddgi::BakePageKey key) const;
    void RegisterBakePage(int32_t x, int32_t y, int32_t z, uint32_t cascade = 0);
    void InvalidateBakeRegion(const float low[3], const float high[3]);
    void InvalidateBakeAll();
    // Register every page key overlapping [low, high] (world space). The
    // editor passes a bounded region (the scene AABB or a selected box); the
    // queue never auto-allocates an unbounded world.
    void SetupBakePages(const float low[3], const float high[3], uint32_t cascade = 0);
    void SetBakeEnabled(bool enabled) {
        if (enabled)
            m_pageBakeFault = nullptr;
        m_ddgiBakeEnabled = enabled;
    }
    bool BakeEnabled() const {
        return m_ddgiBakeEnabled;
    }
    bool BakeBusy() const {
        // An armed auto-bake needs a ray scene before it has any registered pages.
        return (m_ddgiBakeAuto && !m_ddgiBakeAutoStarted) ||
               m_ddgiBakePendingDownload.has_value() || (m_ddgiBakeEnabled && BakePendingCount());
    }
    void SetBakeIterations(uint32_t iterations) {
        const uint32_t count = std::clamp(iterations, 1u, UINT32_MAX / gi::SolarKeyCount);
        if (count != m_ddgiBakeIterations) {
            m_ddgiBakeIterations = count;
            InvalidateBakeAll();
        }
    }
    uint32_t BakeIterations() const {
        return m_ddgiBakeIterations;
    }
    uint32_t BakePageCount() const {
        return m_ddgiBakeQueue.Size();
    }
    // A solar page counts as complete only after every key converges.
    uint32_t BakePendingCount() const {
        return m_ddgiBakeQueue.DirtyCount(DdgiPageIterations());
    }
    // Host dir the editor sets for persisting baked pages (empty = in-memory
    // only, nothing written). Pages land as <dir>/<x>_<y>_<z>.ddgipage plus a
    // <dir>/ddgimanifest. Packaging these files is still a separate step.
    void SetBakeOutputDir(const std::string& dir) {
        if (m_ddgiBakeOutputDir != dir)
            m_ddgiSavedManifest.clear();
        m_ddgiBakeOutputDir = dir;
    }

  private:
    void UpdateDdgiBake(uint64_t frameUniformsAddress,
                        uint64_t rayMaterials,
                        uint64_t positions,
                        uint64_t indices);
    bool PublishBakedPage(const smvk::ddgi::BakePageHeader& hdr,
                          const uint8_t* irr,
                          const uint8_t* dist,
                          size_t expectedPages);
    std::string WriteBakedPage(const smvk::ddgi::BakePageHeader& hdr,
                               const uint8_t* irr,
                               const uint8_t* dist);
    std::string m_ddgiBakeOutputDir;
    std::string m_ddgiSavedManifest;
    // Auto-bake (TOURMALINE_DDGI_BAKE=<dir>): register pages over the scene
    // bounds + enable the bake on the first frame, persisting to <dir>.
    bool m_ddgiBakeAuto = false;
    bool m_ddgiBakeAutoStarted = false;
    // ---- Screen-space probes (#410). Depth activates world-space anchors.
    // The directory, ownership words and requests share one graph-tracked
    // allocation. Trace updates a rotating subset of resident anchors.
    // Resolve reprojects the previous tile grid and writes the new irradiance
    // and surface positions. Main samples a filtered copy of that result.
    smvk::Holder<smvk::BufferHandle> m_ssSurfaceCache;
    smvk::LogicalBufferHandle m_ssSurfaceLogical{};
    smvk::Holder<smvk::ShaderModuleHandle> m_ssSurfaceModule;
    smvk::ShaderProgram m_ssSurfaceProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_ssProbesModule;
    smvk::ShaderProgram m_ssProbesProgram{};
    smvk::Holder<smvk::ImageHandle> m_ssProbesImage[2];
    smvk::Holder<smvk::ImageViewHandle> m_ssProbesView[2];         // keeps the view alive
    smvk::Holder<smvk::BindlessImageHandle> m_ssProbesBindless[2]; // keeps the descriptor alive
    smvk::LogicalImageViewHandle m_ssProbesLogical[2]{};           // the render-graph logical view
    uint32_t m_ssProbesImageIndex[2] = {UINT32_MAX, UINT32_MAX};   // bindless sampled-image index
    smvk::Holder<smvk::ImageHandle> m_ssProbesWorldPos[2]; // per-tile surface world position
    smvk::Holder<smvk::ImageViewHandle> m_ssProbesWorldPosView[2];
    smvk::Holder<smvk::BindlessImageHandle> m_ssProbesWorldPosBindless[2];
    smvk::LogicalImageViewHandle m_ssProbesWorldPosLogical[2]{};
    uint32_t m_ssProbesWorldPosIndex[2] = {UINT32_MAX, UINT32_MAX};
    uint32_t m_ssProbesWriteSlot = 0;
    // Spatial-blur pass (reads history[writeSlot], writes a transient smooth copy).
    smvk::Holder<smvk::ShaderModuleHandle> m_ssProbesBlurModule;
    smvk::ShaderProgram m_ssProbesBlurProgram{};
    smvk::Holder<smvk::ImageHandle> m_ssProbesBlurImage;
    smvk::Holder<smvk::ImageViewHandle> m_ssProbesBlurView;
    smvk::Holder<smvk::BindlessImageHandle> m_ssProbesBlurBindless;
    smvk::LogicalImageViewHandle m_ssProbesBlurLogical{};
    uint32_t m_ssProbesBlurIndex = UINT32_MAX;
    uint32_t m_ssProbesTileCountX = 0, m_ssProbesTileCountY = 0;
    uint32_t m_ssProbesUpdateIndex = 0;
    void ReleaseScreenSpaceProbeImages();
    void PrepareScreenSpaceProbes(FrameUniforms& data, smvk::Extent2D renderExtent);
    // Quality knobs: power-of-two tile size (8/16/32/64/128) and the amortized
    // per-frame update divisor (1 = full every frame, 4 = a quarter per frame).
    uint32_t m_ssProbesTilePx = 32;
    uint32_t m_ssProbesUpdateDivisor = 4;
    float m_rayTracedSunShadowDistance = 200.0f;
    float m_rayTracedSunShadowBias = 0.02f;
    int m_rayTracedSunShadowResolutionDivisor = 2;
    std::vector<smvk::RayTracingInstance> m_rayTracingCachedInstances;
    // Derived only when RT caster candidates change; editor inspection is free per frame.
    smvk::RayTracingDebugSummary m_rayTracingDebugSummary;
    // A generation names an immutable, uploaded offline asset. Camera
    // position, canopy residency and the inspection mode are independent.
    // Ground is independent of the optional offline vegetation bake.
    smvk::StaticMeshAllocation m_rayGroundAllocation{};
    std::vector<smvk::RayTracingInstance> m_rayGroundInstances;
    std::array<unsigned, 3> m_rayGroundSlots{};
    std::shared_ptr<const ray_hulls::GroundPage> m_rayGroundPage;
    uint64_t m_rayGroundRevision{};
    uint32_t m_rayGroundTriangles{};
    bool m_rayGroundStale{}, m_rayGroundFailed{};
    void InvalidateRayGround();
    uint64_t m_hullGeneration{};
    ray_hulls::Plan m_hullPlan;
    ray_hulls::Stats m_hullStats;
    bool m_hullsEnabled = false, m_hullsFailed = false;
    static constexpr int kRayRaster = 7; // Keep existing ray inspection API values 0..6.
    int m_rayCameraMode = kRayRaster;
    bool m_rayTexturedGround = true;
    bool m_rayProbeDenoise = true;
    static constexpr uint32_t kRayGround = 1u, kRayLower = 2u, kRayUpper = 4u;
    uint32_t m_rayRasterLayers = kRayGround | kRayLower | kRayUpper;
    float m_rayHullOpacity = 1.f;
    bool m_rayCameraFallback = false;
    uint32_t m_hullFirst = 0, m_hullLowerCount = 0;
    smvk::StaticMeshAllocation m_hullAllocation{};
    std::vector<smvk::RayTracingInstance> m_hullInstances;
    std::vector<std::string> m_hullUris;
    std::vector<uint32_t> m_hullMaterials;
    uint64_t m_hullSceneTopology{}, m_hullMaterialTopology{};
    bool RayCamera() const {
        return m_debugView == ViewMode::RayWorld && m_rayCameraMode != kRayRaster;
    }
    bool RayContextGround() const {
        return RayRaster() && m_rayTexturedGround && (m_rayRasterLayers & kRayGround);
    }
    bool RayRaster() const {
        return m_debugView == ViewMode::RayWorld && m_rayCameraMode == kRayRaster;
    }
    struct RaySceneInputs {
        const tour::World* world = nullptr;
        uint64_t topology = 0, geometry = 0, transforms = 0;
        uint64_t materials = 0, materialTopology = 0, registry = 0, textures = 0;
        bool micromaps = false;
        uint64_t acceleration = 0;
        tour::gi::DdgiRegion region{};
        uint64_t hull{};
        uint64_t ground{};
        tour::worldchannels::WorldPalette groundPalette{};
        bool operator==(const RaySceneInputs&) const = default;
    };
    RaySceneInputs m_rayTracingInputs{};
    bool m_rayTracingCacheValid = false;
    // ---- World voxel fields (Engine/WorldFields — the atlas-backed
    // virtual world volume system). World-space (NOT viewport-scoped):
    // follows the frame's camera (PrepareFrame's interest point),
    // publishes its field/page-table BDA into FrameUniforms::worldFields,
    // and any pass samples it through the shared world_field.hlsli. One
    // infrastructure, independent fields (fog density, wind, ...): the
    // field set registers ONCE in onAttach (InitWorldFields — ids are
    // registration order, fog first per WORLD_FIELD_ID_*). v1 is gated
    // by TOURMALINE_WORLD_FIELDS=1 (the checkerboard shakedown field +
    // budgeted pools; fog/wind register with their consumers).
    // ---- The WorldPartition (Engine/WorldPartition) drives it: the
    // frame builds a StreamingInterest from the camera (position +
    // velocity), the partition runs the provider sequence, and the
    // WorldFieldProvider maps CommitFrame onto the fields' publication.
    // Brick generation runs on a small DEDICATED work pool (async — the
    // pool's ring is ours alone per the enqueue/backpressure contract). ----
    tour::worldfields::WorldFieldSystem m_worldFields;
    tour::worldfields::WorldFieldProvider m_worldFieldProvider{m_worldFields};
    tour::worldpartition::WorldPartition m_worldPartition;
    tour::worldpartition::WorldEnvTileProvider m_envTileProvider;
    tour::worldpartition::WorldId m_activeMapId = 0;
    double m_mapStreamingRadius = 512.0;
    std::unique_ptr<smvk::ThreadPool> m_worldFieldWorkPool;
    glm::dvec3 m_worldFieldPrevEye{0.0f};
    bool m_worldFieldPrevEyeValid = false;
    // ---- Artistic LUT grading (TPP-style 32^3 strip, see tonemap.h) ----
    // content/luts/*.png: 1024x32 sRGB-encoded strips. F7 exports the
    // neutral strip + a screenshot reference into exports/ for Photoshop.
    smvk::Holder<smvk::TextureHandle> m_lutTexture;
    uint32_t m_lutBindless = UINT32_MAX;
    std::string m_lutFile; // "" = off
    float m_lutIntensity = 1.0f;

    // Screenshot capture: the tonemap pass writes one extra RGBA8_SRGB
    // target on the capture frame; the bytes read back to PNG after Execute.
    smvk::Holder<smvk::ImageHandle> m_captureImage;
    smvk::Holder<smvk::ImageViewHandle> m_captureView;
    smvk::LogicalImageViewHandle m_captureLogical{};
    smvk::Extent2D m_captureExtent{0, 0};
    // INLINE OUTPUT (see the SetInlineOutput contract): the private
    // LDR target + its world-graph logical view (the tonemap writes it)
    // + the context-global bindless registration (the HOST's composite
    // samples it). Creation/retire follows the capture pattern but with
    // the deferred-retire swap (in-flight frames keep the old objects —
    // see EnsureInlineTarget).
    bool m_inlineOutput = false;
    smvk::Extent2D m_inlineTargetExtent{0, 0};
    smvk::Holder<smvk::ImageHandle> m_inlineTargetImage;
    smvk::Holder<smvk::ImageViewHandle> m_inlineTargetView;
    smvk::Holder<smvk::BindlessImageHandle> m_inlineTargetBindless;
    uint32_t m_inlineTargetBindlessIndex = UINT32_MAX;
    smvk::LogicalImageViewHandle m_inlineTargetLogical{};
    // The RELEASE scratch: a 1x1 color target the inline-mode tail
    // composite writes into. The pass exists for its SIDE effect —
    // SetInputImages on the inline target records the
    // COLOR_ATTACHMENT -> SHADER_READ transition, leaving the target in
    // exactly the layout the HOST's ImGui descriptor declares (the
    // bindless registration only records the expected layout; nothing
    // else transitions a per-frame-written image for off-graph
    // sampling).
    bool EnsureInlineTarget(smvk::Extent2D extent);
    bool m_captureQueued = false; // emit the capture pass this frame
    std::string m_radiancePath;
    bool m_captureLinear = false;
    bool m_deferBenchmarkCapture = false;
    bool m_captureReadbackPending = false; // read back after the submit (DrawFrame)
    // Sequence data is sampled while the captured frame is being built,
    // then paired with the GPU readback at the next frame boundary.
    tour::SequenceWriter m_snapshotSequence;
    // Scoped sequence (default): copy each completed capture image into
    // a private 15-frame device-local GPU buffer on the render command stream.
    // One synchronous buffer download occurs after GPU completion at each
    // batch boundary. Legacy remains the per-frame image-download path.
    static constexpr size_t kScopedCaptureFrames = 15;
    struct ScopedCaptureFrame {
        uint64_t tick = 0;
        uint64_t dtNs = 0;
        tour::Json state;
        tour::Json events;
        tour::Json provenance;
    };
    smvk::Holder<smvk::BufferHandle> m_scopedCaptureBuffer;
    size_t m_scopedFrameBytes = 0;
    std::vector<ScopedCaptureFrame> m_scopedFrames;
    smvk::Extent2D m_scopedExtent{0, 0};
    bool m_scopedCapture = true;
    bool m_snapshotRawOutput = false;
    bool m_scopedReady = false;
    void ExportScopedSnapshotBatch();
    std::function<tour::Json()> m_snapshotStateExtension;
    tour::Json m_snapshotProvenance;
    std::string m_snapshotError;
    bool m_sequenceCaptureArmed = false;
    bool m_sequenceReadbackPending = false;
    void ExportSequenceScreenshot(smvk::Extent2D extent);

    void ExportNeutralLut();
    void EnsureCaptureTarget(smvk::Extent2D extent);
    void ExportScreenshot(smvk::Extent2D extent);
    // Linear-HDR diffuse-irradiance capture (TOURMALINE_GI_EXPORT_IRRADIANCE):
    // reads the envSpec MRT (E.rgb + covered.a, RGBA16F) and dumps it as a
    // raw typed buffer + metadata for the offline .npz packager.
    void ExportIrradianceCapture(smvk::Extent2D extent);
    // ---- SMAA post-process antialiasing (see Engine/Rendergraph/smaa.h) ----
    // AA mode combo drives everything (MSAA 2x only runs in its own mode):
    // Off / Msaa2x / Smaa1x / SmaaT2x. T2x adds a quarter-pixel alternating
    // camera jitter (UpdateFrameUniforms) and the temporal resolve.
    AaMode m_aaMode = AaMode::SmaaT2x;
    AaMode m_lastFrameAaMode = AaMode::Off;
    // Texture filtering (trilinear <-> aniso 16x, UI toggle + shortcut).
    // Default trilinear (linear-between-mips); applied in-place to the
    // bindless texture samplers (see ApplyTextureFiltering).
    TextureFiltering m_textureFiltering = TextureFiltering::Trilinear;
    TextureFiltering GetTextureFiltering() const {
        return m_textureFiltering;
    }
    void SetTextureFiltering(TextureFiltering mode);
    // (Re)applies m_textureFiltering to sampler slots 0 (Repeat) + 2
    // (Clamp/cubemap). Safe to call every frame (no-op when already set);
    // call after sampler creation and whenever the UI changes the mode.
    void ApplyTextureFiltering();
    // Opt-in alpha-to-coverage for Masked cutout in MSAA 2x Main
    // (TOURMALINE_A2C=1, default off). Bench data (bistro foliage view,
    // RTX 5070 Ti): A2C moves the masked coverage/depth test after the FS
    // (coverage needs the output alpha), so overlapping foliage layers
    // can no longer early-reject — +6ms vs the demote-discard path. Keep
    // it as a quality mode: foliage silhouettes resolve AA'd in MSAA.
    bool m_msaaAlphaToCoverage = false;
    // Global T2x toggle (see SmaaT2xState in smaa.h). The phase belongs to
    // the recorded-frame sequence, not the swapchain image: every T2x
    // record writes history[parity] and blends against history[parity^1]
    // (the immediately preceding record, matching the global prevViewProj
    // the motion pass diffs against). Under VSync FIFO this displays
    // strict P0,P1,P0,P1; Mailbox/Immediate drops only skip a phase on
    // screen while each resolve stays a correct consecutive-record blend.
    // Invalidated on rebuild and on any AA-mode change (history targets
    // recreated / stale data from an older T2x run).
    smvk::SmaaT2xState m_smaaT2x;
    // Last AA mode seen by RenderFrame; any change invalidates the history
    // (covers T2x -> 1x/Off -> T2x round-trips reusing ancient data).
    AaMode m_smaaLastMode = AaMode::SmaaT2x;
    // This record's snapshot (filled at the top of RenderFrame so
    // UpdateFrameUniforms, the pass builders and the overlay all agree).
    smvk::SmaaFrameParams m_smaaFrameParams{};
    // True when this record emitted the T2x chain (end-step input).
    bool m_smaaFrameRanT2x = false;

    // ---- DLSS Super Resolution (Streamline, see Engine/Rendergraph/dlss.h) ----
    // Off by default; when active it OWNS the internal resolution (DLSS
    // optimal render size) and the upscale (HDR render-res -> HDR swap-res
    // before tonemap), and it bypasses the AA modes (its own AA replaces
    // them; MSAA would fight the reduced-resolution input).
    smvk::DlssMode m_dlssMode = smvk::DlssMode::Off;
    // One-time capability check (slIsFeatureSupported on this adapter).
    bool m_dlssSupported = false;
    // This record's snapshot: filled after the target Ensure block so the
    // jitter (UpdateFrameUniforms), the MSAA gate and the tonemap retarget
    // all agree with the pass-emission gate below.
    bool m_dlssFrameActive = false;
    // History reset request: set on deactivation/mode/extent change, held
    // until the next DLSS record consumes it (Constants::reset).
    bool m_dlssReset = true;
    // Halton jitter phase (record cadence like the T2x parity, not
    // per-image) + this record's snapshot of the jitter in render pixels.
    uint32_t m_dlssPhase = 0;
    uint32_t m_dlssPhaseCount = 8;
    smvk::DlssJitter m_dlssJitter{};
    // slDLSSSetOptions drift tracking (re-applied on mode/output change;
    // slFreeResources on deactivate — see RenderFrame's DLSS block).
    bool m_dlssOptionsApplied = false;
    smvk::DlssMode m_dlssOptionsMode = smvk::DlssMode::Off;
    uint32_t m_dlssOptionsW = 0;
    uint32_t m_dlssOptionsH = 0;
    // Reset bookkeeping: extents/mode the last DLSS record saw.
    smvk::DlssMode m_dlssLastMode = smvk::DlssMode::Off;
    smvk::Extent2D m_dlssLastRenderExtent{0, 0};
    smvk::Extent2D m_dlssLastSwapExtent{0, 0};

    bool DlssRequested() const {
        return m_dlssMode != smvk::DlssMode::Off;
    }
    // Hard requirements: Streamline alive + adapter support + motion
    // vectors (camera-motion input) + valid upscaler targets.
    bool DlssActive() const {
        return DlssRequested() && smvk::DlssAvailable() && m_dlssSupported &&
               m_passes.motionVectors && m_viewportResources.motionVectors.Valid() &&
               m_viewportResources.dlss.Valid();
    }

    bool SmaaRequested() const {
        return m_passes.smaa && !m_dlssFrameActive &&
               (m_aaMode == AaMode::Smaa1x || m_aaMode == AaMode::SmaaT2x);
    }
    // Motion vectors are a hard requirement (the neighborhood pass packs
    // velocity into alpha even in 1x mode), and so are the LUTs + programs.
    bool SmaaActive() const {
        return SmaaRequested() && m_viewportResources.smaa.Valid() && m_passes.motionVectors &&
               m_viewportResources.motionVectors.Valid();
    }
    bool SmaaT2xActive() const {
        // Keep categorical colours and line coverage on a fixed sample
        // grid. Spatial SMAA still runs without temporal colour history.
        return SmaaActive() && m_aaMode == AaMode::SmaaT2x && m_debugView != ViewMode::Meshlets &&
               !m_wireframe;
    }
    // UNORM sibling of the swapchain surface format. Used by the SMAA LDR
    // chain and the UI target: both hold gamma-encoded bytes that must be
    // stored raw (an _SRGB target would double-encode them on store); the
    // channel order matches the swapchain so the decode-on-write (smaa.h /
    // ui_composite) restores the tonemapper's values. Exotic surface
    // formats fall back to BGRA8.
    smvk::Format LdrUnormSibling() const {
        const smvk::Format surface =
            m_swapchain ? m_swapchain->GetSurfaceFormat() : smvk::Format::Undefined;
        if (surface == smvk::Format::BGRA8_SRGB || surface == smvk::Format::BGRA8_UNorm)
            return smvk::Format::BGRA8_UNorm;
        if (surface == smvk::Format::RGBA8_SRGB || surface == smvk::Format::RGBA8_UNorm)
            return smvk::Format::RGBA8_UNorm;
        return smvk::Format::BGRA8_UNorm;
    }
    smvk::Format LdrUnormSibling(const smvk::Framebuffer& fb) const {
        const smvk::Format surface = FrameSurfaceFormat(fb);
        if (surface == smvk::Format::BGRA8_SRGB || surface == smvk::Format::BGRA8_UNorm)
            return smvk::Format::BGRA8_UNorm;
        if (surface == smvk::Format::RGBA8_SRGB || surface == smvk::Format::RGBA8_UNorm)
            return smvk::Format::RGBA8_UNorm;
        return smvk::Format::BGRA8_UNorm;
    }
    // True when the chosen surface format is hardware-sRGB: swap-writing
    // passes then output linear (the store encodes); manual encode/decode
    // is keyed off this for the UNORM fallbacks.
    bool SwapchainIsSrgb() const {
        if (!m_swapchain)
            return false;
        const smvk::Format surface = m_swapchain->GetSurfaceFormat();
        return surface == smvk::Format::BGRA8_SRGB || surface == smvk::Format::RGBA8_SRGB;
    }
    bool FrameSwapIsSrgb(const smvk::Framebuffer& fb) const {
        const smvk::Format surface = FrameSurfaceFormat(fb);
        return surface == smvk::Format::BGRA8_SRGB || surface == smvk::Format::RGBA8_SRGB;
    }
    // ---- Auto-exposure (histogram meter + CPU eye adaptation, see
    // exposure.h). Meters the (possibly motion-blurred) scene HDR before
    // Bloom/Tonemap; the smoothed exposure feeds the tonemap push next
    // frame (1-frame lag) and scales the bloom threshold/knee so bloom
    // strength stays constant as exposure shifts.
    bool m_autoExposureEnabled = false;
    // Bench determinism pin (survives the scene seed — applied in
    // ResolveSceneLights): --bench pins fixed manual exposure,
    // but the per-scene PushPostfxEnv seed re-seeds m_autoExposureEnabled
    // from the authored env, silently re-enabling live eye adaptation
    // mid-bench and breaking capture comparability (only
    // TOURMALINE_AUTO_EXPOSURE re-pinned before). The pin re-applies after
    // every seed; -1 = no pin. The X key / UI checkbox stay live
    // afterwards (the pin applies only at load/rebind; a bench never
    // rebinds, so "X toggles it back live" keeps working).
    int m_autoExposurePin = -1; // -1 none, 0 pinned off, 1 pinned on
    // Headless-pin snapshot (layer 2 of the authored-content layering, see
    // Engine/App/RunConfig.h): stored once at Configure, re-applied by
    // ApplyHeadless*Overrides after every authored scene seed. Never
    // re-reads the environment, so pins are stable for the whole run and
    // the UI stays live after each application.
    RunConfig m_headlessPins{};
    float m_manualExposure = 0.001f;  // used when auto is off (== TONEMAP_EXPOSURE)
    float m_exposureAdapted = 0.001f; // smoothed exposure (seeded to manual)
    ExposureHistory<smvk::limits::MaxFramesInFlight> m_exposureHistory;
    float m_exposureTarget = 0.001f;      // last computed target (debug readout)
    float m_exposureEvBias = 0.0f;        // user EV trim (-4..+4)
    float m_exposureSpeedToDark = 1.0f;   // adapt rate when exposure rises (/s)
    float m_exposureSpeedToBright = 3.0f; // adapt rate when exposure falls (/s)
    float m_exposureMin = 0.00001f;       // absolute clamp (dark interior safe)
    float m_exposureMax = 0.05f;          // absolute clamp (night-sky safe)
    // CPU copy of the last histogram for the debug plot (filled by the
    // post-Execute readback; floats for ImGui::PlotHistogram).
    float m_exposureBinsUi[smvk::kExposureBinCount] = {};
    uint32_t m_exposureSamples = 0; // metered pixels last frame
    // Flight slice this frame's histogram lives in (recorded in
    // RenderFrame; the download after Execute reads the same slice).
    uint32_t m_exposureFrame = 0;
    bool AutoExposureAvailable() const {
        return m_autoExposureEnabled && m_passes.exposure && !m_physicalCamera.enabled &&
               m_viewportResources.exposure.Valid() && m_viewportResources.exposure.ShadersValid();
    }
    float EffectiveExposure() const {
        const float base = m_physicalCamera.enabled  ? m_physicalCamera.exposure()
                           : AutoExposureAvailable() ? m_exposureAdapted
                                                     : m_manualExposure;
        return m_cinematicLens ? base * std::exp2(m_cinematicLens->exposureStops) : base;
    }
    // Fixed reference exposure for the debug views (F2..F6). Debug colors
    // are authored in display space (the flat palette pre-scales below and
    // the unlit/cascade/vertex-color FS divide by the same value), and
    // metering is frozen for them anyway (ExposureMeteringActive holds
    // the last scene exposure). Rendering at a FIXED exposure instead of
    // the held one keeps debug frames deterministic and the authored
    // colors independent of the scene's adaptation state. Mirrors
    // TONEMAP_EXPOSURE (world_renderer.cpp) — keep in sync.
    static constexpr float kDebugViewExposure = 0.001f;
    // Exposure actually applied this frame: the adapted/manual value in
    // views that preserve scene shading, the fixed reference otherwise. Shading
    // (FrameUniforms.exposure), the flat debug gains AND the tonemap pass
    // all read this, so the 1/exposure pre-scale cancels end-to-end.
    float FrameExposure() const {
        return UsesSceneExposure(m_debugView) ? EffectiveExposure() : kDebugViewExposure;
    }
    // True when a debug visualization REPLACES the scene pixels this
    // record: any non-Lit ViewMode (F2..F11 flat programs), the GI
    // baked debug views (R/F8) or a DS visualizer (Y, DS_DEBUG_VIZ).
    // Scene post-fx that composites ON TOP of those pixels — SSR
    // reflections (additive), bloom (additive), volumetric fog (Beer-Lambert throughput +
    // scatter) and the SSR-only receiver-material layer (prepass
    // stencil + PaneMask) — stays off while true,
    // same discipline as the metering freeze in ExposureMeteringActive:
    // compositing over a flat readout pollutes it (reflections of the
    // palette itself, fog-faded heat colors) the way metering it would
    // poison the exposure.
    bool DebugVisualizationActive() const;
    // The LIT-PATH half of the debug-view gate: true when the debug view
    // REPLACED Main's lit fragment path (a flat FS, the GI baked views,
    // a DS visualizer) — the MRT ambient exports (aoTerm/envSpec) are
    // zeros and the AO compose is a no-op, so the LIT-PATH consumers
    // (the thin G-buffer leg's want gate, the shared HZB build, the AO
    // chain, the diffuse SSGI chain) skip. The Ssgi* views are NOT flat
    // swaps — they render through the SSGI compose's debugView push and
    // need the lit path + every one of those inputs LIVE (Main ran the
    // real lit FS; the SSGI compose replaces the pixels POST-Main) — so
    // they are excluded here while DebugVisualizationActive() (the
    // composites-over-readout gate: SSR/bloom/fog/blur/DOF) still trips
    // for them: those composites must stay off the readout either way.
    bool FlatDebugViewActive() const;
    // ---- Bloom chain (HDR down/up, see bloom.h) ----
    bool m_bloomEnabled = true; // runs before Tonemap; gated with m_passes.bloom (B)
    float m_lensFlareIntensity = 0.f;
    float m_bloomIntensity = 0.6f; // tonemap bloom-add scale (== BLOOM_INTENSITY)
    float m_bloomThreshold =
        800.0f; // pre-exposure HDR at the manual-exposure reference (== BLOOM_THRESHOLD; knee
                // tracks at 0.25x; exposure-aware scaling inverts to 1/exposure)
    // Opt-in tiled FFT convolution bloom quality mode (the #349 quality
    // pass). Toggled by the ImGui checkbox + TOURMALINE_BLOOM_FFT pin;
    // standard SPD/raster bloom is the default. The bloom chain re-creates
    // (Ensure sees the useFft drift) when it flips.
    bool m_bloomUseFft = false;
    // ---- Tonemap operator (see Engine/Rendergraph/tonemap.h + tonemap.frag.hlsl) ----
    // 0=Reinhard, 1=ACES, 2=Uncharted2, 3=GT7 (default). ImGui combo in the
    // Exposure section; applied per-frame onto the tonemapDesc push.
    uint32_t m_tonemapMode = smvk::kTonemapGT7;
    // SDR display preview trims, applied after LUT and before the sRGB encode.
    // Not a monitor ICC/EDID profile, HDR calibration or physical nit control.
    float m_displayRedGain = 1.0f;
    float m_displayGreenGain = 1.0f;
    float m_displayBlueGain = 1.0f;
    float m_displayBrightness = 1.0f;
    bool m_displayTestPattern = false;

    // Clipping-view thresholds (IsClippingDebugView; display-encoded SDR
    // luma, ImGui sliders in the Debug panel): shadow at/below, highlight
    // at/above. Defaults 0.01/0.99 over the sRGB-encoded 0..1 range.
    float m_shadowClipThreshold = 0.01f;
    float m_highlightClipThreshold = 0.99f;
    // ---- AO (the SSGI post chain — Engine/Rendergraph/ssgi.h; GTAO is
    // deprecated and removed). Runs AFTER Main (Main exports the
    // AO-sensitive lighting through an aoTerm MRT target, the compose
    // subtracts aoTerm*(1-aoEff) from the HDR — no temporal lag, Main
    // never samples AO). O cycles No AO -> SSAO -> SAO -> CORTAO. ----
    enum class AoMode : int { None = 0, Ssao = 1, Sao = 2, Cortao = 3 };
    AoMode m_aoMode = AoMode::Cortao;
    float m_ssaoRadius = 0.5f;        // view-space sample radius (m, shared SSAO/SAO)
    float m_ssaoBias = 0.025f;        // self-occlusion / horizon bias
    float m_ssaoIntensity = 1.0f;     // compose-side aoEff lerp (was default_lit's hot.aoIntensity)
    float m_ssaoMaxDistance = 25.0f;  // fade-out distance (m) + the .g encode range
    int m_ssaoSamples = 16;           // SSAO hemisphere taps 1..32
    float m_ssaoBlurSharpness = 8.0f; // blur depth edge weight
    int m_saoSamples = 11;            // SAO spiral taps 1..32
    int m_saoSpiralTurns = 7;         // SAO extra spiral twist 1..16
    // Compat: SSAO on/off maps onto AoMode (None vs Ssao); SAO counts as on.
    [[nodiscard]] bool SsaoEnabled() const {
        return m_aoMode != AoMode::None;
    }
    // ---- Diffuse screen-space GI (Engine/Rendergraph/ssgi_diffuse.h —
    // one cosine-hemisphere bounce at half res, the energy-conserving
    // REPLACEMENT of the diffuse ambient slice, NOT an additive stack).
    // Independent of SSR (specular stays SSR's) and of AO (the baseline
    // sourcing switches with it). Default OFF: experimental v1 — enable
    // via the render-settings checkbox or TOURMALINE_SSGI=1. Gated off
    // under MSAA (no stable single-sample G-buffer companion) and under
    // the flat debug views (the Ssgi* compose views keep it live). ----
    bool m_ssgiDiffuseEnabled = false;
    float m_ssgiDiffuseIntensity = 1.0f;      // s: the replacement strength (0 = off)
    float m_ssgiDiffuseMaxDistance = 5.0f;    // ray length budget (m) — the LOCAL bounce
    float m_ssgiDiffuseThickness = 0.3f;      // depth acceptance band (m)
    float m_ssgiDiffuseTemporalBlend = 0.9f;  // history weight 0..0.98
    float m_ssgiDiffuseBlurSharpness = 10.0f; // bilateral depth edge weight
    int m_ssgiDiffuseMaxIntersections = 64;   // traversal cap (exhaustion = miss)
    bool m_ssgiDiffuseTaaEnabled = true;      // temporal accumulation of the GI layer
    // Diagnostic exposure for the HDR SSGI debug views (raw/layer/
    // baseline/contribution — IsSsgiHdrDebugView): +EV, pushed as
    // exp2(EV) into SsgiDiffuseComposePush::debugGain. Physical-unit
    // scenes meter at ~0.001 exposure, which tonemaps dim indirect
    // readouts to near-black. Start at +2 EV to keep bright meadow
    // bounces readable. Slider in the Debug panel (shown while an HDR view is
    // active), headless pin TOURMALINE_SSGI_DEBUG_EV. The confidence
    // view never reads it (it self-normalizes via 1/exposure).
    float m_ssgiDebugEv = 2.0f;
    // Record-sequence state (the SsrTaaState discipline): parity picks
    // the history slot the next temporal record writes; invalidated on
    // target rebuild and motion-vector loss.
    smvk::SsgiDiffuseTaaState m_ssgiDiffuseTaa;
    // True when this record emitted the temporal chain (end-step input).
    bool m_ssgiDiffuseFrameRanTemporal = false;
    // ---- Forward+ light debug overlay (drawn in the ImGui UI pass) ----
    // CPU copy of the last light set (positions/colors/types), projected
    // through the frame viewProj and drawn as points + buffer indices.
    struct DebugLight {
        glm::vec3 position{};
        glm::vec3 color{}; // linear RGB
        int type = 0;      // 0=point, 1=spot (kForwardPlusPoint/Spot)
    };
    std::vector<DebugLight> m_debugLights;
    // Skydome visibility (K): a debug visibility toggle like wireframe /
    // hide-transparent — NOT environment state (the renderer owns no
    // environment; it renders the world's scene env). The pass-set flag
    // m_passes.skydome stays the pipeline-shape switch.
    bool m_skyEnabled = true;
    smvk::Skydome m_skydome{};
    // Camera selection is shared by the 1x prepass, GPU Scene occluders
    // and Main. The mirrored camera selects its own terrain geometry.
    // m_passes.terrain controls pipeline shape and m_terrainEnabled
    // controls debug visibility.
    bool m_terrainEnabled = true;
    smvk::terrain::TerrainField m_terrain{};
    tour::TerrainGeometry m_terrainGeometry{};
    // Heightfield shadow mode/steps for the terrain frag tail (RunConfig
    // snapshot at Configure: TOURMALINE_TERRAIN_HFSHADOW[_STEPS]).
    int m_terrainHfShadow = 2;
    bool m_canopyFog = true;
    int m_terrainHfSteps = 32;
    // World env tiles (Engine/WorldPartition/WorldEnvTiles.h — the runtime
    // rework of the old OBB-volume zone system): the zone tables BAKE onto
    // the 64 m tile grid whenever they change (a cheap per-frame HASH, not
    // a per-frame pack) and the terrain/volumetric shaders resolve a zone
    // by TILE ADDRESS. ALWAYS ON: the base record ([0], the scene's DEFAULT
    // environment, the old zone-zero) is the weight-1 fallback everywhere
    // (out-of-grid included). The old runtime toggle (m_envZonesEnabled)
    // and the authored ::tour::TransformHierarchy::envZonesEnabled master switch are retired —
    // the field stays on the tour/pak wire (forced true at every read) for
    // format compatibility.
    tour::worldpartition::WorldEnvTiles m_envTiles;
    uint64_t m_envTilesDirtyHash = 0;         // the zone-table fingerprint
    bool m_envTilesPublished = false;         // buffers exist + built
    uint32_t m_envTileZoneCount = UINT32_MAX; // overflow log dedupe
    bool m_envCooked = false;
    bool m_envCookedHashInitialized = false;
    uint64_t m_envCookedHash = 0;
    tour::worldpartition::WorldId m_envCookedWorld = 0;
    EnvPageReader m_envPageReader;
    struct EnvPageJob {
        tour::worldpartition::WorldSubcellKey key{};
        uint64_t ticket = 0;
        std::future<std::pair<bool, std::vector<uint32_t>>> future;
    };
    std::vector<EnvPageJob> m_envPageJobs;
    void DrainEnvPageJobs();

    // Hashes the zone tables + transforms (the bake inputs) and rebuilds +
    // re-uploads the tiles on change (see UpdateEnvTiles — called before
    // UpdateFrameUniforms).
    void UpdateEnvTiles(uint32_t currentFrame);
    // ---- Texture inspector (aux-texture debug view) ----
    // A SEPARATE floating ImGui window (not part of the debug panel — it
    // only opens on the keybind::TEXTURE_VIEWER_TOGGLE shortcut, backtick),
    // so the panel stays lean and the list/preview never cost panel space.
    // Lists the LIVE textures (ResourceManager::ListTextureInfos — one
    // row per pool texture, no content filter: every texture is one click
    // away) and previews a clicked one through the ImGui OVERLAY's
    // user-texture bindings (AddUserTexture / AddUserTextureView — the
    // backend's descriptor registration wrapped behind RHI-opaque types;
    // NO Vulkan detail crosses into this renderer). Plain 2D previews
    // directly; CUBEMAPS get six per-face View2D bindings (+X -X +Y -Y
    // +Z -Z, shown as a 3x2 grid — the ImGui backend samples Texture2D
    // only, so the cube's own default view is unusable as a preview).
    // Staleness is a FEATURE: a selected handle dropping out of the
    // listing (destroyed — the pool generation bumped, exactly what
    // UpdateTexture's recreate path does) drops the preview and the face
    // views instead of sampling a dead view.
    TextureViewerReplay m_textureReplay;
    bool m_texDebugWindow = false; // backtick opens/closes
    // VRAM usage viewer (Ctrl+M): floating tool window listing the GPU
    // memory heaps — sizes + VMA budgets/usage per heap (see
    // RefreshGpuMemoryStats / GpuMemoryHeap). No owned GPU state; pure
    // read of m_gpuMemHeaps.
    bool m_vramWindow = false; // Ctrl+M opens/closes
    // Shared XZ canvas plus the runtime-only diagnostic layers.
    worldmap::State m_map;
    bool m_worldMapWindow = false;
    bool m_worldMapGiVolumes = true;
    bool m_worldMapProbes = true;
    bool m_worldMapLights = true;
    // WorldFields layer (Engine/WorldFields): the fog field's clipmap
    // windows + resident/in-flight brick footprints per LOD, and a fog
    // DENSITY heat overlay sampled from the procedural reference at the
    // camera's height (cooked content replaces the reference function —
    // the overlay is a debug view of the SOURCE, the atlas shows
    // residency).
    bool m_worldMapFields = true;
    bool m_worldMapFogHeat = true;
    // WorldPartition layer: the streaming interest (position + velocity
    // lead) and the 256 m root-cell / 64 m subcell grid under its radius.
    bool m_worldMapCells = false;
    // Scene-layer streaming tiles (the ScenePageStreamer districts): one
    // AABB per manifest scene, colored by residency (loaded / in-flight /
    // available) — the district-level streaming debug.
    bool m_worldMapSceneTiles = false;
    // Per-draw collection scratch (the WorldFields debug API, reused).
    std::vector<worldfields::WorldFieldSystem::WorldFieldDebugBrick> m_worldMapBrickScratch;
    void DrawWorldMapWindow();
    smvk::TextureHandle m_texDebugSelected{}; // empty = none selected
    uint64_t m_texDebugPreview = 0;           // 2D: the overlay's user-texture binding (0 = none)
    // Cubemap selection: 6 per-face 2D views (Holder = auto-destroy on
    // reassign/reset) + their overlay bindings. Cube arrays (6*N layers)
    // preview cube 0 (faces 0..5).
    std::array<smvk::Holder<smvk::ImageViewHandle>, 6> m_texDebugCubeViews{};
    std::array<uint64_t, 6> m_texDebugCubePreview{};
    uint32_t m_texDebugSampler = UINT32_MAX; // preview sampler (clamp/linear, created once)
    // Drops the preview binding(s) + selection (window closed / toggle
    // off): the overlay's retire is DEFERRED (RetireUserTexture — the
    // binding's descriptor set is referenced by the frame's ImGui draw
    // data + up to smvk::limits::MaxFramesInFlight in-flight submissions; the old
    // immediate free bound a freed set and faulted the device on the
    // X-close — the close-click frame's body still rendered the preview
    // before the drop); the face views' Holders reset (their VkImageViews
    // retire through the RMI destroy) so a dropped selection never
    // samples a dead view.
    void DropTexDebugSelection() {
        if (m_texDebugPreview != 0 && m_uiTextureService.retire)
            m_uiTextureService.retire(m_texDebugPreview);
        m_texDebugPreview = 0;
        for (uint64_t& id : m_texDebugCubePreview) {
            if (id != 0 && m_uiTextureService.retire)
                m_uiTextureService.retire(id);
            id = 0;
        }
        for (auto& v : m_texDebugCubeViews)
            v = nullptr; // Holder reset -> DestroyImageView
        m_texDebugSelected = {};
    }
    // Selects + previews a listed texture (click OR arrow-key nav focus -
    // the shared body of both paths; see the viewer draw site). 2D gets
    // one binding; cubemaps get the six per-face views + bindings.
    void SelectTexDebugTexture(const smvk::TextureInfo& t);
    tour::CameraPositioner_FirstPerson m_cameraPositioner =
        tour::CameraPositioner_FirstPerson(glm::vec3(0.0f, 1.0f, 0.0f), // pos
                                           glm::vec3(0.0f, 1.0f, 1.0f), // target
                                           glm::vec3(0.0f, 1.0f, 0.0f)  // up
        );
    tour::Camera m_camera = tour::Camera(m_cameraPositioner);
    // (The virtual cursor for FPS mouselook moved to WorldRendererElement
    // with the camera drive.)
    // ---- Texture streaming (mip-tail residency, see
    // Engine/Renderer/texture_streamer.h). Owns residency for glTF-loaded
    // textures and for pak v4 digest textures (objects + tail registered
    // by the host's world source; digest-less pak blobs stay
    // full-resident, the pre-v4 behavior).
    bool m_textureStreamingEnabled = true;
    // Mip bias for the streamer's demand (RunConfig::texstreamMipBias via
    // ApplyRunConfig): the resolution-scaling study pins asset quality to
    // the 1080p reference with log2(render_scale) here, so the studied
    // resolutions differ ONLY in pixels, never in demanded asset quality.
    float m_texstreamMipBias = 0.0f;
    // Geometry LOD streaming (Renderer/geometry_streamer.h): the env
    // gate arms it at cluster load (what defers); this active flag is
    // the per-frame tick gate - set at scene registration when the
    // world still holds deferred siblings, cleared when the last one
    // promotes.
    bool m_geometryStreamingActive = false;
    tour::GeometryStreamer m_geometryStreamer{};
    tour::LinearPtr<tour::TextureStreamer> m_textureStreamer;
    struct EcotopeStream;
    std::unique_ptr<EcotopeStream> m_ecotopeStream;
    void UpdateEcotopeStreaming(const tour::worldpartition::StreamingInterest& interest);
    size_t m_textureWarmCursor = 0;
    uint32_t WarmViewTextures(smvk::Extent2D extent, uint64_t residentBytes, uint32_t streamFrame);
    // ---- Async readback ticket (exposure histogram + deferred-shadow
    // counters) ----
    // Submit + non-blocking poll each tick: the render thread NEVER waits
    // on the graphics-queue backlog (the old sync download locked for the
    // whole in-flight frame). One ticket in flight; while pending, new
    // ticks skip their submit (results land 1-2 frames later instead of
    // the old 2-3 — adaptation is time-damped, streaming is laggy anyway).
    uint64_t m_asyncReadbackTicket = 0;
    uint32_t m_pendingReadbackSlot = 0;
    bool m_pendingReadbackHasExposure = false;
    bool m_pendingReadbackHasDs = false;
    bool m_pendingReadbackHasGfxKept = false;
    bool m_pendingReadbackHasGpuSceneDemand = false;
    std::array<uint32_t, smvk::kExposureBinCount> m_pendingExposureBins{};
    std::array<uint32_t, smvk::kDsCounterCount> m_pendingDsCounters{};
    // GPU-scene LOD demand feedback (the work selector's DemandEntry stream):
    // the GPU-selected drawn/desired LODs, read back with the same async
    // no-stall ticket discipline and consumed into World::lodDemand_ /
    // lodDrawnSet_ in UpdateGeometryStreaming. Sized to the submitted count.
    std::vector<tour::gpu_scene::SceneDemandEntry> m_gpuSceneDemandReadback;
    uint64_t m_gpuSceneDemandTicket = 0;
    uint32_t m_gpuSceneDemandCount = 0;
    // The count at SUBMIT time, frozen for the in-flight download: the live
    // m_gpuSceneDemandCount keeps growing with the per-frame candidate count,
    // so the poll loop must read exactly the entries the submit actually
    // staged, never the newer count (an OOB read otherwise).
    uint32_t m_pendingGpuSceneDemandCount = 0;
    // GPU-cull kept-count readback (the "0/797 culled" fix): the CPU stats
    // cannot see the GPU-mode cull (clustersCulled only counts the CPU-mode
    // path), so the filter's atomic filtered-offset counter word (zeroed by
    // the batch-cull dispatch, accumulated per KEPT entry - word
    // CullStateCounterWord of the cullState slice, RUNTIME since the
    // dynamic-capacity cutover) rides the same ticket:
    // 4 bytes, ~a few frames stale (retired-slice cadence), landed into
    // m_gfxKeptBatches for the HUD/panel culled computation.
    // m_pendingGfxKeptWord: the counter word offset CAPTURED AT SUBMIT —
    // the same span shape must accompany submit and poll, and a mid-flight
    // capacity grow moves the suffix.
    uint32_t m_pendingGfxKept = 0;
    uint32_t m_pendingGfxKeptWord = 0;
    uint32_t m_gfxKeptBatches = 0;
    bool m_gfxKeptValid = false;
    // TMP-DIAG (TOURMALINE_FILTERAUDIT=<frame>): one-shot async readback of
    // the gfx filter chain's per-frame state — the draw-cull verdict words
    // (cullState), the batch-cull kept bits (both parity regions' live
    // slot span), the filter's indirect commands and the batch headers —
    // for the LOD-sibling draw-drop hunt (distant sibling draws pushed,
    // never culled by any flag-gated stage, yet nothing rasterizes; the
    // data side is fully audited clean, so the kill is in the chain). The
    // poll prints per-draw verdict/kept/command tables to correlate with
    // the registration dump (gfx mesh -> uri). Remove later.
    uint64_t m_filterAuditTicket = 0;
    uint32_t m_filterAuditSlot = 0;
    uint32_t m_filterAuditBatchCount = 0;
    uint32_t m_filterAuditDrawCount = 0;
    // Submit-time cull-state word layout (RUNTIME since the dynamic-
    // capacity cutover — a mid-flight grow moves the suffix, and the same
    // span shape must accompany the submit and its poll): the counter
    // word index and the kept parity-region byte stride of the audited
    // flight slice.
    uint32_t m_filterAuditCounterWord = 0;
    uint32_t m_filterAuditKeptStride = 0;
    tour::ArenaFlatArray<uint32_t> m_filterAuditVerdicts; // cullState words (runtime-sized)
    tour::ArenaFlatArray<uint32_t> m_filterAuditKept[2];  // per parity region, live slots
    tour::ArenaFlatArray<uint32_t> m_filterAuditIndirect; // 5 words per slot
    tour::ArenaFlatArray<uint32_t> m_filterAuditBatches;  // 4 words per slot
    tour::ArenaFlatArray<uint32_t> m_filterAuditMeshes;   // drawConstants[].mesh snapshot
    // CPU demand + budget tick. streamFrame must be monotonic (NOT the
    // swapchain slot); call once per RenderFrame after UpdateMaterials.
    void UpdateTextureStreaming(const FrameUniforms& frameData, smvk::Extent2D renderExtent);
    void UpdateGeometryStreaming();
    // True when this frame may meter exposure (auto + pass + lit view).
    // Shared by the histogram download and the batched feedback pairing.
    bool ExposureMeteringActive() const;
    // Bins -> percentile target + damped adapt (tail of the async-poll
    // path; the old sync UpdateAutoExposure — a full-graphics-backlog
    // stall per frame — was replaced by UpdateReadbacks and removed).
    void AdaptExposureFromBins(const std::array<uint32_t, smvk::kExposureBinCount>& bins);
    // Exposure, LOD demand and culling counters share a non-blocking ticket.
    void UpdateReadbacks(uint32_t frameSlot, bool meterGate);
};

} // namespace tour
