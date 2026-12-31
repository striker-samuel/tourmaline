// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "ThumbnailGenerator.h"
#include "editor_brush_path.h"
#include "editor_day_night.h"
#include "editor_isolate_visibility.h"
#include "editor_outliner.h"
#include "editor_pick_bounds.h"
#include "editor_prefab_layers.h"
#include "editor_presence.h"
#include "editor_stroke.h"
#include "editor_tcp.h"
#include "editor_texture_demand.h"
#include "editor_world_notes.h"
#include "scene_terrain.h"
#include <Engine/App/RunConfig.h>
#include <Engine/ImGui/RenderScaleEdit.h>
#include <Engine/Placement/brush_interaction.h>
#include <Engine/Scene/atmosphere_settings.h>
// GltfEditor: inspect + cook glTF scenes with a .tour overlay.
//
// Loads a glTF straight into a GPU World (same importer as App/PakCooker),
// shows it in a minimal forward viewport with two shading modes
// (Unlit / Lit - lighting varies by view mode), and lets the user:
//   - pick nodes in the 3D view (CPU raycast) or the outliner,
//   - move/rotate/scale them with a selection gizmo (highlight drawn as a
//     wireframe overlay + AABB lines),
//   - reassign materials per node (combo over all imported materials),
//   - flag subtrees to skip lightmap baking (::tour::TransformHierarchy::noLightmap),
//   - reparent nodes (drag&drop / detach),
//   - undo/redo everything (CRUD command stack),
//   - save it all to an ASCII .tour file (Maya-style, no blobs) and cook
//     the edited scene to a .pak via PakCooker --tour (deterministic
//     replay bake, full lightmap support).
//
// Layout and Lighting use the bindings in editor_modal.cpp.
//
// VIP: the editor never reimplements cooking or baking — the .tour command
// log is the interchange, PakCooker replays it onto a fresh import.

#include <array>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <glm/glm.hpp>

#include "editor_asset_index.h"
#include "editor_asset_inspect.h"
#include "editor_asset_ops.h" // browser delete planning (pending plan member)
#include "editor_asset_picker.h"
#include "editor_content_server.h"
#include "editor_fibers.h" // EDITOR-ONLY job pool (see editor_fibers.cpp)
#include "editor_live_preview_policy.h"
#include "editor_play_v1.h"
#include <Engine/App/Element.h> // the synchronized-tick element contract (WorldLayer)
#include <Engine/App/app.h>
#include <Engine/App/world.h>
#include <Engine/App/world_map_view.h>
#include <Engine/Asset/cluster_serializer.h>
#include <Engine/Asset/cook_asset.h> // GI/lightmap cook assets (browser creation)
#include <Engine/Asset/pak.h>
#include <Engine/Asset/tour.h>
#include <Engine/Asset/touranim.h>
#include <Engine/Camera/camera.h>
#include <Engine/GI/lightmap.h>
#include <Engine/GI/triangle_bvh.h>
#include <Engine/ImGui/imgui_overlay.h>
#include <Engine/Renderer/ReferenceSceneRenderer.h>
#include <Engine/Renderer/cubemap_placement.h>
#include <Engine/Renderer/light.h>
#include <Engine/Renderer/material_gpu_records.h>
#include <Engine/Renderer/texture_streamer.h>
#include <Engine/Rendergraph/cascadedshadowmap.h>
#include <Engine/Rendergraph/depth.h>
#include <Engine/Rendergraph/giprobe.h>
#include <Engine/Rendergraph/hdr.h>
#include <Engine/Rendergraph/tonemap.h>
#include <Engine/Vfs/vfs.h>
#include <artifact_cache/artifact_cache.h>
#include <artifact_cache/assetdb.h>
#include <artifact_cache/store_adapter.h>
#include <atomic>
#include <future>
#include <source_import/asset_export.h>   // the preprocessed asset derivation
#include <source_import/gltf.h>           // SourceGuidResolver (the hook below)
#include <source_import/source_formats.h> // the mesh-source gate (.gltf/.glb/.obj)

// ABI-checked shared structs (offsets asserted against common.hlsli).
#include "editor_light_report.h"
#include <Engine/Renderer/Renderer.h>
#include <Engine/Renderer/WorldRenderer.h>
#include <Engine/WorldPartition/SceneChangeJournal.h>

#include <tiny_gltf.h>

#include <imgui.h> // menu-bar gem mark + inspector pages

#include "editor_commands.h"
#include "editor_gizmo_transform.h"
#include "editor_particle_asset.h"
#include <Engine/Placement/placement_terrain.h>

#include "editor_animation.h"
#include "editor_cue_edits.h"
#include "editor_ecotope_panel.h"
#include "editor_placement.h"
#include "editor_state_machine.h"
#include "editor_surface_brush.h"
#include "editor_terrain_exchange.h"
#include "ui/panel_windows.h"

namespace editor {
struct FixtureCapture;
namespace ui {
struct Rect;
enum class PaletteAction : int;
} // namespace ui

// ---------------------------------------------------------------------------
// The WYSIWYG world LAYER (the synchronized-tick element — the pump's
// phases replace the old mid-frame bolt-in): the world renderer rides
// the element contract so the editor frame and the world frame stay in
// ONE rhythm —
//   onUpdate (the boundary phase, BEFORE the host's acquire): the lazy
//     launch/stop/relaunch lifecycle (the heavy attach/detach destroys
//     land with the previous frame fully presented), Tick + the camera
//     drive + the extent settle (EnsureInlineExtent) + the readback
//     housekeeping — ALL state work, nothing recording.
//   onRender (the layer phase, between acquire and present in stack
//     order): RenderLayerInto — the record only, at the between-rounds
//     position the drive always had.
//   onResize (the pump's recreate boundary, BEFORE the acquire): the
//     world's OnSwapchainRecreated — the inline-target invalidation
//     happens with no work in flight, the re-ensure lands in the next
//     settle, at the boundary.
// The old DriveWysiwygLive ran all of this MID-FRAME (between the
// editor's recording rounds, the frame command buffer open) — the
// frame-blind placement the gesture-crash hunt pinned.
// ---------------------------------------------------------------------------
class WorldLayer final : public tour::IAppElement {
  public:
    explicit WorldLayer(class EditorApp* app) : m_app(app) {}
    const char* ElementName() const override {
        return "World";
    }
    bool onAttach() override {
        return true;
    } // the world lifecycle is lazy (onUpdate)
    void onDetach() override {}
    void onUpdate(float dt) override;
    void onResize(smvk::Extent2D swapExtent) override;
    void onRender(tour::ElementFrame& frame) override;

  private:
    class EditorApp* m_app = nullptr;
};

// Menu-bar crystal mark (editor_branding.cpp): vector twin of the
// branding mark (branding/tourmaline-icon.svg), drawn straight into the
// given draw list. Returns the drawn width (the mark is wider than it
// is tall — Dummy() exactly that next to it).
float DrawTourmalineGem(ImDrawList* dl, const ImVec2& p, float h);

// The shared GI probe marker (editor_viewports.cpp): a regular octahedron
// ortho-projected from a fixed 3/4 view, painter-sorted + Lambert-shaded -
// the "gem" read that keeps individual probes distinct where same-color
// dot clusters smear. Used by the probe overlays (the cubemap manifest
// rows in DrawCaptureBallOverlay and the density-prediction markers in
// DrawBakeDensityOverlay); the color table stays the caller's.
void DrawProbeOctahedron(ImDrawList* dl, const ImVec2& center, float radius, ImU32 col);

// Octree-LEVEL ramp, byte-identical to the App's SG-GI probe overlay
// (WorldRenderer: coarse red -> fine pink; shared density language).
// Defined in editor_density.cpp; shared by the sggi density overlay and
// the GI-viz window's legend swatches.
extern const ImU32 kDensityLevelColors[8];

// Viewport camera clip + FOV shared by editor_app.cpp / editor_render.cpp.
inline constexpr float kEditorFovYDeg = 45.0f;
inline constexpr float kEditorNearClip = 0.05f;
inline constexpr float kEditorFarClip = 2000.0f;

// ImGui docking reserves the top toolbar and this bottom status strip.
// The Vulkan viewport follows the user-positioned dock window client rect.
inline constexpr float kEditorStatusH = 28.0f;

// Central viewport rect in window pixels (x/y = top-left offset).
struct ViewportRect {
    float x = 0.0f, y = 0.0f, w = 0.0f, h = 0.0f;
};

// ---------------------------------------------------------------------------
// Editor cameras: orbit-frame cameras owned by the EDITOR (never cooked,
// never part of the scene). Perspective (finite reversed-Z) or orthographic
// (Top/Side/Front); per-camera FOV + near/far + ortho half-height.
// ---------------------------------------------------------------------------
struct EditorCam {
    enum class Type : int { Perspective = 0, Orthographic = 1 };
    Type type = Type::Perspective;
    std::string name = "Perspective";
    // Maya-style orbit frame (target + yaw/pitch/distance, Y up).
    glm::vec3 target{0.0f, 1.0f, 0.0f};
    float yaw = 0.6109f;    // ~35 deg
    float pitch = -0.3142f; // ~-18 deg
    float dist = 6.0f;
    // Perspective clip + FOV.
    float fovYDeg = kEditorFovYDeg;
    float nearClip = kEditorNearClip;
    float farClip = kEditorFarClip;
    // Orthographic half-height (meters); zoom maps the wheel onto this.
    float orthoHalfH = 10.0f;
    // A clicked surface is an orbit pivot, independent of node selection.
    std::optional<glm::vec3> terrainFocus;

    // target stays on the optical axis. Picking a surface may put the
    // working pivot anywhere in the viewport without changing the lens.
    const glm::vec3& pivot() const {
        return terrainFocus ? *terrainFocus : target;
    }
};

// Eye position (orbit). For ortho the distance only positions the eye;
// depth is translation-invariant along the view axis.
glm::vec3 EditorCamEye(const EditorCam& c);
glm::mat4 EditorCamView(const EditorCam& c);
// Vulkan reversed-Z projection for the given aspect ([1][1] Y-flipped).
glm::mat4 EditorCamProj(const EditorCam& c, float aspect);

inline constexpr int kMaxViewports = 4; // single layout uses [0]; quad uses all

// ---------------------------------------------------------------------------
// Viewport shading mode. The F-keys match the APP'S DebugView shortcuts
// 1:1 (F1 lit, F2 unlit, F3 meshlets, F4 cascades, F5 lods, F6 vertex
// colors, F9 UV0, F10 UV1/lightmap, F11 POM) + P wireframe — the live
// viewport view modes are driven by exactly these, so the
// editor and a standalone App render the same view on the same key.
// ---------------------------------------------------------------------------
enum class ViewMode : int {
    Unlit = 0,        // default_unlit: baseColor + emissive, no lighting (F2)
    Lit = 1,          // default_lit: full PBR pipeline (F1)
    Uv0 = 2,          // default_uv0_debug: base UVs (F9)
    Uv1 = 3,          // default_uv1_debug: lightmap UVs (F10)
    VertexColors = 4, // default_vertexcolor_debug: vertex colors (F6)
    Baked = 5,        // baked atlas irradiance (F8 — App's GI debug view)
    Meshlets = 6,     // meshdebug: flat per-meshlet colors (F3)
    FlatUv0 = 7,      // UV preview channel: TEXCOORD0 + diffuse
    FlatUv1 = 8,      // UV preview channel: atlas UVs + legacy lightmap output
    Cascades = 9,     // shadow cascade coverage (F4)
    Lods = 10,        // LOD index by color (F5)
    Pom = 11,         // parallax occlusion mapping (F11)
    MatCap = 12,      // view-space terrain relief (Shift+F2)
};
inline const char* ViewModeName(ViewMode m) {
    switch (m) {
    case ViewMode::Unlit:
        return "Unlit";
    case ViewMode::Lit:
        return "Lit";
    case ViewMode::Uv0:
        return "UV0";
    case ViewMode::Uv1:
        return "UV1 (lightmap)";
    case ViewMode::VertexColors:
        return "Vertex colors";
    case ViewMode::Baked:
        return "Baked irradiance";
    case ViewMode::Meshlets:
        return "Meshlets";
    case ViewMode::FlatUv0:
        return "Flat UV (diffuse)";
    case ViewMode::FlatUv1:
        return "Flat UV (lightmap)";
    case ViewMode::Cascades:
        return "Cascade coverage";
    case ViewMode::Lods:
        return "LODs";
    case ViewMode::MatCap:
        return "MatCap";
    case ViewMode::Pom:
        return "POM";
    }
    return "?";
}
// Second viewport (side-strip inset showing a UV debug view next to the
// main view; F5 cycles). Skipped while the main view is itself a UV view.
enum class SecondView : int {
    Off = 0,
    Uv0 = 1, // base UVs
    Uv1 = 2, // lightmap UVs
};
inline const char* SecondViewName(SecondView m) {
    switch (m) {
    case SecondView::Off:
        return "Off";
    case SecondView::Uv0:
        return "UV0";
    case SecondView::Uv1:
        return "UV1 (lightmap)";
    }
    return "?";
}

// ---------------------------------------------------------------------------
// Gizmo interaction mode.
// ---------------------------------------------------------------------------
enum class GizmoMode : int {
    Translate = 0,
    Rotate = 1,
    Scale = 2,
};

// Transform gizmo ORIENTATION (Q quick menu): which axes the handles
// align to. World (DEFAULT) = the scene axes; Local = the selected
// node's world-rotated local axes. Scale is ALWAYS local (per-axis
// world scaling of a rotated node has no TRS form).
enum class GizmoSpace : int { World = 0, Local = 1 };
inline const char* GizmoSpaceName(GizmoSpace s) {
    switch (s) {
    case GizmoSpace::World:
        return "World";
    case GizmoSpace::Local:
        return "Local";
    }
    return "?";
}

// Transform gizmo PIVOT (Q quick menu): where the gizmo sits + the
// rotate/scale math origin. Node (DEFAULT, as before) = the node
// origin; BoundsCenter = the selection's subtree AABB center (rotate/
// scale compensate the translate so they act ABOUT the pivot; exact
// for uniform scale + any rotate, per-axis scale exact for unrotated
// nodes). Translate is pivot-independent (delta math).
enum class GizmoPivot : int { Node = 0, BoundsCenter = 1 };
inline const char* GizmoPivotName(GizmoPivot p) {
    switch (p) {
    case GizmoPivot::Node:
        return "Node origin";
    case GizmoPivot::BoundsCenter:
        return "Bounds center";
    }
    return "?";
}

// ---------------------------------------------------------------------------
// Viewport selection mode: Mesh (object/node, legacy), Face (single
// triangle highlight), Vertex (single vertex highlight). Highlight-only:
// the gizmo/inspector keep acting on the node; face/vertex never edits
// geometry (no acceleration structures, brute-force CPU picking only).
// ---------------------------------------------------------------------------
enum class SelMode : int {
    Mesh = 0,
    Face = 1,
    Vertex = 2,
};
inline const char* SelModeName(SelMode m) {
    switch (m) {
    case SelMode::Mesh:
        return "Mesh";
    case SelMode::Face:
        return "Face";
    case SelMode::Vertex:
        return "Vertex";
    }
    return "?";
}
// ---------------------------------------------------------------------------
// vi-style MODAL operation. One ACTIVE mode interprets every key via its
// own keymap (per-mode table first, global fallback; see editor_modal.cpp).
// Keys 1 and 2 select the workspace.
enum class EditorMode : int {
    Layout = 0,   // object-level editing: gizmos, selection, framing
    Lighting = 1, // sun/env + lightmap authoring: lm views, sun nudges
};
inline const char* EditorModeName(EditorMode m) {
    switch (m) {
    case EditorMode::Layout:
        return "LAYOUT";
    case EditorMode::Lighting:
        return "LIGHTING";
    }
    return "?";
}
// Exact-match modifier bits for ModalBindingDef::mods (all listed
// modifiers must be held, all unlisted ones released; see
// modal_bindings.h).
inline constexpr uint8_t kModalCtrl = 1;
inline constexpr uint8_t kModalShift = 2;
inline constexpr uint8_t kModalAlt = 4;

// ---------------------------------------------------------------------------
// Cook settings — SESSION-ONLY (machine-local paths; the bake knobs live
// on the scene's exportSettings NODE now: ::tour::SceneExportSettings, authored
// in the inspector, persisted as createNode -at exportSettings +
// setExportAttr tour verbs, consumed by Cook.exe off the replayed scene
// and by the editor bakes through ExportCfg()). outPak/contentDir never
// persist (the old tour cook block's "destination NOT persisted" rule).
// ---------------------------------------------------------------------------
struct CookSettings {
    std::string outPak = "content/paks/edited.pak";
    std::string contentDir = "content";
    std::string inVfs; // VFS path for --in-vfs when no tour
};

class EditorApp : public tour::App {
    using Super = tour::App;
    // The synchronized-tick world layer (see WorldLayer above): the
    // element's phases drive the WYSIWYG halves — onUpdate (the
    // boundary, before the host's acquire), onResize (the pump's
    // recreate boundary), onRender (the between-rounds record position).
    friend class WorldLayer;
    friend struct CommandPersistenceFixture;

  public:
    EditorApp();
    ~EditorApp() override;

    void SetGameEntry(CPlayEntry game) {
        m_playEntry = game;
    }
    void SetGameEntry(CppGameEntry game) {
        m_cppEntry = game;
    }

    // Source-scene open (paks are refused — they run in the App; the
    // editor is the WYSIWYG authoring tool over sources/assets).
    bool OpenScene(const std::string& path);
    // Open-dialog dispatch: .tour replays (OpenTourFile), else OpenScene.
    bool OpenAnySceneFile(const std::string& path);
    // Full-editor prefab mode uses the normal outliner and command stack.
    void RequestFullPrefabEdit(const std::string& path);
    void RequestReturnFromPrefab(bool save);
    bool LoadSglm(const std::string& sglmPath); // manual lightmap atlas inspect
    void ConfigureSessionFeed(const char* folder, bool receive, const char* captures) {
        m_sessionFeed.folder = folder;
        m_sessionFeed.receive = receive;
        if (captures)
            m_sessionFeed.captures = captures;
        if (receive)
            m_discardOnExit = true;
    }
    bool SessionFeedFailed() const {
        return m_sessionFeed.failed;
    }
    void ConfigureTcp(tcp::Config config) {
        m_tcpActions = !config.token.empty();
        m_tcpConfig = std::move(config);
    }
    bool ConfigureBrushReplay(const char* count);
    bool BrushReplaySucceeded() const {
        return !m_replay.cycles || m_replay.passed;
    }
    void StartEditingView(std::optional<tour::TerrainMatCap::Finish> finish) {
        m_viewports[0].viewMode = finish ? ViewMode::MatCap : ViewMode::Unlit;
        if (finish)
            m_matCap.finish = *finish;
    }
    void SetOutPak(const std::string& p) {
        m_cook.outPak = p;
    }
    // The REQUIRED --project pick (EditorLauncher's): set before Run,
    // opened at Initialize (see m_bootProject's block below).
    void SetBootProject(const std::string& dir, const tour::RunConfig& run) {
        m_runConfig = run;
        m_litPreview.aa = DefaultLitPreview().aa;
        m_bootProject = dir;
    }

  protected:
    bool Initialize() override;
    // Escape is editor-owned: never let App's held-Esc quit bypass
    // the unsaved-scene confirmation dialog.
    bool AllowEscQuit() const override {
        return false;
    }
    bool AllowWindowClose() override;
    void Shutdown() override;
    void DrawFrame() override;
    void EarlyUpdate() override {
        Super::EarlyUpdate();
    }
    void LateUpdate() override {
        Super::LateUpdate();
    }
    void OnFramebufferResized(int w, int h) override {
        Super::OnFramebufferResized(w, h);
        m_swapViews.clear(); // re-register against the new swapchain
        // Rebuild any ImGui descriptor cached across a swapchain reflow.
        DropLegacyStageTexture();
    }

  private:
    // ---- frame ----
    void RenderFrame(smvk::Framebuffer& fb);
    void UploadMaterials(uint32_t flight);

    // ---- scene ----
    bool LoadGltfIntoWorld(const std::string& path,
                           const std::string& tourOverride = {},
                           tour::Doc* definition = nullptr,
                           bool keepReferenceLayout = false);
    // Baked-atlas probe for the open SOURCE scene (SceneIdForHost stem,
    // project content first / bundled content second): the F8 baked view
    // on a definition with a lightmap bake.
    bool TryLoadSceneSglm();
    // GI volume bakes (probes-only pivot): the SCENE's baked
    // gi/<stem>.givolumemanifest + .givolume. Builds the preview hulls (AABB
    // clipped by the volume's planes) + the probe-grid sample for the
    // LIGHTING-mode view option (J cycles wireframe / fill / probes).
    bool TryLoadGiVolumes();
    static bool HasPakExtension(const std::string& path);
    // "A scene worth acting on" (replaces the old m_hasGltfModel gates —
    // a .tour definition just references ASSET UUIDS, so "has a source
    // glTF" was the wrong question): true when no world is loaded or the
    // merged scene carries no content (no meshes/lights/cameras). With
    // pak opens gone (paks run in the App), every non-empty editor scene
    // is definition-backed by construction.
    bool SceneEmpty() const;
    void UpdateTextureStreaming(smvk::Extent2D renderExtent);
    // ---- CPU geometry access (uniform, registry-backed) ----------------
    // The editor retains uploads on its world cluster (source imports),
    // so the world's asset registry resolves mesh/node -> CPU geometry
    // with no importer state kept alive. Null when the mesh/node is
    // missing or its cluster did not retain.
    const tour::MeshData* MeshUploadOf(uint32_t worldMeshIdx) const;
    const tour::MeshData* NodeMeshUpload(uint32_t node) const;
    static glm::mat4 LocalMatrixFromTRS(const glm::vec3& t,
                                        const glm::vec3& eulerDeg,
                                        const glm::vec3& s);
    // Structural world-scene edits (index-preserving; no Resolve needed).
    void ReparentNode(uint32_t node, uint32_t newParent);
    bool ChangeHierarchy(const std::vector<uint32_t>& nodes, uint32_t destination);
    void RefreshNodeDrawState(uint32_t node); // material-driven flags/drawItems
    void RefreshMaterialNodes(uint32_t mat);  // after shared material edits
    void RenameNode(uint32_t node, const std::string& name);

    // ---- render passes (editor_render.cpp) ----
    bool EnsureShaders();
    smvk::ShaderProgram& MainProgram(ViewMode m);   // per-viewport (Lit fallback)
    smvk::ShaderProgram& FlatUvProgram(ViewMode m); // uvflat0/uvflat1 (null-ish on miss)
    // UV-coordinate export program: same flat VS as uvflat1, fragment
    // outputs the atlas uv itself (uvflat1uv.frag — the QA view of the
    // parameterization, no atlas content read).
    smvk::ShaderProgram& FlatUvCoordProgram();
    // Flat UV draw path: the PRIMARY SELECTION's subtree meshes drawn
    // through the uvflat projection (unwrapped + texture content).
    void DrawFlatUvNodes(smvk::CommandBuffer& cmd,
                         ViewMode mode,
                         const tour::IRenderer::PushConstants& pc);
    // Flat UV wires (glTF model accessors) as line batches in NDC space.
    // Zoom/pan version (the UV window owns its nav); whole-scene exports
    // pass identity nav (1.0/zero, ignored — applyNav is false there).
    void BuildFlatUvWires(std::vector<tour::DebugLineVertex>& outLines,
                          ViewMode mode,
                          uint32_t subtreeRoot = UINT32_MAX,
                          float zoom = 1.0f,
                          glm::vec2 pan = glm::vec2(0.0f)) const;
    smvk::ShaderProgram& InsetProgram(); // program for m_secondView (Lit fallback)
    bool EnsureBuffers(uint32_t flightCount);
    bool EnsureDepth(smvk::Extent2D extent);
    // Per-viewport scene pass: offset/extent from m_viewports[vpIdx].rect,
    // frame slice + push constants from that viewport's camera.
    void RecordMainPass(smvk::LogicalImageViewHandle swapView,
                        int vpIdx,
                        uint32_t flight,
                        bool selectedWireOverlay);
    void RecordInsetPass(smvk::LogicalImageViewHandle swapView,
                         uint32_t flight); // UV side-strip (single layout, viewport 0)
    // Preview HDR -> swap tonemap layer for one rect (see m_sceneHdr): the
    // layer's rect on the swap (Load keeps the chrome + sibling layers),
    // the matching sub-rect (texel centers) of the shared full-window HDR
    // sampled through the tonemapper's srcUv window.
    void RecordViewportTonemap(smvk::LogicalImageViewHandle swapView,
                               const ViewportRect& rect,
                               const char* name);
    // The preview's standing exposure: the authored MANUAL value (the
    // App's adaptation seed - auto metering is App-only, the editor
    // preview has no histogram pass).
    float PreviewExposure() const;
    // Line overlay (grid + gizmos + light markers): ONE upload, ONE pass
    // PER VISIBLE VIEWPORT (that viewport's viewProj + rect).
    void RecordGizmoPass(smvk::LogicalImageViewHandle swapView,
                         tour::DebugDrawList* debugOutput = nullptr);
    void UpdateInsetFrameData(uint32_t flight, smvk::Extent2D stripExtent);
    // Viewport rects for the current frame (single: one central rect;
    // quad: 2x2 grid inside the central area) + hovered/active tracking.
    void ComputeViewportRects(smvk::Extent2D extent);
    // Per-viewport frame uniform build + upload (all visible viewports,
    // one slice per (flight, viewport); the ACTIVE viewport drives the
    // shadow cascade + light buffer).
    void UpdateFrameData(uint32_t flight);
    void UpdateCamera(float dt); // orbit/pan/zoom on the ACTIVE camera
    // Second-viewport state: active unless off or the main view already
    // shows UVs; strip rect (right side of the CENTRAL viewport) for the
    // inset pass + label. outX is window-absolute.
    bool SecondViewActive() const;
    static smvk::Extent2D InsetStrip(const ViewportRect& vp, uint32_t& outX);
    void DrawWorldNodes(smvk::CommandBuffer& cmd,
                        const tour::IRenderer::PushConstants& basePc,
                        bool maskedPhase,
                        bool selectedOnly,
                        bool shadowPass,
                        bool bakedOnly = false,
                        const std::vector<uint32_t>* draws = nullptr);
    // True when the world holds anything to draw (guards vertex bindings).
    bool HasDrawItems() const;

    // ---- picking (editor_pick.cpp) ----
    // mouseX/mouseY are VIEWPORT-LOCAL pixels of the given viewport;
    // viewProj is that viewport's frame (per-viewport cameras).
    struct PickHit {
        uint32_t node = UINT32_MAX;
        float t = 0.0f;
    };
    using PickBounds = picking::PickBounds;
    mutable PickBounds m_pickBounds;
    std::optional<PickHit> PickRay(glm::vec3 origin,
                                   glm::vec3 dir,
                                   const std::optional<glm::mat4>& main = {},
                                   bool trianglesOnly = false) const;
    const PickBounds& PickCandidates() const;
    mutable PickBounds m_prefabPickBounds;
    const PickBounds& PickCandidatesFor(tour::World& world, PickBounds& cache) const;
    std::optional<PickHit> PickWorldRay(tour::World& world,
                                        const PickBounds& bounds,
                                        glm::vec3 origin,
                                        glm::vec3 dir,
                                        const std::optional<glm::mat4>& main = {},
                                        bool trianglesOnly = false) const;
    std::optional<PickHit> PickNode(int vpIdx,
                                    float mouseX,
                                    float mouseY,
                                    smvk::Extent2D extent) const;
    bool UnprojectViewportDepthPoint(float x,
                                     float y,
                                     float depth,
                                     const glm::mat4& viewProj,
                                     glm::vec2 viewportSize,
                                     glm::vec3& point) const;
    // Screen-space gizmo-marker pick (lights, GI volume centers, cubemap
    // pins — nodes with no mesh to raycast): nearest marker within the
    // pixel threshold, X-ray semantics (wins over mesh hits). Honors the
    // same View-menu visibility toggles the markers draw with.
    std::optional<PickHit> PickGizmoMarker(int vpIdx,
                                           float mouseX,
                                           float mouseY,
                                           smvk::Extent2D extent) const;
    glm::vec3 MouseRay(float mouseX,
                       float mouseY,
                       smvk::Extent2D extent,
                       const glm::mat4& viewProj,
                       glm::vec3& outOrigin) const;

    // ---- gizmo (editor_gizmo.cpp) ----
    // Uses the ACTIVE viewport: mouse converted to viewport-local, hit
    // tests in that viewport's dims/viewProj. Shift = snapping (translate
    // snaps to the grid cell, rotate to m_snapRotateDeg, scale to
    // m_snapScaleStep).
    bool GizmoHandleInput(); // returns true while dragging
    bool GizmoHandlePointer(float mx, float my, bool shiftHeld);
    bool TransposeHandleInput(); // optional classic three-handle action line

    // ---- viewports + editor cameras (editor_render.cpp) ----
    // Layout: Single (viewport 0) or Quad (2x2, four cameras). Each
    // viewport binds one editor camera (combo in the viewport label)
    // AND its own VIEW MODE (Lit/Unlit/UV0/UV1/... — UV views are panel
    // types, not a global mode); the hovered viewport is ACTIVE (input,
    // gizmo, shadows, framing, F-key view switches).
    struct EditorViewport {
        int camIdx = 0;                    // index into m_editorCams
        ViewMode viewMode = ViewMode::Lit; // this panel's view
        ViewportRect rect;                 // computed every frame
        bool hovered = false;              // mouse inside this viewport
        tour::FrameUniforms frame{};       // CPU copy (picking/gizmo math)
        glm::mat4 viewProj{1.0f};
        uint64_t frameAddr = 0; // this flight's frame-uniform slice
        // Locked look-through: scene camera node id this panel follows
        // (-1 = free orbit via camIdx). Persists across undo (a deleted
        // node falls back to orbit until it comes back).
        int boundNode = -1;
    };

    struct BrushPointerInput {
        int viewport = 0;
        float screenX = 0.0f, screenY = 0.0f;
        float x = 0.0f, y = 0.0f; // viewport-local pixels
        float pressure = 1.0f;
        bool pen = false;
        bool eraser = false;
        bool shift = false, ctrl = false;
        bool inViewport = false;
        bool pressed = false, held = false, released = false;
    };
    BrushPressure TipPressure(float pressure) const {
        if (m_tool == Tool::Channels)
            return BrushPressure::scales(
                pressure, m_ecotopes.pressureStrength, m_ecotopes.pressureSize);
        return (m_tool == Tool::Scatter ? m_scatterPen : m_sculptPen).scales(pressure);
    }
    BrushPath m_brushPath;
    void LocateBrushPointer(BrushPointerInput& out) const;
    BrushPointerInput GetBrushPointerInput() const;
    void ApplyBrushInput(const BrushPointerInput& brushPointer,
                         bool brushAllowed,
                         bool reverse = false);
    void ReplayMarquee();
    bool ReplayBrush(BrushPointerInput& pointer);
    struct {
        int cycles{}, step{}, tick{}, wait{}, failures{};
        bool passed{}, tcpFollowup{}, penPath{}, checkBox{}, windows{};
        size_t before{}, after{};
        bool restored{};
    } m_replay;
    std::vector<EditorCam> m_editorCams; // Persp + Top + Side + Front defaults
    EditorViewport m_viewports[kMaxViewports];
    // Owned until graph recording completes. An empty culled list draws nothing.
    struct HelperDraws {
        glm::mat4 camera{1.f};
        std::optional<glm::mat4> main;
        bool valid = false;
        std::vector<uint32_t> indices;
    };
    mutable std::array<HelperDraws, kMaxViewports> m_helperDraws;
    bool m_helpersMainOnly = false;
    bool CullHelper(const EditorViewport& vp) const {
        if (m_vpLayout == 2 && &vp == &m_viewports[1])
            return true;
        return &vp != &m_viewports[0] && vp.frame.proj[3][3] > .5f &&
               vp.viewMode != ViewMode::Uv0 && vp.viewMode != ViewMode::Uv1 &&
               vp.viewMode != ViewMode::FlatUv0 && vp.viewMode != ViewMode::FlatUv1;
    }
    std::optional<glm::mat4> HelperMain(const EditorViewport& vp) const {
        if (m_vpLayout != 2 && m_helpersMainOnly && CullHelper(vp) && LiveViewViewport() == 0)
            return m_viewports[0].viewProj;
        return {};
    }
    int m_vpLayout = 0;  // 0 single, 1 quad, 2 live + light clay
    int m_lightFace = 3; // point light, initially down (-Y)
    static constexpr const char* kLightFaces[] = {"+X", "-X", "+Y", "-Y", "+Z", "-Z"};
    bool SetViewportLayout(int layout);
    void DrawLightViewControls();
    struct LightGround {
        smvk::Holder<smvk::BufferHandle> data;
        smvk::LogicalBufferHandle logical{};
        glm::vec4 bounds{};
        uint64_t scene{}, revision{};
    };
    std::array<LightGround, smvk::limits::MaxFramesInFlight> m_lightGround{};
    uint64_t PrepareLightGround(smvk::RenderPass&, uint32_t flight);
    smvk::Holder<smvk::ShaderModuleHandle> m_clayFs, m_clayGroundVs;
    smvk::ShaderProgram m_clayProgram{}, m_clayGroundProgram{};
    int m_activeVp = 0; // hovered/last-active viewport index
    int ViewportCount() const {
        return m_vpLayout == 1 ? kMaxViewports : m_vpLayout == 2 ? 2 : 1;
    }
    EditorCam& ActiveCam() {
        return m_editorCams[m_viewports[m_activeVp].camIdx];
    }
    // Locked look-through resolution: when viewport vp is bound to a
    // live scene camera node, fills view/proj/eye/clips from the node's
    // global pose + lens and returns true (callers fall back to the
    // orbit camera otherwise).
    bool BoundCameraView(int vp,
                         glm::mat4& view,
                         glm::mat4& proj,
                         glm::vec3& eye,
                         float& nearClip,
                         float& farClip) const;
    // The SAME bound-camera framing as the overlay matrices build:
    // pose (eye/forward/up — up already carries the shared degenerate
    // fallback) + lens (fov / TRUE ortho half-height / clips). Single
    // source of truth with BoundCameraView.
    struct BoundCameraPose {
        glm::vec3 eye, fwd, up;
        float fovYDeg = 60.0f;
        float orthoHalfH = 0.0f; // > 0 = orthographic lens
        float nearClip = 0.1f, farClip = 100.0f;
    };
    bool BoundCameraPoseFor(int vp, BoundCameraPose& out) const;
    ViewMode& ActiveViewMode() {
        return m_viewports[m_activeVp].viewMode;
    }
    ViewMode ActiveViewMode() const {
        return m_viewports[m_activeVp].viewMode;
    }
    void SetupDefaultCameras();
    bool GridVisible() const {
        return m_showGrid;
    }
    // ---- lighting view (the GI tri-view: View menu radios) ----
    // The bake workflow's three looks: Unlit (albedo), Fully Lit (With
    // GI) — the baked GI sources (world field + convex volumes +
    // cubemaps) — and Realtime Lit — the analytic look without the bake
    // (direct sun + sky IBL). 0 = Fully, 1 = Realtime; Unlit is the F2
    // view mode (the unlit FS replaces shading wholesale).
    int m_litView = 0;

    // ---- selection (multi) ----
    // m_selection holds every selected node (m_selected = primary: the
    // gizmo/inspector act on it). Box-drag in the viewport adds/replaces.
    // m_selMode switches Mesh/Face/Vertex HIGHLIGHT (selection only, never
    // edits): Face stores (node, triangle), Vertex stores (node, vert).
    std::vector<uint32_t> m_selection;
    struct MultiPivot {
        std::vector<uint32_t> roots;
        tour::Aabb bounds = tour::Aabb::empty();
        uint64_t topology = 0, transforms = 0, geometry = 0;
    } m_multiPivot;
    // Transient Isolate Select visibility; never serialized or undoable.
    IsolateVisibility m_isolateVisibility;
    void RestoreIsolation();
    SelMode m_selMode = SelMode::Mesh;
    uint32_t m_selFaceNode = UINT32_MAX;
    uint32_t m_selFaceTri = UINT32_MAX; // triangle index within the primitive
    uint32_t m_selVertNode = UINT32_MAX;
    uint32_t m_selVertIdx = UINT32_MAX; // vertex index within the primitive
    glm::vec3 m_selFacePos{0.0f};       // world hit point (face mode)
    glm::vec3 m_selVertPos{0.0f};       // world position (vertex mode)
    bool m_showSelRadial = false;       // Q radial popup request (mouse pos cached)
    ImVec2 m_selRadialPos{0.0f, 0.0f};
    bool m_inspectorCycle = true; // Up/Down arrows cycle the node selection
    bool IsSelected(uint32_t node) const;
    void SetSelection(uint32_t node); // single
    void SelectCreatedNode(uint32_t node);
    void AddToSelection(uint32_t node);
    void ToggleSelection(uint32_t node); // ctrl-click add/remove
    void SelectRange(uint32_t node);     // shift-click visible range
    enum class InspectorPage { Empty, World, Node, Asset, Material, ExportSettings };
    InspectorPage ActiveInspectorPage() const;
    void ResetInspectorFocus(InspectorPage next);
    void ClearSelection(InspectorPage next = InspectorPage::Empty);
    OutlinerRows m_outliner;
    void ClearSubSelection(); // clears face/vertex highlight only
    // World pseudo-selection: the Outliner's "World" entry (global render
    // settings) is NOT a hierarchy node — it never enters m_selection /
    // m_selected (which stay UINT32_MAX), so gizmos, picking, drags and
    // commands keep working unchanged. Mutually exclusive with node
    // selection: selecting either clears the other.
    bool m_worldSelected = false;
    void SelectWorldNode();
    // Non-DAG selection (outliner "Non-DAG" section): images (file nodes)
    // and materials live outside the hierarchy, so they never enter
    // m_selection/m_selected either. Mutually exclusive with node and
    // World selection: selecting any one clears the others. Extend
    // NonDagKind + CollectNonDagEntries for future node sets — the
    // section rendering and picking below stay kind-driven.
    enum class NonDagKind : uint8_t { Image = 0, Material = 1, Terrain = 2, ExportSettings = 3 };
    struct NonDagSel {
        bool valid = false;
        NonDagKind kind = NonDagKind::Image;
        uint32_t index = UINT32_MAX; // image (m_images) or material (world) idx
    };
    struct NonDagEntry {
        NonDagKind kind = NonDagKind::Image;
        uint32_t index = UINT32_MAX;
        std::string label;
    };
    NonDagSel m_nonDagSel;
    uint32_t m_imageFocus = UINT32_MAX; // Images-tab highlight row
    bool m_showNonDag = false;          // outliner non-DAG section toggle
    void CollectNonDagEntries(std::vector<NonDagEntry>& out) const;
    void SelectNonDag(NonDagKind kind, uint32_t index); // single
    void ClearNonDagSelection();
    void DrawNonDagSection(); // outliner section (tree + filter rows)
    // First directional (sun) light node, or UINT32_MAX (World panel).
    uint32_t FindSunNode() const;
    void SelectPrevNode(); // inspector Up/Prev (hierarchy order)
    void SelectNextNode(); // inspector Down/Next
    // Sub-object pick (brute force, no accel structures): closest triangle
    // under the cursor + nearest of its 3 verts + world hit position.
    struct SubHit {
        uint32_t node = UINT32_MAX;
        uint32_t tri = UINT32_MAX;
        uint32_t vert = UINT32_MAX;
        glm::vec3 pos{0.0f};
    };
    std::optional<SubHit> PickSubObject(int vpIdx,
                                        float mouseX,
                                        float mouseY,
                                        smvk::Extent2D extent) const;
    void ApplySubSelection(const SubHit& h); // node + face/vert per m_selMode
    // Flat-UV NDC helpers (must match uvflat.vert.hlsli transform).
    // Zoom/pan form shared by the inline UV preview and lightmap export.
    glm::vec2 UvToFlatNdc(glm::vec2 uv, float zoom, glm::vec2 pan) const;
    //  Resolve the selected face/vertex UVs for highlight batches.
    bool SelectedFaceUvs(glm::vec2 outUv[3], ViewMode mode) const;
    bool SelectedVertUv(glm::vec2& outUv, ViewMode mode) const;
    // World-space positions for the 3D face/vertex highlight.
    bool SelectedFaceWorld(glm::vec3 outW[3]) const;
    bool SelectedVertWorld(glm::vec3& outW) const;
    void DrawSelectionRadial(); // Q radial: Mesh/Face/Vertex popup
    // Rubber-band state (window pixels, viewport-local rect in m_vpBox*).
    bool m_vpBoxDragging = false;
    bool m_vpBoxAdditive = false; // Shift = add to current selection
    float m_vpBoxX0 = 0, m_vpBoxY0 = 0, m_vpBoxX1 = 0, m_vpBoxY1 = 0;
    int m_vpBoxVp = 0;      // viewport the box started in
    void FinishBoxSelect(); // apply on release
    std::span<const uint32_t> CollectBoxNodes(const EditorViewport& vp,
                                              glm::vec2 start,
                                              glm::vec2 end) const;
    void ApplyBoxSelect(const EditorViewport& vp, glm::vec2 start, glm::vec2 end, bool additive);
    Presence m_presence;
    ReviewNotes m_notes;
    tour::notes::Reading m_noteReading[kMaxViewports];
    void BindWorldNotes(bool reload = false);
    tcp::Result TcpNotes(const tcp::Action& action);
    bool m_showNotes = false, m_showMarkers = true, m_showPointers = true;
    void DrawWorldNotesPanel();
    void DrawViewportChrome(); // borders + labels + box rect (ImGui)

    // ---- modal operation (editor_modal.cpp + modal_bindings.h) ----
    // One central registry (kModalBindings): every binding lives there
    // exactly once with its scope bits. Dispatch (per frame, from
    // RenderFrame): single pass, exact key+modifier match, file order
    // is priority. Unmapped keys are ignored. Rows are ModalBindingDef
    // (see modal_bindings.h).
    void SetMode(EditorMode m); // no-op when unchanged; hooks + log
    void UpdateModalInput();    // per-frame key dispatch (RenderFrame)
    // Central-registry validator (editor_modal.cpp): reports same-key
    // overlaps; Debug asserts. Runs once (first UpdateModalInput).
    int ValidateModalBindings();
    // Binding handlers (one per table entry; see editor_modal.cpp).
    void ModalModeLayout();
    void ModalModeLighting();
    void ModalViewLit();
    void ModalViewUnlit();
    void ModalViewMatCap();
    // Toggle the live frame-time histogram (View menu only; F12 stays
    // unbound) — the shared profiler state + bottom strip (see
    // ::tour::profiler::SetFrameHistogramEnabled).
    void ModalFrameHistogramToggle();
    void ModalVpLayoutToggle();
    void ModalUiToggle();
    void ModalCommandPalette();
    void ModalUndo();
    void ModalRedo();
    void ModalExportProject(); // Ctrl+Shift+C: opens .tourrecipe configuration
    void ModalSave();          // Ctrl+S: SaveTour (explicit save -> project file)
    void ModalSaveIncremental();
    void ModalDelete();           // Del: DeleteSelection() (skipped while the
                                  // placement graph window owns the keyboard —
                                  // its canvas Del removes graph nodes instead)
    void ModalGroupSelection();   // Ctrl+G: new transform over selected roots
    void ModalEscape();           // Esc: confirm unsaved changes before exit
    void ModalDuplicate();        // Ctrl+D: DuplicateSelection() (same
                                  // placement-graph keyboard guard as Del)
    void ModalIsolateSelect();    // Ctrl+1: Maya-style isolate/toggle/clear
    void ModalToggleVisibility(); // Ctrl+H: hide/unhide the selection
                                  // (all nodes follow the primary's inverse)
    void ModalGizmoTranslate();
    void ModalGizmoRotate();
    void ModalGizmoScale();
    void ModalGizmoCycle();
    void ModalSelRadial();
    void ModalWireframeToggle();
    // Maya P/Shift+P: parent every selected node under the LAST
    // selected (the newest); Shift+P detaches the selection to the
    // cluster root.
    void ModalParentSelection();
    void ModalUnparentSelection();
    void ModalFrameSel();
    void ModalFrameAll();
    void ModalCycleNodePrev();
    void ModalCycleNodeNext();
    void ModalViewUv0();
    void ModalLightGizmosToggle();
    void ModalGiVolumePreviewCycle(); // LIGHTING 'V': off -> wireframe -> solid
    void ModalViewBaked();
    void ModalViewLmUv();
    void ModalUvInsetCycle();
    void ModalSunAzimuthNeg();
    void ModalSunAzimuthPos();
    void ModalSunElevationNeg();
    void ModalSunElevationPos();
    void ModalSunIntensityNeg();
    void ModalSunIntensityPos();
    void ModalViewMeshlets();
    void ModalViewCascades();
    void ModalViewLods();
    void ModalViewVertexColors();
    void ModalViewPom();
    EditorMode m_mode = EditorMode::Layout;
    bool m_selRadialOpen = false; // Q radial owns 1/2/3 while open

    // ---- UI (editor_ui.cpp) ----
    void DrawUI(smvk::Extent2D targetExtent);
    void DrawMenuBar();
    void DrawThemeMenu();
    void SetEditorTheme(size_t index);
    void ApplyEditorColors();
    bool IsLightTheme() const;
    void DrawMenuDialogs();
    void DrawAssetWorkspace();
    void OpenScratchScene();
    bool SetWorkspace(Workspace next);
    bool OpenWorkspaceAsset(const std::string& path);
    Workspace m_workspace = Workspace::Assets;
    void DrawCommandPalette();
    void RunCommandPaletteAction(ui::PaletteAction action);
    const char* CommandUnavailable(ui::PaletteAction action);
    void DrawToolSettings();
    void DrawPanelMenu();
    struct PanelBinding {
        const char* key;
        const char* title;
        bool& open;
        const char* shortcut = nullptr;
    };
    std::array<PanelBinding, 25> WorkspacePanels();
    ui::PanelWindows m_panelWindows;
    void SetPanelSeparate(const PanelBinding& panel, bool separate);
    ImGuiID m_stagePlatformId{};
    ImGuiViewport* StageHost() const;
    ImVec2 OverlayScreenPx(float x, float y) const;
    ImVec2 OverlayPx(const glm::vec4& clip, const ViewportRect& rect) const;
    void SetPanelOpen(const PanelBinding& panel, bool open);
    tcp::Result TcpPanel(const tcp::Action& a);
    void ResetWorkspace();
    std::vector<ui::PaletteAction> m_recentCommands;
    std::string_view m_requestedPanel;
    bool m_showToolSettingsPanel = true;
    bool m_commandPaletteOpen = false;
    bool m_commandPaletteRequest = false;
    char m_commandPaletteFilter[128]{};
    std::string m_commandPaletteLastFilter;
    int m_commandPaletteSelected = 0;
    void DrawIntersectionToolsWindow();
    // The toolbar shares actions with the command palette.
    void DrawToolTabs(ui::Rect bar);
    void DrawOutliner();
    void DrawOutlinerNode(uint32_t node, bool filtering);
    void DrawInspector();
    const char* InspectorNodeType(uint32_t node) const;
    bool SetInspectorFlag(uint32_t node, EditVerb verb, bool enabled);
    bool SetInspectorChannels(uint32_t node, bool emit, uint32_t mask);
    void DrawInspectorChannels(uint32_t node, bool emit, uint32_t mask);
    std::array<std::string, 32> m_lightChannels{};
    void ReadLightChannels();
    void QuickView(ViewMode mode, bool rays = false);
    struct Workshop;
    std::shared_ptr<Workshop> m_workshop;
    Workshop& AuthorTools();
    bool m_showNavigation = false, m_showGallery = false;
    bool m_galleryWorld = false;
    void DrawWorkshop();
    void DrawNavigation();
    void DrawGallery();
    void DrawGalleryStrip();
    void SelectGalleryNode(uint32_t node);
    void QueueGalleryPage();
    void RefreshGallery();
    bool PlaceGalleryAsset(size_t index);
    void ArrangeGallery(tour::WorldPage& page, const std::vector<int>& roots);
    bool BuildNavigation(bool publish);
    void NavSelection(bool block);
    tcp::Result TcpWorkshop(const tcp::Action& a);
    std::array<std::array<char, 49>, 32> m_lightNameDraft{};
    std::string m_lightNameError;
    bool CreateLayeredMaterial(uint32_t mat, const std::string& name, std::string& error);
    void DrawComponentTable(); // scene-wide undoable component data grid
    bool m_showComponentTable = false;
    char m_componentTableFilter[128] = {};
    void DrawWorldPanel(); // Inspector page for the World pseudo-node
    // Material editor page (m_materialFocus travel) + camera section.
    void DrawMaterialFocusPage();
    void DrawCameraSection(); // active viewport's editor camera settings
    void DrawLightmapPanel(); // .sglm atlas inspection (bake output)
    void DrawConsolePanel();
    void DrawInsetTag(); // UV inset label (the legend window is gone)
    void Log(const std::string& s, console::Level severity = console::Level::Info);
    ui::PaletteAction NextSelectionAction() const;

    // ---- commands + tour (editor_commands.cpp) ----
    // Execute a command forward (do/redo) or backward (undo) against the
    // live world. No stack changes. By value: CreateLight records its
    // assigned world id back into the command (redo stability).
    void ExecCmd(EditCmd& c, bool forward);
    // Do: execute + push (truncates redo) + save tour.
    void Do(EditCmd c);
    void CommitNodeName(uint32_t node, const std::string& value);
    // Push an already-executed edit (gizmo/inspector live drags).
    void PushDone(EditCmd c);
    bool Undo();
    bool Redo();
    // Invalidate the interactive DDGI bake for a command's dirty world region:
    // transform edits use the node's bounding sphere (+ move buffer), global/
    // material/light edits fall back to invalidate-all.
    void InvalidateBakeForEdit(const EditCmd& c);
    // Append an ordered scene change to the shared journal (the editor is the
    // session owner; providers hold independent cursors). Maps a command verb
    // to a SceneChangeKind and, for transforms, emits old/new world bounds.
    void RecordSceneChange(const EditCmd& c, bool undo = false);
    // Global environment (sun/sky) edits: an unbounded change, no source id.
    void RecordEnvironmentChange();
    // Collapse the history to the current state: for every collapsible
    // command class (per-node transform/rename/flag/material edits,
    // per-material attr edits, per-light attr edits) keeps ONLY the last
    // occurrence — the state that survives — and drops the superseded
    // earlier duplicates plus the redo tail. Creates and terrain paint
    // stamps are structure/ordered-bake and always kept. The result
    // replays to the identical scene state with a lighter .tour. NOT
    // undoable (structural, like ClearHistory). Returns commands dropped.
    size_t CoalesceHistory();
    void ClearHistory();
    // Save-time coalesced command indices (see SaveTourTo): the saved
    // file keeps only the surviving state per class; the live stack,
    // undo and the autosave are untouched.
    std::vector<size_t> CoalescedSaveIndices() const;
    size_t UndoDepth() const;
    size_t RedoDepth() const;
    std::string UndoLabel() const;
    std::string RedoLabel() const;
    // Inverse of the imported page's retained node map. Newly created editor
    // nodes have no source slot and use symbolic tour references.
    std::vector<uint32_t> m_sourceSlots;
    int WorldToCluster(uint32_t worldNode) const; // -1 when unmapped
    uint32_t PageToWorld(uint32_t clusterNode) const;
    int WorldMatToCluster(uint32_t worldMat) const; // pool idx, -1 none
    int PageMatToWorld(uint32_t poolIdx) const;     // first world slot, -1 none
    // Undo stack (the document; saved to .tour).
    std::vector<EditCmd> m_history;
    size_t m_historyCursor = 0; // next redo index (commands[cursor..] = redo)
    void AppendHistory(EditCmd&& c);
    // True while a tour doc is being replayed (LoadTour/OpenTourFile):
    // ExecCreateLight records live ids into m_tourCreatedNodes then.
    bool m_replayingTour = false;
    // Live ids of history-created lights, in tour CreateLight file order:
    // backing for setLightAttr -ref addressing (TourToCmd) and the
    // save-time creation index (CmdToTour). Rebuilt on every replay.
    std::vector<uint32_t> m_tourCreatedNodes;
    // Same scheme for history-created GI volumes (tour CreateGiVolume
    // file order): setGiVolumeAttr -ref addressing. Rebuilt on every replay
    // alongside m_tourCreatedNodes.
    std::vector<uint32_t> m_tourCreatedGiVolumeNodes;
    // All editor-created generic transforms, addressed by volume components.
    std::vector<uint32_t> m_tourCreatedTransformNodes;
    // Same scheme for history-created cubemap captures (tour
    // CreateCubemap file order): setCubemapAttr -ref addressing.
    // Rebuilt on every replay alongside m_tourCreatedNodes.
    std::vector<uint32_t> m_tourCreatedCubemapNodes;
    // Same scheme for history-created terrain (tour CreateTerrain file
    // order): generic verbs address them via kCreateTerrainRefBase.
    // Rebuilt on every replay alongside m_tourCreatedNodes.
    std::vector<uint32_t> m_tourCreatedTerrainNodes;
    // Same scheme for history-created cameras (tour CreateCamera file
    // order): setCamAttr -ref addressing. Rebuilt on every replay
    // alongside m_tourCreatedNodes.
    std::vector<uint32_t> m_tourCreatedCameraNodes;
    // Same scheme for history-created audio sources (tour
    // CreateAudioSource file order): setAudioAttr/addAudioSound/
    // removeAudioSound -ref addressing. Rebuilt on every replay
    // alongside m_tourCreatedNodes.
    std::vector<uint32_t> m_tourCreatedAudioNodes;
    // Same scheme for history-created audio rooms (tour
    // CreateAudioRoom file order): setAudioRoomAttr -ref addressing.
    // Rebuilt on every replay alongside m_tourCreatedNodes.
    std::vector<uint32_t> m_tourCreatedAudioRoomNodes;
    // Same scheme for history-created exportSettings nodes (tour
    // createNode -at exportSettings file order): setExportAttr -ref
    // addressing. Rebuilt on every replay alongside m_tourCreatedNodes
    // (the singleton semantic keeps it at 0 or 1 entries).
    std::vector<uint32_t> m_tourCreatedExportNodes;
    // Reference binding issues from the last scene load
    // (ApplySceneReferences collects them: unresolved sources, tour
    // parse failures, skipped commands inside a referenced .tour,
    // cycles). The Reference editor lists them; a partially-broken
    // reference never aborts the load.
    std::vector<std::string> m_refIssues;
    // Tour commands whose targets did not resolve at the last replay
    // (e.g. edits on a reference whose source changed/failed): they
    // stay OUT of the live history (nothing to execute against), but
    // SaveTour re-emits them VERBATIM — a reference round-trip must
    // never erase edits; they come alive when their nodes resolve
    // again. Rebuilt by every ReplayTourDoc.
    std::vector<tour::Command> m_orphanTourCmds;
    // World ids of DISABLED reference placeholders (subtree hidden from
    // the outliner; the nodes stay in the scene — stable ids). Rebuilt
    // by RebuildDisabledRefHides on every load and reference toggle.
    std::unordered_set<uint32_t> m_disabledRefRoots;
    void RebuildDisabledRefHides();
    // Canonical RESOLVED source per top-level reference (bind-time,
    // parallel to m_references): the model path the tour's raw source
    // string actually bound to (custom solvers/symlinks/decisions
    // visible). Empty = the source did not resolve. Rebuilt on every
    // load alongside the placeholders.
    std::vector<std::string> m_refResolved;
    // Outliner helpers: disabled reference trees are not shown/read —
    // the placeholder row stays as the re-enable anchor.
    bool InDisabledRefSubtree(uint32_t node) const;
    // ---- created terrain groups (live editor state) ----
    // One entry per created terrain group, keyed by the GROUP world id.
    // The global grid is authoritative: painting edits it, tile meshes
    // rebuild from it, and the placement Terrain domain samples it (the
    // preview scatters over the PAINTED surface, not the analytic one).
    struct TerrainGroup {
        tour::TerrainGroupData data;
        std::vector<uint32_t> tileNodes; // world ids, [tz * tilesX + tx]
        // True while tombstoned by a Delete command: the tour's
        // live-state CreateTerrain emission skips the group (deleted
        // content drops out of the file, like detached created lights).
        bool deleted = false;
    };
    std::unordered_map<uint32_t, TerrainGroup> m_terrainGroups;
    // GROUP world id of a group-or-tile node (UINT32_MAX when none).
    uint32_t TerrainGroupOf(uint32_t node) const;
    // Rebuilds the touched tiles' meshes from the group grid (destroy old
    // handle + upload new; world mesh indices stay stable so drawItems
    // need no churn). Returns false when a tile upload fails.
    bool RebuildTerrainTiles(uint32_t groupNode,
                             uint32_t x0,
                             uint32_t x1,
                             uint32_t z0,
                             uint32_t z1);
    // TerrainPaint execution (ExecCmd cases): stamp + tile rebuild.
    // Forward captures the before-patch on first execution (redos reuse).
    void ExecTerrainPaint(EditCmd& c, bool forward);
    brush::GroupStroke m_groupStroke;
    // Creation-order index of a live created light (-1 when the node is
    // not a history create): the -ref value CmdToTour emits.
    int CreatedLightIndex(uint32_t worldNode) const;
    // Creation-order index of a live created GI volume, same contract.
    int CreatedGiVolumeIndex(uint32_t worldNode) const;
    int CreatedTransformIndex(uint32_t worldNode) const;
    // Creation-order index of a live created cubemap capture, same
    // contract.
    int CreatedCubemapIndex(uint32_t worldNode) const;
    // Creation-order index of a live created terrain, same contract.
    int CreatedTerrainIndex(uint32_t worldNode) const;
    // Creation-order index of a live created camera, same contract.
    int CreatedCameraIndex(uint32_t worldNode) const;
    // Creation-order index of a live created audio source, same
    // contract (alive + emitting creates only — the family -ref space
    // setAudioAttr/addAudioSound/removeAudioSound address).
    int CreatedAudioSourceIndex(uint32_t worldNode) const;
    // Creation-order index of a live created exportSettings node, same
    // contract (the singleton semantic keeps it at 0 or -1).
    int CreatedExportIndex(uint32_t worldNode) const;
    // True when this history create's CmdToTour emission survives (it
    // lands in the FILE's create set): alive per family AND its recorded
    // parent slot resolves in the file (see ParentResolvesInTour). The
    // family -ref index helpers above skip non-emitting creates so the
    // save-time -ref spaces stay identical to the file's create sets —
    // the mismatch emitted dangling "setCubemapAttr -ref k" lines that
    // failed cooks ("tour: setCubemapAttr ref out of range: 0": the
    // create was dropped for an unmappable parent while its attrs and
    // renames still emitted against the missing create).
    static bool CreateCmdEmitsInTour(const EditorApp& app, const EditCmd& h);
    // A create's parent slot resolves IN THE FILE when it addresses a
    // cluster-backed node (numeric -p; the bind builds it), the world
    // root (-p 0), or an editor-created node whose OWN create emits
    // (symbolic -p "name/path"/uuid, resolvable at replay because the
    // parent's create lands earlier in file order) — recursively: a
    // deleted/tombstoned ancestor drops its whole subtree of creates.
    // Terrain tiles emit with their group's createTerrain. Recursion
    // terminates: each step walks to a strictly earlier create.
    static bool ParentResolvesInTour(const EditorApp& app, uint32_t parentSlot);
    // The parent slot a create EMITS (the LIVE parent — reparents ride
    // the create line itself, so the tour always carries the current
    // parenting and Parent verbs on created children are redundant).
    // -1 (detached) reads as the world root (0).
    static uint32_t CreateEmitParent(const EditorApp& app, const EditCmd& h);
    // Tour-stable default parent for new lights: the primary cluster's
    // root (WorldToCluster maps it to cluster id 0), else world root.
    uint32_t DefaultCreateParent() const;
    // Unique "Point_N"/"Spot_N" name over the live world lights.
    std::string UniqueLightName(bool spot) const;
    // Unique "GIVolume_N" name over the live world GI volume nodes.
    std::string UniqueGiVolumeName() const;
    // Unique "Cube_N" name over the live world cubemap captures.
    struct ProbeNameIndex {
        size_t scanned{};
        uint32_t next{1};
        std::unordered_set<uint32_t> reserved;
    } m_probeNames;
    std::string UniqueCubemapName();
    bool ProbeToolsVisible() const {
        return m_mode == EditorMode::Lighting || m_tool == Tool::Probe || m_showGiVizWindow;
    }
    // Unique "Camera_N" name over the live world cameras.
    std::string UniqueCameraName() const;
    // Unique "Locator_N" name over the live world node names.
    std::string UniqueLocatorName() const;
    // Unique "Terrain_N" name over the live world terrains.
    std::string UniqueTerrainName() const;
    // Unique copy name for duplicates (Edit > Duplicate / Ctrl+D):
    // keeps the original's prefix ("HeroCam_1" -> "HeroCam_2"; a bare
    // name gains the "_1" suffix) and finds the first free index —
    // Maya-style, so duplicates stay visually grouped in the outliner.
    std::string UniqueCopyName(const std::string& base) const;
    // Live command helpers (editor_commands.cpp).
    void ReadLocalTRS(uint32_t node, glm::vec3& t, glm::vec3& rDeg, glm::vec3& s) const;
    void WriteLocalTRS(uint32_t node,
                       const glm::vec3& t,
                       const glm::vec3& rDeg,
                       const glm::vec3& s);
    // ---- scene image definitions (Maya file nodes, editor-only) ----
    // Images live OUTSIDE the DAG, like materials: pure editor state
    // (a path + sampling settings), never hierarchy nodes. A material
    // that uses one mints the cluster texture resource (with its pool
    // handle) at use time. Persistence rides the tour's editorSettings
    // (never cooked) like the placement graphs; the Images inspector
    // tab authors them (Create > Image... browses + adds).
    struct ImageDef {
        uint64_t id = 0;
        std::string name;   // display name (defaults to the path stem)
        std::string path;   // source image (filesystem path)
        int wrap = 0;       // tiling: 0 repeat, 1 clamp-edge, 2 mirrored
        int colorspace = 0; // 0 sRGB, 1 linear
        int filter = 0;     // 0 linear, 1 nearest
    };
    std::vector<ImageDef> m_images;
    uint64_t m_nextImageId = 1;
    void AddImageDef(const std::string& path); // Create > Image... (browse)
    void RemoveImageDefAt(size_t idx);         // Images tab rows
    void DrawImagesTab();                      // Inspector "Images" tab
    void SaveImagesToDoc(tour::Doc& doc) const;
    void LoadImagesFromDoc(const tour::Doc& doc);
    // Created-light execution (ExecCmd cases): append/remove the world
    // node + pool definition. ExecCreateLight records the assigned id
    // back into the command (c.node).
    void ExecCreateLight(EditCmd& c);
    void ExecUncreateLight(EditCmd& c);
    // Create-undo retirement (Epoch 6b, shared by every ExecUncreate*
    // path): unlink + retire the created node's SLOT — the generation
    // bumps, every OTHER node id stays put, and the freed slot re-enters
    // circulation (a redo re-creates at the same slot id). Replaces the
    // old tail-pop/tombstone split: retirement works anywhere in the
    // graph, so mid-graph uncreates no longer leave hidden zombie
    // nodes. Also scrubs the World draw caches (flags/drawItems — the
    // arrays no longer shrink past the node) and the selection. The
    // caller owns the per-kind POOL cleanup (definition destroy +
    // location pop) before calling.
    void RetireCreatedNode(uint32_t n);
    // CreateTransform execution (ExecCmd cases): append/remove a plain
    // transform node. ExecCreateTransform records the assigned id back
    // into the command (c.node).
    void ExecCreateTransform(EditCmd& c);
    void ExecUncreateTransform(EditCmd& c);
    // Delete execution (ExecCmd cases): remove/restore a node from the
    // live scene. Links (the mesh/material/light tables) and
    // draw entries drop; the node id joins/leaves m_deletedNodes; ids
    // stay stable and pool resources are never reclaimed. Captured
    // state (light index, table rows, draw entries at their positions)
    // rides c.number / c.delNodeMaps / c.delDrawItems for the exact
    // undo. Terrain groups cascade over their tiles.
    void ExecDelete(EditCmd& c);
    void ExecUndelete(EditCmd& c);
    // Delete key / Edit menu: delete every selected deletable node
    // (any scene node except the root, reference placeholders and the
    // World pseudo-node; terrain tiles resolve to their group), logging
    // refusals.
    void DeleteSelection();
    // Edit > Duplicate / Ctrl+D: re-emit a Create for every selected
    // duplicable node from its LIVE state (lens/params/transform), under
    // the same parent, with a unique copy name. WorldPage-backed mesh
    // nodes, terrain groups/tiles and reference placeholders own no
    // create verb — skipped with a log line. The new nodes become the
    // selection (multi-duplicates select the batch).
    void DuplicateSelection();
    void ReadSharedMatAttr(uint32_t matWorld, const std::string& attr, glm::vec4& v4, double& num);
    void WriteSharedMatAttr(uint32_t matWorld,
                            const std::string& attr,
                            const glm::vec4& v4,
                            double num);
    // Inspector drag coalescing (one command per drag, not per tick).
    struct PendingCmd {
        bool active = false;
        EditCmd cmd{};
    };
    PendingCmd m_pending;
    void FinalizePending(); // complete m_pending from live state + push
    bool TrackDrag(EditVerb verb,
                   uint32_t node,
                   const glm::mat4& beforeMat,
                   bool activated); // editor_ui.cpp (the caller passes the widget's
                                    // aggregated IsItemActivated - a multi-item
                                    // widget cannot leave it on the last item)
    void FinishDrag();              // PushDone(m_pending.cmd) + clear
    // Tour persistence (the stack IS the document).
    std::string TourPath() const;   // default <stem>.tour next to the source
    std::string TourTarget() const; // live save target (save-as aware)
    bool SaveTour();                // -> current target
    bool BuildTourDoc(tour::Doc& doc, const SceneTerrain* terrainCopy = nullptr);
    bool SaveTourTo(const std::string& path,
                    bool becomeTarget = true,
                    bool allowExternal = false,
                    tour::HeightEncoding heights = tour::HeightEncoding::Individual,
                    const SceneTerrain* terrainCopy = nullptr);
    // allowExternal: internal temp
    // snapshots (cook/reload) may land outside the project; user
    // saves into a foreign dir are refused (scenes live in-project)
    // becomeTarget = false: snapshot write only (cook temp tour) — the
    // live target, dirty star and autosave slot stay untouched, so the
    // editor keeps pointing at the real scene after the cook.
    bool SaveTourIncremental(); // Maya-style <stem>.NNNN.tour, becomes target
    bool LoadTour();            // replay file into the stack (undoable)
    // Per-edit autosave: the working state lands in
    // %APPDATA%/tourmalineEditor/autosave/<path-key>/<stem>.tour — the project's
    // .tour is only written by explicit saves (save/save-as/incremental)
    // and scene close. Recovery from an autosave is NEVER silent: a
    // newer (or orphan) autosave arms the recovery dialog instead
    // (CheckAutosaveOffer, drawn by DrawRecoverDialog).
    std::string AutosavePath() const;
    bool AutosaveTour();
    bool AutosaveHistory();
    void ClearAutosave(); // drop the autosave (after an explicit save)
    void ProcessAutosaveRecovery();
    void CheckAutosaveOffer();
    void DrawRecoverDialog(); // "recover the autosave?" modal
    bool m_recoverRequested = false;
    bool m_recoverArmed = false;   // modal open (armed by the offer check)
    std::string m_recoverAutosave; // autosave offered for recovery
    std::string m_recoverTour;     // tour file it would replace
    std::string m_recoverStamp;    // autosave timestamp (display)
    // Rebuild the world from one parsed definition. Only an ordinary open
    // checks for a newer recovery file. Private snapshots never prompt.
    enum class TourOpen { Document, Snapshot, Recovery };
    bool OpenTourFile(const std::string& path, TourOpen intent = TourOpen::Document);
    // Close the current scene (reset to empty state), saving prefs.
    void CloseScene();
    // Editor preferences: Documents/tourmalineEditor/editor.prefs
    // (resolved in Initialize). Auto-saved on Shutdown and CloseScene.
    void LoadPrefs();
    void SavePrefs();
    // Resolve a tour's source path: as-is, relative to the tour file's
    // dir, else relative to the content root. Empty when unresolvable.
    std::string ResolveTourSource(const std::string& tourPath, const std::string& source) const;
    // Shared replay tail (LoadTour + OpenTourFile): fingerprint check vs
    // sourcePath, cook-block adopt, history rebuild, overrides/env/refs.
    bool ReplayTourDoc(tour::Doc& doc, const std::string& sourcePath);
    // Create menu: point/spot light at the active camera target.
    void DraftCreateLight(bool spot);
    // Create menu: procedural terrain mesh. Draft params come from the
    // Create-terrain dialog (origin/size/res/height/freq/seed/tiles +
    // material); the mesh is fully procedural, so creation is exactly
    // replayable.
    struct TerrainDraft {
        std::string name = "Terrain";
        glm::vec3 origin{0.0f}; // node translation (= group corner)
        float size = 64.0f;
        uint32_t res = 64; // GLOBAL grid samples per side
        float height = 8.0f;
        float freq = 0.02f;
        uint64_t seed = 1;
        uint32_t tilesX = 1;
        uint32_t tilesZ = 1;
        uint32_t material = UINT32_MAX; // world mat idx (resolved at draft)
        uint32_t parent = UINT32_MAX;   // world node (resolved at draft)
    };
    void DraftCreateTerrain(const TerrainDraft& d);
    // Created-terrain execution (ExecCmd cases): append/remove the group
    // node + tile mesh nodes + draw state. ExecCreateTerrain records the
    // assigned group id back into the command (c.node).
    void ExecCreateTerrain(EditCmd& c);
    void ExecUncreateTerrain(EditCmd& c);
    // Editor fallback material ("editor://default"): created on scene
    // load when missing, always in the pool so Create Terrain and the
    // material editor have something valid to bind. World material index.
    uint32_t EnsureDefaultMaterial();
    uint32_t m_defaultMatWorld = UINT32_MAX;
    // Create-terrain dialog state (File > Create > Terrain).
    bool m_showTerrainDialog = false;
    char m_terrainNameBuf[128] = "";
    // Export/cook tools (File > Export .pak... picks the destination in
    // the native save dialog; View > Cook & bake window hosts the tools).
    char m_cookOutPakBuf[512] = "";
    // Set by PollCookProcess when the async cook completes; the cook
    // panel shows the result line until the next cook starts.
    bool m_cookJustFinished = false;
    bool m_cookLastOk = false;
    float m_terrainOrigin[3] = {0.0f, 0.0f, 0.0f};
    float m_terrainSize = 64.0f;
    int m_terrainRes = 64;
    float m_terrainHeight = 8.0f;
    float m_terrainFreq = 0.02f;
    int m_terrainSeed = 1;
    int m_terrainTilesX = 1;
    int m_terrainTilesZ = 1;
    uint32_t m_terrainMat = UINT32_MAX; // world material index
    void DrawCreateTerrainDialog();
    // File > Export Project: edit and validate the canonical .tourrecipe,
    // then invoke the multi-pak project pipeline (not the single-pak cook).
    void OpenProjectExportWindow();
    void DrawProjectExportWindow();
    bool LoadProjectExportRecipe(const std::string& filename);
    bool SaveProjectExportRecipe(std::string& path);
    void StartProjectRecipeBuild(const std::string& recipePath, const std::string& recipeText);
    bool m_showProjectExportWindow = false;
    // Dedicated File > Import window (not the Assets grid).
    bool m_showImportWindow = false;
    char m_importSourceBuf[1024]{};
    bool m_importOpenAfter = false;
    bool m_showGpuMemory = false;
    tcp::MemoryInfo m_memorySample{};
    double m_nextMemorySample = 0;
    tcp::MemoryInfo ReadGpuMemory(bool uploadsOnly = false);
    void DrawGpuMemoryPanel();
    struct LevelPanel;
    std::shared_ptr<LevelPanel> m_levelPanel;
    bool m_showLevelPages = false;
    bool HasLevelPages() const;
    void DrawLevelPagesPanel();
    tcp::Result TcpLevelPages(const tcp::Action&);
    void DrawImportWindow();
    std::string m_projectExportRecipeName = "game.tourrecipe";
    char m_projectExportRecipeNameBuf[256] = "game.tourrecipe";
    std::array<char, 65536> m_projectExportRecipeText{};
    std::vector<std::string> m_projectExportRecipes;
    std::string m_projectExportStatus;
    bool m_projectExportDirty = false;
    bool m_projectExportVisualMode = true;
    int m_projectExportSelectedPak = 0;
    // Set true at every recipe-text mutation (Load/apply/Text-tab edits);
    // DrawProjectExportWindow re-parses once per set and caches the parsed
    // form for the Configure tab (the per-frame re-parse was waste).
    bool m_projectExportPreviewDirty = true;
    char m_projectExportNewIncludeBuf[512]{};
    char m_projectExportNewDependsBuf[128]{};
    char m_projectExportNewPakBuf[128]{};
    // Floating cook/bake tools window (View menu). NOT in the bottom
    // dock: the export knobs live on the scene's exportSettings node,
    // this window only hosts the tools + progress.
    void DrawCookWindow();
    void DrawCookPanel();
    void DrawStatusBar(ui::Rect bar); // Maya-like bottom strip (task progress)
    // ---- heightfield painting ----
    // When on, LMB in a 3D viewport paints the SELECTED terrain group
    // (group or any tile selects it) instead of picking. One stamp per
    // click; drag stamps at radius-spaced intervals.
    enum class Tool { Select, Transpose, Sculpt, Scatter, Channels, Volume, Probe };
    Tool m_tool = Tool::Select;
    Tool m_lastBrush = Tool::Sculpt;
    bool BrushActive() const {
        return m_tool == Tool::Sculpt || m_tool == Tool::Scatter || m_tool == Tool::Channels;
    }
    void ActivateTool(Tool tool);
    void ToggleBrush();
    void BrushShortcuts();
    bool m_brushTap = false;
    BrushPointerInput m_sizingPointer{};
    void ChooseTransform(GizmoMode mode);
    void ChooseGizmoSpace(GizmoSpace space);
    void ChooseGizmoPivot(GizmoPivot pivot);
    bool LocalGizmoAxes() const {
        return m_gizmoMode == GizmoMode::Scale || m_gizmoSpace == GizmoSpace::Local;
    }
    void DrawBrushSettings();
    void DrawTerrainHelpers(ImDrawList* dl);
    bool BrushOnLandscape() const;
    float BrushRadius(float radiusScale) const;
    float LandscapeRadius(float requested) const;
    bool BrushHit(int vp, float x, float y, glm::vec3& point) const;
    bool FocusTerrain(int vp, float x, float y, float nearest);
    struct BrushContact {
        glm::vec3 hit;
        float strength, radius;
        bool eraser;
        bool smooth{};
        bool reverse{};
    };
    using SurfaceInteraction = tour::brush::StrokeInteraction<EditorApp, BrushContact>;
    using SurfaceTargets = tour::brush::Interactions<SurfaceInteraction>;
    static const SurfaceTargets& BrushTargets();
    const SurfaceInteraction* m_interaction = nullptr;
    uint32_t m_strokeGroup = UINT32_MAX;
    brush::Stroke m_sculptStroke{}, m_scatterStroke{};
    brush::Gesture<BrushContact> m_gesture;
    float m_gestureRadius = 1.f;
    void BeginBrush(Tool tool, uint32_t group);
    void SampleBrush(const BrushContact& contact);
    void BrushGap();
    void ReleaseBrush();
    void EndBrush(tour::brush::StrokeEnd reason);
    void CancelGesture();
    RadiusDrag m_viewRadiusDrag, m_mapRadiusDrag;
    float m_mapRadiusStartY{};
    bool m_brushPressed = false;
    int m_dragVp = -1;
    int m_paintOp = 0; // 0 raise, 1 lower, 2 flatten, 3 smooth, 4 rake
    bool m_showSculptSamples = true;
    bool m_showSculptChanges = true;
    bool m_fitSculptGrid = true;
    float m_paintRadius = 8.0f;
    float m_paintStrength = 0.5f;
    float m_paintStrokeSpacing = 0.5f; // radius fraction between stamps
    PenSettings m_sculptPen, m_scatterPen;
    bool m_eraseScatter = false;
    float m_scatterBrushRadius = 10.0f;
    float m_scatterBrushStrength = 0.8f;
    float m_scatterBrushSpacing = 0.25f;
    glm::vec2 m_brushDirection{}; // last emitted sculpt or scatter segment, for the tip guide
    glm::vec2 m_scatterPaintLast{-1e9f, -1e9f};
    bool PaintScatterAt(const glm::vec3& hit,
                        float strengthScale = 1.0f,
                        float radiusScale = 1.0f,
                        bool penEraser = false);
    void StampScatterHit(const glm::vec3& hit, float strengthScale, float radiusScale, bool eraser);

    void EnsureScatterMaskGraph();
    brush::PresetMenu m_terrainPresets{"Custom Terrain", {}};
    brush::PresetMenu m_scatterPresets{"Custom Scatter", {}};
    bool ApplyBrushPreset(const brush::Preset& preset);
    // Shared .brushpreset asset picker for sculpting and PlacementGraph.
    void DrawBrushPresetControls(bool scatter);
    glm::vec2 m_paintLast{-1e9f, -1e9f}; // world XZ of last drag stamp
    bool m_brushTimers = false;
    tour::brush::Tip m_terrainTip, m_scatterTip;
    void StampTerrainHit(uint32_t group,
                         glm::vec2 hit,
                         glm::vec2& last,
                         float strengthScale,
                         float radiusScale,
                         bool penEraser,
                         float sceneHeight = 0.f,
                         bool smooth = false);
    // ---- material editor (right-dock tab) ----
    // Lists materials + their textures; textures can be added as file
    // path refs (KTX2 loaded into the cluster texture pool, path kept
    // as the URI) and assigned to material slots. Layer slots ride the
    // existing "layers" shared attr.
    uint32_t m_matEditorSel = UINT32_MAX; // world material index
    // The AUTO-FOLLOW tracker: the selection's material the tab last
    // followed (UINT32_MAX = none/none-seen). The follow fires only on
    // a CHANGE — a manual combo pick between selections sticks.
    uint32_t m_matEditorSelFromSel = UINT32_MAX;
    // THE SHARED MATERIAL BODY (one surface, three hosts): slots (the
    // registry picker + thumbnails) + the scalar look (base/metal/rough/
    // emissive, the shared-drag command path) + the attribute flags +
    // alpha + the vertex-color layers + the diffuse/ball previews +
    // the layer travel. The hosts own only their headers:
    //   - the node page's block: the assignment combo + the travel
    //   - the Inspector's focus page: the breadcrumb + trail
    //   - the right column's Material tab: the picker (auto-follow)
    void DrawMaterialBody(uint32_t mat);
    char m_matTexPathBuf[512] = "";
    void DrawMaterialEditor();
    // Loads a KTX2 file into the primary cluster's texture pool with
    // the file path as its URI (+ stashes source bytes for cook).
    // Returns the RHI pool index, or -1 on failure (reason logged).
    int AddTextureFromFile(const std::string& path);
    // Light property channels ("color","intensity","range","inner",
    // "outer","position","rotation","static","shadow","name") — the
    // inspector's before-state + live-write path for SetLightAttr
    // (degrees for cones/rotation). False when the node has no light.
    bool ReadNodeLightAttr(uint32_t node,
                           const std::string& attr,
                           glm::vec4& v4,
                           double& num,
                           bool& flag,
                           std::string& text) const;
    bool WriteNodeLightAttr(uint32_t node,
                            const std::string& attr,
                            const glm::vec4& v4,
                            double num,
                            bool flag,
                            const std::string& text);
    // Convex-volume property channels ("priority","spacing","inside",
    // "outside","position","rotation","size","name") — the inspector's
    // before-state + live-write path for SetGiVolumeAttr (degrees for
    // rotation, meters for triples). False when the node has no GI volume.
    bool ReadNodeGiVolumeAttr(uint32_t node,
                              const std::string& attr,
                              glm::vec4& v4,
                              double& num,
                              std::string& text) const;
    bool WriteNodeGiVolumeAttr(uint32_t node,
                               const std::string& attr,
                               const glm::vec4& v4,
                               double num,
                               const std::string& text);
    // Cubemap-capture property channels ("position","radius","name") —
    // the inspector's before-state + live-write path for
    // SetCubemapAttr. False when the node has no capture def.
    bool ReadNodeCubemapAttr(uint32_t node,
                             const std::string& attr,
                             glm::vec4& v4,
                             double& num,
                             std::string& text) const;
    bool WriteNodeCubemapAttr(uint32_t node,
                              const std::string& attr,
                              const glm::vec4& v4,
                              double num,
                              const std::string& text);
    // World-space authoring box of a GI volume node: center = global
    // translate, half extents = 0.5 * global basis lengths, axes = the
    // NORMALIZED basis (the node's world rotation — OBB; the bake
    // rotates the six box planes with it). False when the node has
    // no GI volume. GiVolumeBox (mn/mx) = the OBB's AABB.
    bool GiVolumeOBB(uint32_t node, glm::vec3& center, glm::mat3& axes, glm::vec3& half) const;
    bool GiVolumeBox(uint32_t node, glm::vec3& mn, glm::vec3& mx) const;
    // The OBB's 8 world-space corners (drawing: the gizmo wires show
    // the rotation). False when the node has no GI volume.
    bool GiVolumeBoxCorners(uint32_t node, glm::vec3 outCorners[8]) const;
    // Inspector "GI volume" section for GI volume nodes (priority /
    // spacing / fades via undoable SetGiVolumeAttr; shape via the transform).
    void DrawGiVolumeSection(uint32_t node);
    void DrawTriggerVolumeSection(uint32_t node);
    void DrawPhysicsBodySection(uint32_t node);
    bool ReadNodePhysicsBodyAttr(uint32_t node,
                                 const std::string& attr,
                                 double& number,
                                 bool& flag) const;
    bool WriteNodePhysicsBodyAttr(uint32_t node, const std::string& attr, double number, bool flag);
    bool ReadNodeTriggerVolumeAttr(uint32_t node,
                                   const std::string& attr,
                                   double& num,
                                   bool& flag,
                                   std::string& text) const;
    bool WriteNodeTriggerVolumeAttr(uint32_t node,
                                    const std::string& attr,
                                    double num,
                                    bool flag,
                                    const std::string& text);
    // The inspector's "Optimize grid layout" button (GI volume section):
    // runs ChooseGiVolumeGridLayout against the bake-parity geometry
    // (tour snapshot -> offline cluster replay -> the trace scene, the
    // GiBaker path) on the fibers lane, then commits the chosen layout
    // as ONE undoable "optlayout" edit (spacing + phase) so rebakes are
    // deterministic and the J lattice preview shows the real grid.
    void RunGiLayoutOptimizer(uint32_t node);
    bool m_giLayoutRunning = false;
    struct GiLayoutLast {
        uint32_t node = UINT32_MAX; // the node the run addressed
        bool valid = false;
        tour::GiGridLayoutResult result{};
    };
    GiLayoutLast m_giLayoutLast; // the section's diagnostics display
    // Inspector "Cubemap capture" section for capture nodes (radius
    // via undoable SetCubemapAttr; position via the transform).
    void DrawCubemapSection(uint32_t node);
    // Camera property channels ("projection","fovY","orthoHalfH",
    // "near","far","name","position","rotation") — the inspector's
    // before-state + live-write path for SetCamAttr (degrees for
    // rotation). False when the node has no camera.
    bool ReadNodeCameraAttr(uint32_t node,
                            const std::string& attr,
                            glm::vec4& v4,
                            double& num,
                            std::string& text) const;
    bool WriteNodeCameraAttr(uint32_t node,
                             const std::string& attr,
                             const glm::vec4& v4,
                             double num,
                             const std::string& text);
    // Export-settings property channels — the ::tour::SceneExportSettings
    // field names (see EditCmd::exportAttr) — the inspector's
    // before-state + live-write path for SetExportAttr. False when the
    // profile key is not valid.
    bool ReadNodeExportAttr(uint32_t node,
                            const std::string& attr,
                            double& num,
                            bool& flag,
                            std::string& text) const;
    bool WriteNodeExportAttr(uint32_t node,
                             const std::string& attr,
                             double num,
                             bool flag,
                             const std::string& text);
    // Undoable one-field exportSettings edit (reads the before-state,
    // then Do()s a SetExportAttr): the inspector + programmatic toggles
    // (CookCubemapsNow) go through here.
    void PushExportAttr(uint32_t node,
                        const std::string& attr,
                        double num,
                        bool flag,
                        const std::string& text);
    // The active non-spatial profile, or UINT32_MAX before it is seeded.
    ::tour::ExportRow* ExportProfile(uint32_t key) const;
    uint32_t FindExportSettingsNode() const;
    // The live export settings (the node's payload; the DEFAULTS when
    // the scene carries none — transient: EnsureExportSettingsNode
    // auto-seeds on every scene open). Every bake knob consumer reads
    // this, never session state.
    const ::tour::SceneExportSettings& ExportCfg() const;
    // The AUTO-SEED (WorldSettings scaffold): every open scene carries
    // at least one profile. Plain Do() (joins history, so
    // the save emits it like any create; undo removes it — the next
    // scene open re-seeds). No-op when one exists.
    void EnsureExportSettingsNode();
    // Inspector "Export settings" section for the exportSettings node
    // (every field via undoable SetExportAttr).
    void DrawExportSettingsSection(uint32_t node);
    // Export profiles use a tagged table ordinal on history commands.
    // They never allocate a transform or enter the spatial selection.
    void DraftCreateExportSettings();
    void ExecCreateExportSettings(EditCmd& c);
    void ExecUncreateExportSettings(EditCmd& c);
    // Inspector "Camera" section for camera nodes (lens via undoable
    // SetCamAttr; pose via the transform + look-through).
    void DrawCamSection(uint32_t node);
    // Created-camera execution (ExecCmd cases): append/remove the world
    // node + cameras-pool definition. ExecCreateCamera records the
    // assigned id back into the command (c.node).
    void ExecCreateCamera(EditCmd& c);
    void ExecUncreateCamera(EditCmd& c);
    // Create menu: camera at the active camera target (perspective,
    // 50 deg, 0.1/1000 m).
    void DraftCreateCamera();
    // AudioSource property channels ("volume","spatial","playOnLoad",
    // "minDistance","maxDistance","name","position") — the inspector's
    // before-state + live-write path for SetAudioAttr. The payload is
    // INLINE in the scene.tables.audioSources row (the ::tour::EnvVolumeRow
    // pattern — NO pool indirection, unlike the camera lens); "name"
    // renames the NODE (the payload carries none), "position" rebuilds
    // the local TRS translate. False when the node is not an audio
    // source / the attr is unknown.
    bool SetAudioSourceFlag(uint32_t node, const char* attr, bool value);
    bool ReadNodeAudioSourceAttr(uint32_t node,
                                 const std::string& attr,
                                 glm::vec4& v4,
                                 double& num,
                                 bool& flag,
                                 std::string& text) const;
    bool WriteNodeAudioSourceAttr(uint32_t node,
                                  const std::string& attr,
                                  const glm::vec4& v4,
                                  double num,
                                  bool flag,
                                  const std::string& text);
    // Sound-slot live writes (the AddAudioSound/RemoveAudioSound
    // workhorses): UPSERT by slot NAME (a re-add replaces — the tour
    // addAudioSound contract), erase by slot NAME. RemoveNodeAudioSound
    // fills removedOut with the erased slot's captured value (the
    // undo path re-adds it EXACTLY) and returns false when no such
    // slot existed.
    void AddNodeAudioSound(uint32_t node,
                           const std::string& slotName,
                           const std::string& assetPath,
                           float gain,
                           bool loop);
    bool RemoveNodeAudioSound(uint32_t node,
                              const std::string& slotName,
                              ::tour::AudioSoundRef& removedOut);
    // Next free "AudioSource_N" over live node names (1-based) — the
    // UniqueCameraName pattern.
    std::string UniqueAudioSourceName() const;
    // Audio-room attr channels (the givolume-attr shape: name + the
    // position/rotation/size TRS channels; plus the scalar/bool room
    // fields). False when the node carries no AudioRoomRow / the attr
    // is unknown.
    bool ReadNodeAudioRoomAttr(uint32_t node,
                               const std::string& attr,
                               glm::vec4& v4,
                               double& num,
                               bool& flag,
                               std::string& text) const;
    bool WriteNodeAudioRoomAttr(uint32_t node,
                                const std::string& attr,
                                const glm::vec4& v4,
                                double num,
                                bool flag,
                                const std::string& text);
    // Next free "AudioRoom"/"AudioRoom2"/... over live node names (the
    // audio-source pattern).
    std::string UniqueAudioRoomName() const;
    // The created-audio-room creation index (the -ref space the save
    // emits): alive + emitting creates only, -1 when not a created
    // room.
    int CreatedAudioRoomIndex(uint32_t worldNode) const;
    // Inspector "Audio room" section: the Enable/Disable association
    // buttons + the room's property knobs (any transform node can
    // carry a room — the section renders the enable button when the
    // node has no row yet).
    void DrawAudioRoomSection(uint32_t node);
    // Created-audio-room execution (ExecCmd cases): append/remove the
    // world node (translate + FULL-extent scale — the givolume
    // placement convention) + the node-local SceneAudioRoom row.
    // ExecCreateAudioRoom records the assigned id back into the
    // command, copies roomDupFrom's live payload when set
    // (DuplicateSelection), and registers the node into
    // m_tourCreatedAudioRoomNodes while a tour replays.
    void ExecCreateAudioRoom(EditCmd& c);
    void ExecUncreateAudioRoom(EditCmd& c);
    // Create menu: audio room box at the active camera target
    // (8x4x8 m box, the DEFAULT SceneAudioRoom payload — properties
    // edit in the inspector; the shape rides the transform gizmo).
    void DraftCreateAudioRoom();
    // Inspector "Audio source" section for audio-source nodes (payload
    // knobs + the sound-slot list via undoable SetAudioAttr/
    // AddAudioSound/RemoveAudioSound; pose via the transform gizmo).
    void DrawAudioSection(uint32_t node);
    // Created-audio-source execution (ExecCmd cases): append/remove the
    // world node + the node-local ::tour::SceneAudioSource row (inline payload,
    // NO pool — simpler than the camera create). ExecCreateAudioSource
    // records the assigned id back into the command (c.node), copies
    // audioDupFrom's live payload when set (DuplicateSelection), and
    // registers the node into m_tourCreatedAudioNodes while a tour
    // replays (the -ref addressing backing).
    void ExecCreateAudioSource(EditCmd& c);
    void ExecUncreateAudioSource(EditCmd& c);
    // Create menu: audio source at the active camera target (the
    // DEFAULT ::tour::SceneAudioSource payload — spatial, 1/30 m distances;
    // properties + sound slots edit in the inspector).
    void DraftCreateAudioSource();
    // Create menu: locator — a NAMED bare transform (no mesh, no light,
    // no pool entry — a game-code anchor; spawn points, trigger zones,
    // patrol markers, music regions). The tour verb is CreateTransform
    // (createNode -at transform); the runtime finds them by NAME
    // (::tour::findNodeByName — the name IS the locator's identity).
    void DraftCreateLocator();
    void DraftCreateSpatialVolume(); // generic transform with full box extents
    // SketchUp-style spatial-volume box brush: X width, Z depth, Y height.
    // Each stage is a separate click-drag; the final release creates one
    // undoable transform and leaves the brush armed for another box.
    bool m_volumeBrushDragging = false;
    int m_volumeBrushStage = 0; // 0 width, 1 depth, 2 height
    int m_volumeBrushVp = 0;
    glm::vec3 m_volumeBrushStart{0.0f};
    glm::vec3 m_volumeBrushEnd{0.0f};
    float m_volumeBrushHeight = 0.0f;
    float m_volumeBrushMouseY = 0.0f;
    void FinishSpatialVolumeBrush();
    // Prefer surface depth breaks (silhouettes/occlusion edges) close to
    // the pointer; no geometry returns false for construction-plane fallback.
    bool SpatialVolumeBrushDepthPoint(int viewport, float x, float y, glm::vec3& point) const;
    // True when the node is a bare transform: no mesh/light/camera/decal/
    // givolume/cubemap/export/env link — the "locator" definition. Used
    // by the outliner tag, the gizmo marker, and the click pick. NOTE:
    // imported empty group nodes ALSO match; they are the same concept
    // (a named anchor with no payload — the tag is honest for both).
    static bool IsLocatorNode(const ::tour::TransformHierarchy& scene, uint32_t node);
    // First camera node in the live world, or UINT32_MAX (World panel,
    // viewport camera bindings).
    uint32_t FindCameraNode() const;
    // Create menu: GI volume box at the active camera target
    // (8 m box, priority 0, 0.5 m spacing, 0.1 m fades).
    void DraftCreateGiVolume();
    // Create menu: pinned cubemap capture at the active camera target
    // (influence radius 1.5 m; baked as a 'pin' row by the cook).
    void DraftCreateCubemap();
    // Fast reflection capture placement uses a world-space contact, never
    // the previous selection as parent. Lift and influence are in metres.
    float m_probeLift = 1.6f, m_probeRadius = 8.0f;
    std::optional<glm::vec3> m_probeContact;
    const char* m_probeStatus = nullptr;
    std::optional<glm::vec3> ProbeSurface(int vp, float x, float y) const;
    void ProbePointer(float x, float y, bool hover, bool pressed);
    const char* DropProbe(std::optional<glm::vec3> contact, bool camera);
    void DrawProbeTool();
    tcp::PagePlan m_pagePlan;
    const char* m_pageIssue = nullptr;
    std::string m_pageExport;
    tcp::PageInfo PageAction(tcp::PageOp op, const tcp::PagePlan& plan, float hour = 0);
    void DrawPageBakeTool();
    tcp::Result TcpPages(const tcp::Action& action);
    tcp::Result TcpProbe(const tcp::Action& action);
    tcp::Result TcpLighting(const tcp::Action& action);
    // Created-GI-volume execution (ExecCmd cases): append/remove the world
    // node + node-local ::tour::SceneGiVolume definition. ExecCreateGiVolume records
    // the assigned id back into the command (c.node).
    void ExecCreateGiVolume(EditCmd& c);
    void ExecUncreateGiVolume(EditCmd& c);
    // Created-cubemap execution (ExecCmd cases): append/remove the world
    // node + node-local ::tour::SceneCubemap definition. ExecCreateCubemap
    // records the assigned id back into the command (c.node).
    void ExecCreateCubemap(EditCmd& c);
    void ExecUncreateCubemap(EditCmd& c);
    // Viewport boxes for GI volume nodes (editor_gizmo.cpp batches).
    bool m_showGiVolumeGizmos = true;
    // Audio room boxes (View toggle): X-ray wire boxes per AudioRoomRow,
    // teal to read apart from the GI priority hues.
    bool m_showAudioRoomGizmos = true;
    // Viewport markers for cubemap capture nodes (diamond + radius).
    bool m_showCubemapGizmos = true;
    // Viewport frustums for camera nodes (eye diamond + near/far box).
    bool m_showCameraGizmos = true;
    // App-parity probe overlay (View menu): the LOADED
    // probe rows (the bake manifest - see CubemapProbeRowsFromFile)
    // drawn as compact locations in fallback views, and as real mirror
    // spheres in the live Lit viewport (C<idx> labels, camera-distance
    // colored). LIGHTING mode only, like the rest of the light set.
    bool m_showProbeOverlay = true;
    // Octahedra marker variant for the probe overlays: the same loaded
    // rows and camera-distance color table, but each probe draws as a
    // shaded 3D octahedron instead of the flat dot (the shared
    // DrawProbeOctahedron). Applies to the cubemap manifest rows AND
    // the density-prediction markers. (The .sggi lattice dots are
    // retired with the octree.)
    bool m_showProbeOctahedra = false;
    // Probe-overlay visualization controls (GI probe viz window, View
    // menu): labels, marker radius in px, and
    // the distance cutoff the overlay culls at.
    bool m_probeLabels = true;           // C<idx> text per probe
    float m_probeMarkerSize = 3.5f;      // marker radius (px)
    float m_probeOverlayMaxDist = 80.0f; // overlay distance cutoff (m)
    // Drawn-count witness for the viz window's "in view" legend line:
    // the last frame's probe-row marker count, kept fresh by the
    // overlay draw pass. (The sggi twin died with the lattice overlay.)
    uint32_t m_probeDrawnLast = 0;
    // ---- WYSIWYG LIVE VIEW (the full-graph renderer, View menu) ------
    // The App's whole frame pipeline (CSM/EVSM shadows, AO, SSR,
    // volumetrics, GI, bloom + the authored postfx grade) rendering in
    // the BOTTOM DOCK's "Live view" TAB — the honest "what the cooked
    // game will look like" reference, camera-following the ACTIVE
    // viewport, docked in the panel layout (no floating window).
    //
    // Architecture (the offscreen compositor): a real
    // tour::WorldRenderer driven through its INLINE OUTPUT seam — it
    // renders into its PRIVATE LDR target (never the editor's swap) and
    // records into the editor's command buffer between the editor's
    // two graph rounds. The tab's content rect is painted by a GPU
    // COMPOSITE PASS (the engine's UiComposite, alpha=1 = a pure copy)
    // recorded AFTER the ImGui pass — it over-draws the tab's content
    // region, so the tab content itself stays EMPTY (no
    // transparent-content-region tricks, solid chrome everywhere).
    // The inline tail releases the target to SHADER_READ in the world's
    // own graph, and the editor imports the target as an external view
    // for the composite's SetInputImages (cross-graph ordering rides
    // the context-global sync tables). The world is the EDITOR'S OWN
    // World object — edits show live, per frame; the renderer relaunches
    // on scene swap and bake completion (its GI/cubemap loaders run at
    // attach).
    tour::LinearPtr<tour::WorldRenderer> m_wysiwyg;
    float m_wysiwygShaderTime = 0.0f;
    uint32_t m_wysiwygParticleTick = 0;
    // The full WorldRenderer is required for baked-GI inspection: the
    // editor-only F8 shader was built for the retired 2D atlas and now
    // produces black. Normal Lit still lives in viewport 0; an F8/Baked
    // viewport temporarily owns the inline renderer (prefer the active
    // viewport), so quad-view F8 works without migrating the editor
    // preview's legacy shader/frame ABI.
    int LiveViewViewport() const {
        // The pre-bake lattice is authored geometry (no baked GI data)
        // drawn by the editor's HDR probe pass, not the live renderer.
        // Temporarily park WYSIWYG in this diagnostic mode so the Lit
        // viewport records that pass. The live renderer retains its
        // temporal/exposure state and resumes when the mode changes.
        if (m_mode == EditorMode::Lighting && m_giVolumePreviewMode == 4)
            return -1;
        // The clay pane never owns the full renderer. The left pane
        // still needs its indexed path for UVs and vertex colors.
        return SelectLivePreviewViewport(
            m_vpLayout == 2 ? 1 : ViewportCount(),
            m_activeVp,
            [this](int vp) { return m_viewports[vp].viewMode; },
            ViewMode::Lit,
            ViewMode::Baked,
            ViewMode::Unlit,
            ViewMode::MatCap,
            ViewMode::Lods,
            ViewMode::Meshlets);
    }
    bool LiveViewActive() const {
        return LiveViewViewport() >= 0;
    }
    // F2 changes only session preview policy. Retain the attached
    // renderer and its lit configuration across mode changes.
    tour::WorldRendererConfig m_litPasses{};
    tour::TerrainMatCap m_matCap;
    bool m_unlitDetail = false;
    float m_unlitScale = .75f;
    bool m_previewUnlit = false;
    float m_previewScale = 1.f;
    LitPreview m_litPreview{};
    LitPreview m_appliedPreview{};
    struct FocusPick {
        bool armed = false, dragging = false, pending = false, cancelled = false, miss = false;
        bool picked = false, previousPick = false, previousEnabled = false;
        float previousDistance = 0;
        double missUntil = 0;
        glm::vec2 uv{};
        float initial = 0, radius = 0;
    } m_focusPick;
    bool RequestPreviewFocus(glm::vec2 uv, float radius);
    void UpdatePreviewFocus();
    void CancelPreviewFocus();
    float PreviewFocusRadius() const;

    int m_lastLiveViewport = -1;
    bool m_lastLiveOrtho = false;
    void DrawPreviewSettings();
    void DrawViewportQuality();
    LitPreview DefaultLitPreview(bool rtGi = true) const {
        return {.rtGi = rtGi, .aa = m_runConfig.aa && *m_runConfig.aa != tour::AaPin::Off};
    }
    void SetLitPreview(const LitPreview& preview, bool activate);
    void ApplyPreviewQuality();
    bool m_wysiwygValid = false;           // onAttach succeeded (else the hint shows)
    tour::World* m_wysiwygWorld = nullptr; // relaunch witness (the world object swapped)
    std::string m_wysiwygSceneId;          // relaunch witness (the scene stem swapped)
    bool m_wysiwygGiReloadPending = false; // successful bake: refresh the running renderer
    // RENDER QUALITY (the WYSIWYG's GI/shadow knobs — AmbientMode/GI
    // intensity, the per-source opt-ins, probe pre-mix, EVSM): the
    // SESSION's renderer options — the Render tab drives them live
    // (PushRenderQuality per edit) and LaunchWysiwyg re-applies them
    // after every WYSIWYG attach (the GI loaders flip the per-source
    // opt-ins on when content is baked; the session's choices win).
    // Session-ONLY by design: never persisted, never scene/tour
    // content (see WorldRenderer.h's RenderQualityConfig).
    tour::SettingsRegistry m_qualityRegistry = tour::SettingsRegistry::Load();
    tour::RenderQualityConfig m_renderQuality = [this] {
        tour::RenderQualityConfig q;
        if (!m_qualityRegistry.active.empty())
            tour::ApplyQualityPreset(q, m_qualityRegistry, m_qualityRegistry.active);
        return q;
    }();
    tour::RenderScaleEdit m_renderScaleEdit;
    // The covered rect (screen px, captured same-frame by
    // DrawLiveViewStage in DrawUI — the ACTIVE Lit viewport's rect; the
    // compose pass writes exactly it and the drive renders at its
    // size). m_wysiwygLiveRectFresh: the capture ran this/last frame —
    // the compose checks the current frame's flag (after DrawUI), the
    // drive consumes the previous frame's and parks the world render
    // while the mode is off.
    ImVec2 m_wysiwygLiveRectMin{0.0f, 0.0f};
    ImVec2 m_wysiwygLiveRectMax{0.0f, 0.0f};
    bool m_wysiwygLiveRectFresh = false;
    // ---- the DETACHED WINDOW LANE (the offscreen scene render target) --
    // The Viewport panel may undock into a secondary OS window (platform
    // viewports are enabled, editor_app.cpp). The editor's rendergraph
    // presents ONLY the primary swapchain, so the main-swapchain
    // composite can never reach a detached stage: instead the live
    // view's PRIVATE inline LDR target - already an offscreen scene
    // render - is bound as an ImGui user texture and drawn INSIDE the
    // panel; ImGui's own Vulkan backend presents it in the detached
    // window's swapchain. The descriptor is rebuilt when the inline
    // target view changes (a recreate) and released like the thumbnail
    // cache. Diagnostic views sample the shared legacy target.
    bool m_dockStageDetached =
        false; // captured per frame in DrawUI (the Viewport window's host viewport)
    ImTextureID m_wysiwygDetachedTex = 0; // the ImGui descriptor set (0 = none built)
    smvk::ImageViewHandle
        m_wysiwygDetachedPhysical{};   // the inline view the descriptor was built from
    ImTextureID WysiwygStageTexture(); // editor_ui.cpp (lazy build + recreate rebuild)
    void DropWysiwygStageTexture();
    // Non-live editor preview: one full-primary-window offscreen color
    // image shared by the legacy viewport passes. Drawing its source
    // subrect as ImGui::Image puts F2+ under dock chrome/popups.
    bool EnsureLegacyStageTarget(smvk::Extent2D extent);
    ImTextureID LegacyStageTexture();
    void DropLegacyStageTexture();
    smvk::Holder<smvk::ImageHandle> m_legacyStageImage{};
    smvk::Holder<smvk::ImageViewHandle> m_legacyStageView{};
    smvk::LogicalImageViewHandle m_legacyStageLogical{};
    smvk::Extent2D m_legacyStageExtent{};
    smvk::Format m_legacyStageFormat = smvk::Format::Undefined;
    ImTextureID m_legacyStageTex = 0;
    smvk::ImageViewHandle m_legacyStagePhysical{};

    // One viewport's rect from an UNCLAMPED dock stage area (the quad
    // split / the full panel). The shared authority for
    // ComputeViewportRects and the detached-stage live-view capture.
    static ViewportRect StageViewportRect(const ViewportRect& area, int vp, int layout);
    ImVec2 m_wysiwygCanvasSize{
        0.0f,
        0.0f}; // the ACTIVE render extent (deadband/hold-filtered, see the drive)
    // The frame-boundary quiesce flag (the user's fix — the old
    // mid-frame wait was frame-blind): set by DriveWysiwygLive on any
    // frame that recreates (or queues a recreate of) the inline target
    // — the extent drift or the swap-recreate format mirror — and
    // consumed AFTER the present in the frame pump (editor_app.cpp):
    // the frame fully submitted, nothing recording, so the wait
    // drains both timelines (the swapchain's AND the graphics
    // Submitter's that the world renderer's readback submits ride)
    // before the next frame's world chain re-ensure destroys anything.
    bool m_wysiwygBoundaryQuiesce = false;
    // The synchronized-tick park state (UpdateWysiwygBoundary ->
    // RenderWysiwygLayer): the boundary half's gate decision — the
    // layer renders only when the boundary half settled everything
    // this frame (world valid + camera perspective + the inline extent
    // settled).
    smvk::ImageViewHandle m_renderedInlineView{};
    bool m_wysiwygLayerRenderable = false;
    // The world layer element instance (AddElement'd at Initialize;
    // the base Run attaches it, the base MainLoop drives its phases).
    std::shared_ptr<WorldLayer> m_worldLayer;
    // The editor-graph compose plumbing: the UiComposite builder + the
    // inline target's logical view imported into the EDITOR's graph
    // (re-imported when the target recreates; the bindless index is
    // context-global, read fresh at record time).
    smvk::UiComposite m_wysiwygComposite;
    smvk::LogicalImageViewHandle m_wysiwygComposeLogical{};
    smvk::ImageViewHandle m_wysiwygComposePhysical{}; // the view the logical import was made from
                                                      // (re-import on recreate)
    void PublishLandscapeMasks();
    void LaunchWysiwyg();
    bool BindTerrain(const std::string& guid, const tour::Doc* scene = nullptr);
    void AttachTerrainAsset(const std::string& path);
    void FinishTerrainStroke(bool cancel = false);
    void SculptTerrain(glm::vec3 point,
                       float strengthScale,
                       float radius,
                       bool eraser,
                       const tour::brush::Tip& tip,
                       int operation);
    void ReplayTerrainStroke(const EditCmd& cmd, bool forward);
    SceneTerrain m_landscape;
    struct ExchangeJob {
        uint64_t project{};
        std::string source, folderId, error;
        TerrainExchange request;
        TerrainExchangeReport report;
        std::future<TerrainExchangeReport> worker;
        bool exporting{};
        bool current(uint64_t generation, const std::string& guid) const {
            return generation == project && source == guid && !source.empty();
        }
    } m_terrainExchange;
    bool m_exchangeMetres{}, m_exchangeMasks{}, m_exchangeFlip{};
    void DrawTerrainExchange();
    void DrawTerrainCopyStatus();
    bool StartExchange(bool exporting, bool metres, bool masks, bool flipZ);
    void PollTerrainExchange();
    tcp::Result TcpExchange(const tcp::Action& action);
    struct TerrainCopy {
        bool exchange{};
        uint64_t project{};
        std::string source, terrainGuid, sceneGuid, error;
        std::filesystem::path terrain, scene;
        std::future<void> worker;
        const char* status() const {
            if (worker.valid())
                return "building";
            if (!error.empty())
                return "error";
            return terrain.empty() ? "idle" : "ready";
        }
    } m_terrainCopy;
    bool StartTerrainCopy(bool exchange = false);
    void PollTerrainCopy();
    tcp::Result TcpResolution(const tcp::Action& action);
    bool m_terrainRefreshPending = false;
    void RebuildRoadLayers();
    void StopWysiwyg();
    // The synchronized-tick halves (WorldLayer's phases drive these —
    // the element contract replaced the mid-frame monolithic drive):
    // the BOUNDARY half (onUpdate: BEFORE the host's acquire — all the
    // state work: lifecycle, Tick, camera, the extent settle + the
    // extent-change flag) and the LAYER half (onRender: between acquire
    // and present at the between-rounds position — the record only).
    void ApplyGamePlayRequest();
    void TickGamePlay(float dt);
    void StopGamePlay();
    void DrawPlayMenu();
    PlayTarget GameTarget(uint64_t instance) const;
    bool QueueGamePlay(uint64_t instance,
                       bool restart = false,
                       const std::filesystem::path* recording = nullptr,
                       std::span<const uint8_t> bytes = {});
    void ReportPlay(std::string text);
    GameSessionRunner m_gameSession;
    PlayBridge m_playBridge;
    PlayQueue m_playQueue;
    CPlayEntry m_playEntry = nullptr;
    CppGameEntry m_cppEntry = nullptr;
    uint64_t m_playDocument = 1;
    uint64_t m_playChoice = 1;
    PlayTarget m_playActive;
    std::string m_playMessage;
    void UpdateWysiwygBoundary(float dt);                                  // WorldLayer::onUpdate
    void RenderWysiwygLayer(smvk::Framebuffer& fb, smvk::Extent2D extent); // WorldLayer::onRender
    void RecordLiveViewComposePass(
        smvk::LogicalImageViewHandle swapView); // editor_render.cpp, after the imgui pass
    void DrawLiveViewStage(); // editor_ui.cpp (the center view panel; captures the stage rect +
                              // badge/hint)
    // TOURMALINE_LIVE_TRIANGLE=1 (the embed bisect): instead of the world
    // renderer, a MINIMAL second rendergraph — the 01_triangle sample's
    // trivial pass (a fullscreen colored triangle via the inline-HLSL
    // compiler) writing ONE persistent editor-owned image, Executed
    // between the editor's rounds exactly like the Live view drive. Zero
    // claims churn, zero world chain — isolates "a second graph's Execute
    // + mid-frame submit between the rounds" from "the heavy world
    // chain's per-extent target recreation". If the churn death
    // reproduces here too, the embed seam itself is the trigger; if not,
    // the world chain's churn is.
    tour::LinearPtr<smvk::RenderGraph> m_triangleGraph{};
    smvk::Holder<smvk::ImageHandle> m_triangleImage{};
    smvk::Holder<smvk::ImageViewHandle> m_triangleView{};
    smvk::LogicalImageViewHandle m_triangleLogical{};
    smvk::ShaderProgram m_triangleProgram{};
    smvk::Holder<smvk::ShaderModuleHandle> m_triangleVsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_triangleFsModule;
    bool m_triangleReady = false;
    bool EnsureTriangleEmbed(); // editor_render.cpp (idempotent)
    // ---- Clarisse-style overrides (editor_overrides.cpp) ----
    // Wide regex rules layered over the source asset. Precedence:
    //   source < wide rules (in order, later wins) < per-node local edits.
    // Rules skip nodes that carry a local override for the same attr, so
    // locals always win in the editor and at cook replay. Rule writes are
    // NOT history entries; deleting/disabling a rule restores captured
    // before-values only where the scene still holds the rule's value
    // (later locals are never clobbered).
    struct OverrideApplied {
        uint32_t node = UINT32_MAX;
        bool beforeFlag = false;
        uint32_t beforeMaterial = UINT32_MAX;
        tour::plugs::Value beforeValue;
    };
    struct OverrideRule {
        uint32_t id = 0;
        bool enabled = true;
        tour::OverrideAttr attr = tour::OverrideAttr::Visibility;
        std::string pattern;
        bool flag = true;                    // Visibility/NoLightmap/Dither value
        uint32_t materialWorld = UINT32_MAX; // Material: world mat idx (UI)
        std::string plug;
        tour::plugs::Value value;
        std::vector<OverrideApplied> applied; // nodes written by this rule
        std::string lastError;                // regex compile error, else empty
        int lastMatches = 0;                  // nodes matched on last apply (pre local-skip)
    };
    bool HasLocalPlugOverride(uint32_t node, const std::string& plug) const;
    bool AddPlugOverrideRule(const std::string& pattern,
                             const std::string& plug,
                             const tour::plugs::Value& value);
    bool HasLocalOverride(uint32_t node,
                          tour::OverrideAttr attr) const; // history scan (cursor range)
    // Regex over node names (ECMAScript, search). Returns matched world
    // nodes; errOut set when the pattern fails to compile.
    std::vector<uint32_t> MatchOverrideNodes(const std::string& pattern, std::string& errOut) const;
    int CountOverrideMatches(const std::string& pattern) const; // -1 = bad regex
    bool AddOverrideRule(tour::OverrideAttr attr,
                         const std::string& pattern,
                         bool flag,
                         uint32_t materialWorld);
    bool DeleteOverrideRule(uint32_t id);
    bool SetOverrideEnabled(uint32_t id, bool enabled);
    // Flip a bool rule's value (visibility/noLM/dither) in place.
    bool SetOverrideFlag(uint32_t id, bool flag);
    bool MoveOverrideRule(uint32_t id, int dir); // -1 up, +1 down
    bool RetargetOverrideRule(uint32_t id, const std::string& pattern);
    void ClearOverrideRules();                 // unapply all, drop definitions
    void ApplyOverrideRule(OverrideRule& r);   // expand + write + record
    void UnapplyOverrideRule(OverrideRule& r); // guarded restore
    void ReapplyAllOverrides();                // unapply (reverse) + apply (order)
    // Local-write bookkeeping (precedence: locals win, rules resume when
    // a local is undone). Called from Do/Undo/Redo/PushDone.
    void NoteLocalOverrideWritten(uint32_t node,
                                  tour::OverrideAttr attr); // rule drops ownership of node
    void ReassertWideOverrides(uint32_t node);              // reapply matching rules
    // True revert: undoes + erases every local entry for node+attr, then
    // lets matching wide rules resume. The badge flips back to inherited
    // (or wide) because HasLocalOverride goes false.
    bool ClearLocalOverrides(uint32_t node, tour::OverrideAttr attr);
    // Last enabled rule of an attr matching the node name (later wins);
    // null when nothing wide applies (inspector evaluated-state badges).
    const OverrideRule* LastWideRuleFor(tour::OverrideAttr attr, const std::string& nodeName) const;
    void SaveOverridesToDoc(tour::Doc& doc) const;
    void LoadOverridesFromDoc(const tour::Doc& doc);
    void DrawOverridesPanel();                  // wide-rule editor tab
    void DrawInspectorOverrides(uint32_t node); // per-node override section
    // New-rule form state (Overrides tab).
    char m_overridePatternBuf[256] = "";
    int m_overrideAttrSel = 0;
    bool m_overrideFlagVal = true;
    int m_overrideMatSel = 0;
    int m_overridePlugSel = 0;
    bool m_overridePlugBool = true;
    float m_overridePlugNumber = 1.0f;
    char m_overridePlugString[256] = "";
    std::vector<OverrideRule> m_overrideRules;
    // Directed typed plug wiring shares the cooked scene's graph model.
    tour::plugs::Graph m_plugGraph;
    int m_connectSourceNode = 0, m_connectDestNode = 0;
    int m_connectSourcePlug = 0, m_connectDestPlug = 0;
    uint32_t m_nextOverrideId = 1;
    // Save-as dialog state.
    bool m_showSaveDialog = false;
    char m_savePathBuf[512] = "";
    std::string m_saveBrowseDir;
    std::string m_saveBrowseSel;
    std::string m_tourPath;        // live target, reset to TourPath() on scene load
    std::string m_startupTempTour; // transient empty scene opened at startup
    void DrawSaveDialog();
    static bool CmdToTour(const EditorApp& app,
                          const EditCmd& c,
                          tour::Command& out,
                          const std::unordered_set<uint32_t>* uniqueParents = nullptr);
    static bool TourToCmd(EditorApp& app, const tour::Command& tc, EditCmd& out);

    // ---- cook (editor_cook.cpp) ----
    // Full cook (quickBakes = false): stage 1 re-runs the scene's GI bake
    // IN PLACE (GiBaker - the tour's authored convex volumes; the
    // world-field octree leg is retired), stage 2 runs
    // PakCooker (meshopt/LODs/lightmaps/cubemap captures + the pak write).
    // Quick bakes (quickBakes = true, the env panel's "Update bakes now"):
    // stage 1 unchanged, stage 2 runs PakCooker --quick-bakes on — the
    // cubemap capture stage ONLY, writing the loose
    // textures/cubemaps/<base>[_N].ktx2 + <base>.cubemanifest bake files
    // (no pak write, no lightmap/LOD/collapse stages). One click refreshes
    // the GI bakes AND the capture set; the last pak stays untouched
    // and the fresh loose bake files override its blobs through the VFS
    // overlay.
    void CookToPak(
        bool quickBakes = false,
        bool cubemapsOnly = false,
        bool candidate = false); // save tour + cooker on a worker (cubemapsOnly skips GiBaker)
    void PollCookProcess();
    // TEMP tour snapshot shared by the cooker/baker subprocesses (see
    // editor_cook.cpp): outTempTour + definition fingerprint.
    bool SnapshotTourForProcess(const char* tag, std::string& outTempTour, std::string& outDefHash);
    // ---- bake GI on demand (editor_cook.cpp): GiBaker over the SAME
    // definition tour the cook snapshots (never part of the cook —
    // cooks stay fast and GI-free; unbaked scenes render sky IBL).
    // Bake files key to the cook's out-pak stem; completion refreshes
    // the next open so the new bake shows immediately.
    void BakeGI();
    void PollBakeProcess();

    // ---- lightmap flat-view PNG export (Bake panel) ----
    // Renders the whole scene unwrapped by its atlas uv2 into an
    // offscreen target (atlas resolution), then reads it back and writes
    // a PNG — either the baked lightmap content or the UV coordinates
    // themselves (QA view of the parameterization), with an optional UV
    // wireframe overlay. Mirrors the App screenshot path (Capture +
    // DownloadDataFromImage).
    bool m_lmExportQueued = false; // button sets; RenderFrame renders + saves
    bool m_lmExportWires = true;   // wireframe overlay toggle
    bool m_lmExportUv = false;     // UV coords instead of baked content
    smvk::Holder<smvk::ImageHandle> m_lmExportImage;
    smvk::Holder<smvk::ImageViewHandle> m_lmExportView;
    smvk::Holder<smvk::ImageHandle> m_lmExportDepth;
    smvk::Holder<smvk::ImageViewHandle> m_lmExportDepthView;
    smvk::LogicalImageViewHandle m_lmExportLogical{};
    smvk::LogicalImageViewHandle m_lmExportDepthLogical{};
    smvk::Extent2D m_lmExportExtent{0, 0};
    smvk::Holder<smvk::BufferHandle> m_lmExportLines;
    uint32_t m_lmExportLinesCap = 0;
    uint32_t m_lmExportLinesCount = 0; // vertices drawn this export (< cap)
    void EnsureLightmapExportTarget(smvk::Extent2D extent);
    [[nodiscard]] bool RecordLightmapExportPass(uint32_t flight);
    void ExportLightmapPng(); // readback + stb write (after Execute)

    // ---- Clarisse-style nested scene references -------------------------
    // References are scene DEFINITION (bound at import like the source
    // itself — not undoable commands): each is a placeholder group node
    // in the owning cluster whose subtree is another scene, inlined by
    // source_import's ApplySceneReferences (recursing through each
    // source's own .tour, cycle-guarded). Referenced nodes are ordinary
    // nodes once inlined, so overrides (local + wide regex) apply per
    // occurrence without touching the referenced asset.
    std::vector<tour::ReferenceCmd> m_references; // master tour list
    std::vector<uint32_t> m_refPlaceholders;      // world ids, parallel
    std::vector<int> m_refPhCluster;              // cluster ids until the base maps
    // Material-asset POOL imports in creation order (see
    // tour::MaterialAssetCmd): asset-browser materials + the
    // editor-default seed, each minted into cluster 0's pool beyond the
    // reference-bound materials. The record order IS the pool order, so
    // the tour's assignMaterial/-m indices recorded later resolve on
    // reload/cook exactly like the authoring session. Reset with the
    // session (a fresh world bind rebuilds from the tour's records).
    std::vector<tour::MaterialAssetCmd> m_materialAssets;
    // Texture-asset POOL imports in import order (see
    // tour::TextureAssetCmd): cookie .texture files imported into
    // cluster 0's pool beyond the reference-bound textures. Replayed
    // BEFORE the material records on reload/cook, so material tex refs
    // and light cookies resolve like the authoring session. Reset with
    // the session.
    std::vector<tour::TextureAssetCmd> m_textureAssets;
    // Persist fixture-cookie bake recipes even before/after an actual bake.
    std::vector<tour::LightCookieBake> m_lightCookieBakes;
    // GI-asset bindings (the session mirror, see tour::GiAssetCmd):
    // the scene's HARD baked-GI identification — the world field + one
    // record per authored GI volume. Loaded from the tour on replay
    // (ReplayTourDoc), written on save (SaveTourTo), UPDATED by the bake
    // flows (the cook / Bake GI read the records the bake owner stamped
    // into the snapshot tour back into this mirror — the editor never
    // derives records itself). Reset with the session.
    std::vector<tour::GiAssetCmd> m_giAssets;
    // Re-resolve the bake owner's stamped giAsset records into the live
    // scene without replaying the edit history (on bake/cook completion).
    void ApplyGiAssetBindingsToScene();
    // AddSceneReference: the References PANEL path takes .tour SCENES
    // only (references are scene documents — content enters scenes as
    // ASSETS). allowGeometryAsset = the viewport DROP path (dragging a
    // derived .geometry blob onto a viewport places its content through
    // the asset-bind mechanism — the transition path until the .mesh
    // higher-asset instances land).
    bool AddSceneReference(const std::string& source,
                           const std::string& name,
                           bool allowGeometryAsset = false);
    // Reference input (asset UUID or file path) -> in-project asset:
    // absolute path + project-relative -source + asset -guid. GUIDs
    // resolve through the asset directory; out-of-project sources are
    // refused (bring the scene/derive the asset in-project first).
    // False + log on any failure. References never record absolute
    // paths — tours stay project-portable. ResolveReferenceAsset = the
    // PANEL gate (.tour only); the Ex variant exposes the drop path's
    // geometry-asset bind.
    bool ResolveReferenceAsset(const std::string& input,
                               std::string& outAbs,
                               std::string& outRel,
                               std::string& outGuid);
    bool ResolveReferenceAssetEx(const std::string& input,
                                 bool allowGeometryAsset,
                                 std::string& outAbs,
                                 std::string& outRel,
                                 std::string& outGuid);
    // Bind-time existence probe for the panel (GUID-first, recorded
    // path second — mirrors ApplySceneReferences).
    bool RefSourceResolves(const std::string& source, const std::string& guid);
    void ResolvePrefabIds(std::vector<tour::ReferenceCmd>& refs);
    bool RemoveSceneReference(uint32_t refWorldNode);
    bool RemoveSceneReferenceAt(size_t idx); // panel path (index-exact)
    // Bulk path (Delete key on several placeholders): erases all
    // indices, then persists + rebinds ONCE. Returns false when
    // nothing was removed.
    bool RemoveSceneReferencesAt(std::vector<size_t> idxs);
    bool SetSceneReferenceEnabled(size_t idx, bool enabled);
    // Session load state is independent of the authored visibility bit.
    // Rebuild at the world boundary, never inside a UI or TCP traversal.
    enum class RefAction { Rebind, Load, Unload, Reload, Layer };
    struct RefRequest {
        uint64_t scene;
        size_t index;
        RefAction action;
        std::unique_ptr<tour::Doc> working;
    };
    tour::ReferenceLayout m_referenceLayout;
    std::optional<RefRequest> m_pendingReference;
    size_t ReferenceForNode(uint32_t node) const;
    std::string PrefabSource(size_t index) const;
    bool IsPrefabReference(size_t index) const;
    bool CanImportReference(size_t index) const;
    bool ImportSceneReference(size_t index);
    void ApplyReferenceImport(const ReferenceImport& edit, bool forward);
    bool OpenReferencePrefab(size_t index, bool full);
    bool QueueReference(size_t index = SIZE_MAX, RefAction action = RefAction::Rebind);
    void ProcessReferenceRequest();
    prefab::Inspector m_prefabInspector;
    bool InspectPrefab(size_t index,
                       prefab::Layers& layers,
                       std::string& error,
                       tour::Doc* snapshot = nullptr);
    bool ChangePrefab(size_t index,
                      prefab::Action action,
                      const prefab::Selection& selected,
                      size_t layer,
                      std::string_view name,
                      std::string& error);
    void ShowPrefabOverrides(size_t index);
    void DrawPrefabOverrides();

    // Reference displacement placeholders (Maya unload stand-ins):
    // created content under a disabled reference moves to a root
    // placeholder transform (original parent's local values); re-enable
    // restores the parenting and deletes the placeholder. Placeholder
    // names ("REFPH_<ref>_<parentId>") carry the restore mapping, so
    // the dance survives save/load through plain tour commands.
    void DisplaceCreatedUnderRef(size_t refIdx);
    void RestoreRefPlaceholders(size_t refIdx); // + rebind
    bool IsRefPlaceholder(uint32_t node) const;
    // Parallel by construction, including a sentinel for every failed import.
    uint32_t RefPlaceholderNode(size_t idx) const;
    void DrawReferenceSection(uint32_t node); // Inspector block
    // Maya-style Reference Editor (editor_references.cpp): list/status
    // + add/remove/replace/reload/enable per reference.
    bool m_showReferencesPanel = false;
    void DrawReferencesPanel();

    // ---- Path editor (editor_paths.cpp) --------------------------------
    // Consolidated view over EVERY file/path the scene depends on: the
    // scene source + tour, scene references, imported image URIs (the
    // importer's data records — never a kept parsed glTF), editor image
    // definitions, cook outputs and the lightmap atlas. Missing files are
    // highlighted; textures relink LIVE (undoable material-slot
    // reassignment off the import records) AND persistently — the relink
    // is an INPUT PLUG on the source asset (plug.texture.* rows in its
    // .meta sidecar; the importer applies it at every import, so the
    // relink is viewport-, cook- and bake-safe by construction).
    bool m_showPathsPanel = false;
    void DrawPathsPanel();

    // ---- GI probe viz window (editor_ui.cpp, View menu) ----------------
    // The GI-authoring legend + control center: every probe-overlay
    // switch (cubemap rows, octahedra markers, rings, labels), the
    // size/distance knobs, and the counts the user reasons with while
    // authoring - cubemap manifest totals (level / pins / in view), each
    // with its ramp swatch. LIGHTING mode only (the
    // overlays it documents are LIGHTING-gated too). (The .sggi lattice
    // per-LEVEL breakdown died with the octree overlay.)
    bool m_showGiVizWindow = false;
    void DrawGiVizWindow();
    // Texture plugs of one source asset (its .meta rows, cached while the
    // panel drives them; re-read after writes).
    std::vector<smvk::cache::AssetPlug> TexturePlugsOf(const std::string& source);
    // Upsert one texture-relink plug (oldUri -> newPath) on the source
    // asset's .meta (adopts the asset first when it carries no identity).
    void WriteTexturePlug(const std::string& source,
                          const std::string& oldUri,
                          const std::string& newPath);
    // Drop one texture plug (persistent "forget").
    void ForgetTexturePlug(const std::string& source, const std::string& oldUri);
    // Interactive relink of one imported image record: loads newPath,
    // reassigns every recorded (material, slot) user via undoable
    // commands, and writes the input plug (persistent). Pool or -1.
    int RelinkTextureLive(const SourceImportImage& rec, const std::string& newPath);
    // Material by its registered cluster uri ("<source>#mat.N"; exact
    // match — import records carry full uris). -1 when unmapped.
    int MatWorldForUri(const std::string& uri) const;
    char m_pathSearchDir[512] = "";
    char m_pathPrefixFrom[256] = "";
    char m_pathPrefixTo[256] = "";
    int m_pathFilter = 0; // 0 all, 1 missing only

    // ---- Tourmaline branding (editor_branding.cpp) ----
    // Window title + SDL window icon (tourmaline_logo.png — the checked-in
    // branding raster synced next to the exe by editor/CMakeLists.txt; a
    // fallback is generated on first run only when it is absent) + the
    // menu-bar crystal mark. The logo lives next to the exe / in content
    // and is editor chrome only.
    void ApplyTourmalineBranding();

    // ---- camera ----
    // Editor cameras live in m_editorCams (EditorCam, see above); the
    // orbit state (target/yaw/pitch/dist) is per-camera, so F framing
    // and Alt-navigation act on the ACTIVE viewport's camera.
    // Maya-style framing: F moves the orbit pivot to the selection
    // center and fits the distance; Shift+F fits the whole scene.
    tour::Aabb NodeBox(uint32_t node) const;
    bool SelectionBox(tour::Aabb& bounds);
    bool FrameBounds(const tour::Aabb& bounds);
    bool FrameSelection(); // frames the ACTIVE viewport's camera
    bool FrameAll();

    // ---- environment (scene definition, NEVER a render setting) ----
    // The authored look lives in the SCENE (smvktour::SceneEnv, see
    // Engine/Scene/scene.h): the resolved ACTIVE block in
    // scene.environment, the default block in scene.defaultEnvironment
    // and the per-node alternatives in the env table — saved to the
    // tour with the same env.* keys as before, cooked into paks through
    // the cluster scenes, and consumed by every renderer straight from
    // the scene. The editor keeps ONLY the selection (which block
    // renders, like the active camera) and resolves it into
    // scene.environment on every change; the renderers never receive
    // the environment through any other channel.
    using EditorEnv = tour::SceneEnv;
    uint32_t m_envCurrent = UINT32_MAX; // UINT32_MAX = default block renders
    tour::AtmosphereSettings m_atmosphere;
    FixedSun m_fixedSun;
    daynight::Settings m_dayNight; // authored clock/solar parameters; playback is preview-only

    EditorEnv& CurrentEnv(); // the source that renders (scene-backed)
    const EditorEnv& CurrentEnv() const;
    // The scene's render look (the split postfx settings): the resolved
    // block when a scene stands, defaults otherwise (sceneless-safe).
    const ::tour::SceneRenderSettings& RenderLook() const;
    bool IsEnvNode(uint32_t node) const {
        return m_world && FindEnv(m_world->m_hierarchy, node) != nullptr;
    }
    void MarkEnvNode(uint32_t node); // flag node + copy current settings
    void UnmarkEnvNode(uint32_t node);
    // Resolve the current selection (default block or selected node
    // block) into scene.environment (the rendered look). Called after
    // every mutation (UI edits, mark/unmark, selection switches, tour
    // load, cooked-light seeding) — scene-direct writes land here.
    void ResolveSceneEnv();
    void ApplyEnvToFrame(tour::FrameUniforms& frame, smvk::EnvironmentSettings& env) const;
    // Inspector "Environment" section (World page): ONE sun — the env
    // block's (lux-native) sun rows + the scene directional light node
    // editor when one exists — plus sky/fog/exposure and the Cook now
    // button (the full cook flow from the section that owns its inputs).
    void DrawEnvPanel();
    // RENDER SETTINGS (the split postfx look — ::tour::SceneRenderSettings):
    // its own section on the World page, editing the scene-global look
    // (no per-node blocks by design: a grade is never zoned).
    void DrawRenderSettingsPanel();
    // editorSet persistence (tour editorSettings; cluster-space node ids).
    void SaveEnvToDoc(tour::Doc& doc) const;
    void LoadEnvFromDoc(const tour::Doc& doc);

    // ---- default camera (world settings' TYPED field — tour
    // editorSettings camera.default, cooked into paks for the App) ----
    // The authored camera node the runtime App spawns at (replaces the
    // generic bounds framing). World node id (UINT32_MAX = none); a
    // node that loses its camera link reads as none in the combo and
    // saves as absent. Editor-created cameras address via "ref k"
    // (CreatedCameraIndex — the setCamAttr -ref family space), imported
    // glTF cameras via "node <clusterId>"; both resolve at cook
    // (ApplyTourToCluster) and at editor replay. Not undoable (world
    // settings, like the env blocks).
    uint32_t m_defaultCameraNode = UINT32_MAX;
    void SaveDefaultCameraToDoc(tour::Doc& doc) const;
    void LoadDefaultCameraFromDoc(const tour::Doc& doc);

    // ---- bake references (the .tour carries its bake) ----
    // GUIDs of the bake assets a cook minted/updated for this scene
    // (RecordBakeAssetsFromCook): the GiCook manifest asset + the cubemap
    // capture-set manifest. Saved as bake.gicook.guid / bake.cubemap.guid
    // editorSet keys (SaveEnvToDoc/LoadEnvFromDoc) so every incremental
    // tour save carries them; the assetdb + the .tour always agree on
    // which bake belongs to which definition.
    std::string m_bakeGiCookGuid;
    std::string m_bakeCubemapGuid;

    // ---- procedural placement (PlacementGraph authoring, NEVER cooked) --
    // Clarisse-style scatter graphs: domain -> fields -> accept ->
    // prototype/transform/spacing -> Layer. Compiles to the engine's
    // PlacementProgram (CPU oracle + GPU runtime); the viewport shows a
    // live CPU point preview with per-StableID trace. Persisted as
    // place.* editorSettings in the .tour, skipped by ApplyTourToCluster
    // like every other editorSet line.
    void DrawPlacementGraph(); // canvas window (View menu toggle)
    void DrawPlacementParams(placement::GraphDoc& doc, placement::PNode& n);
    void DrawPlacementOverlay(ImDrawList* dl); // viewport point preview
    bool ChangePlacementAudio(std::string_view op, const std::string& path, std::string& error);
    void SavePlacementToDoc(tour::Doc& doc) const;
    void LoadPlacementFromDoc(const tour::Doc& doc);
    void MarkPlacementDirty();
    // Resolve painted parent-local samples into a GPU-ready world-space
    // point cloud (same domain data consumed by CPU and GPU evaluators).
    bool BuildPlacementPointCloud(int strokeIndex,
                                  tour::PlacementPointCloudData& out,
                                  std::string& error) const;
    void CheckSurfaceBrushPlacementChanges();
    uint64_t m_surfacePoseSignature = 0;
    void RefreshPlacementPreview();
    void EvaluatePlacement(uint64_t graph,
                           placement::PreviewCache& preview,
                           std::vector<tour::RenderInstance>* offline,
                           std::vector<tour::PlacedSound>* outputs = nullptr,
                           glm::vec2 previewCenter = {}) const;
    bool PlacementSourceAvailable(int source) const;
    // Extracts a world-space mesh (kept glTF primitive) for Mesh-domain
    // nodes. False for pak scenes (no CPU geometry kept) and oversized
    // meshes (>200k tris).
    bool ExtractPlacementMesh(uint32_t worldNode, tour::PlacementMeshData& out) const;
    placement::EditorDoc m_placement;
    // Legacy surface samples load for existing PointCloud graphs, but no
    // mesh-surface brush authoring state or input path remains.
    std::vector<surface::Stroke> m_surfaceStrokes;
    // Typed particle sources, filters and emitter sink. The model is shared
    // with runtime consumers; source-point resolution remains editor-owned.
    particles::Lab m_particleLab;
    particles::Effect m_effect;
    particles::Lab& ActiveParticleLab() {
        return m_workspace == Workspace::Particles ? m_effect.lab : m_particleLab;
    }
    const char* EffectAction(particles::FileOp op);
    bool OpenParticleAsset(const std::string& path);
    void DrawEffectWorkspace();
    void DrawParticleGraphBody();
    std::unique_ptr<particles::Stage> m_particleStage;
    bool m_particleStageWanted{};
    ImTextureID RegisterPreviewImage(smvk::ImageViewHandle view);
    ImTextureID PrepareParticleStage();
    void DrawParticleStage(ImVec2 anchor = {}, ImVec2 area = {});
    void RecordParticleStage(uint32_t flight);
    void DropParticleStage();
    tcp::Result TcpParticleStage(const particles::Command&);
    const char* ParticleAction(const particles::Command& request,
                               particles::Info& reply,
                               bool continuation = false,
                               bool dragging = false);
    void SaveParticleRecovery();
    void ParticleShortcut(particles::Op op);
    bool m_showParticleSourcePanel = false;
    void DrawParticleSourcePanel();
    void UpdateParticleSourcePreview();
    void SaveSurfaceBrushToDoc(tour::Doc& doc) const;
    void LoadSurfaceBrushFromDoc(const tour::Doc& doc);
    // ---- parallel .tour prefab edit session ----
    // Secondary WORLD and DOCUMENT. The parent world keeps ownership of
    // its own reference instances, selection/history, and renderer.
    // The prefab editor writes ONLY the source .tour; live previews are
    // reversible per-node transforms in the parent world, not commands
    // in the parent's history/overlay.
    struct PrefabSnapshot {
        tour::Doc doc;
        std::vector<glm::mat4> locals;
    };
    struct PrefabWorldSession {
        std::string path;               // absolute source .tour identity
        uint64_t sourceFingerprint = 0; // byte fingerprint at last successful load/save
        tour::Doc document, saved;
        tour::LinearPtr<tour::World> world;
        std::vector<glm::mat4> savedLocals;
        std::vector<PrefabSnapshot> undo, redo;
        std::unordered_map<uint32_t, glm::mat4> parentOriginal;
        std::unordered_map<uint32_t, glm::mat4> parentApplied;
        tour::World* parentWitness = nullptr;
        uint32_t selected = UINT32_MAX; // prefab-local, never parent id
        uint32_t dragNode = UINT32_MAX;
        int dragField = -1;
        char filter[128]{};
        glm::vec3 focus{0.0f};
        float yaw = 0.6f, pitch = -0.3f, distance = 7.0f;
        bool orthographic = false;
        bool dirty = false;
        std::string error;
    };
    PrefabWorldSession m_prefab;
    struct LayerBrush {
        std::unordered_map<uint32_t, std::string> original;
        uint32_t strokeNode = UINT32_MAX, changed = 0, layer = 1;
        float radius = .42f, strength = .85f;
        glm::vec3 previous{};
        bool enabled = false;
        std::string hint;
    } m_layerBrush;
    const char* PaintPrefab(std::span<const tcp::PenContact> path, bool write, float& pixels);
    void RestorePrefabColors();
    void DrawLayerBrush();
    void DrawLayerCursor(ImVec2 origin, ImVec2 size);
    tcp::Result TcpLayerPaint(const tcp::Action&);
    std::string m_prefabRequestedPath;
    // Full-editor prefab mode snapshots the parent into a temporary .tour
    // and restores its session target/dirty state on return.
    std::string m_fullPrefabRequestedPath;
    std::string m_fullPrefabParentSnapshot;
    std::string m_fullPrefabParentTarget;
    std::string m_fullPrefabParentFilter;
    tour::ReferenceLayout m_fullPrefabParentReferences;
    std::vector<uint32_t> m_fullPrefabParentExpanded;
    int m_fullPrefabParentLayout = 0;
    int m_fullPrefabParentViewport = 0;
    bool m_focusPrefabTools = false;
    bool m_fullPrefabParentDirty = false;
    std::vector<EditorCam> m_fullPrefabParentCameras;
    std::vector<uint32_t> m_fullPrefabParentSelection;
    uint32_t m_fullPrefabParentSelected = UINT32_MAX;
    bool m_fullPrefabReturnRequested = false;
    bool m_fullPrefabReturnSave = false;
    bool m_fullPrefabDiscardConfirm = false;
    void ProcessFullPrefabNavigation();
    bool m_prefabRequestClose = false;
    bool m_showPrefabWindow = false;
    bool m_prefabDocked = true; // share the central stage with parent world
    tour::LinearPtr<tour::WorldRenderer> m_prefabRenderer;
    bool m_prefabRendererValid = false;
    bool m_prefabMsaa = false, m_prefabSmaa = false;
    bool m_prefabRendererRenderable = false;
    ImVec2 m_prefabRectMin{0, 0}, m_prefabRectMax{0, 0};
    ImVec2 m_prefabCanvasSize{0, 0};
    bool m_prefabRectFresh = false;
    // Non-destructive animation playback in the separate prefab world.
    bool m_prefabAnimationPreview = false;
    ClipTimeline m_prefabTimeline;
    // Accumulated shader clock for the prefab preview (the #423 refactor
    // moved world timing out of WorldRenderer::Tick; the preview now owns
    // its clock and publishes it via SetNextRenderTiming).
    float m_prefabShaderTime = 0.0f;
    tour::Clip m_prefabAnimationClip;
    std::string m_prefabAnimationSource;
    size_t m_prefabAnimationClusterIndex = 0;
    std::vector<glm::mat4> m_prefabAnimationRest;
    std::vector<uint32_t> m_posedJoints;
    bool m_followPreviewMotion = true;
    glm::vec3 m_previewBindCenter{0};
    void RestorePreviewJoints();
    void SamplePrefabAnimation();
    ImTextureID m_prefabTexture = 0, m_retiredPrefabTexture = 0;
    smvk::LogicalImageViewHandle m_prefabComposeLogical{};
    smvk::ImageViewHandle m_prefabComposePhysical{};
    void RequestOpenPrefab(const std::string& path);
    void RequestPrefabBeside(const std::string& path);
    bool LoadPrefabWorld(const std::string& path);
    void ClosePrefabWorld();
    void UpdatePrefabBoundary(float dt);
    void RenderPrefabLayer(smvk::Framebuffer& fb, smvk::Extent2D extent);
    void DrawPrefabWindow();
    tcp::Result OrientCamera(orientation::Target target,
                             int viewport,
                             orientation::Command command);
    bool DrawCameraCompass(orientation::Target target, int viewport, ImVec2 origin, ImVec2 size);
    void DrawPrefabImage(ImVec2 origin, ImVec2 size);
    void DropPrefabTexture(ImTextureID& texture);
    void SyncPrefabPreview();
    void RestorePrefabPreview();
    void CapturePrefabUndo();
    void PrefabUndo();
    void PrefabRedo();
    void RevertPrefab();
    bool SavePrefab();
    bool PrefabSetTRS(uint32_t node,
                      const glm::vec3& translation,
                      const glm::vec3& rotation,
                      const glm::vec3& scale);
    bool ParentHasTransformOverride(uint32_t node) const;

    // .statemachine authoring uses the shared graph canvas and keeps
    // its own document/undo history, separate from the .tour scene.
    StateMachineGraphEditor m_stateGraph;

    // ---- source scene ----
    // m_gltfPath is the scene identity (a local file path);
    // m_gltfHostPath is the resolved file used for loading and
    // fingerprinting (equal to m_gltfPath for local files).
    std::string m_gltfPath;
    std::string m_gltfHostPath;
    std::string m_pendingGltf; // CLI or UI open queued for a safe scene boundary
    bool m_worldBoundary = false;
    size_t m_theme = 0;
    bool m_palettePending = false;
    std::string m_prefsPath;   // Documents/tourmalineEditor/editor.prefs
    std::string m_dockIniPath; // Layout persistence, separate from .tour
    ImGuiID m_labelFontId = 0;
    // Scene id (the open scene's stem): names the gi/ bake files
    // the cooks/bakes write and the bake flows read back
    // (gi/<stem>.*, textures/cubemaps/<stem>.cubemanifest - see
    // SceneIdForHost and the cook/bake flows in editor_cook*).
    std::string SceneIdForHost() const;
    // ---- project (Unity/Unreal style; see editor_project.cpp) ----
    // A project folder owns the whole body of work: content/ sources,
    // paks/ cook outputs, gi/ bake files, and its OWN .tourmaline/
    // cache (the Unity Library/ equivalent: cache.db + assets.db GUID
    // directory + pak/ per-class paks — no global disk, without a project
    // the cache is off). Opening a project repoints the artifact
    // cache and the cook defaults at it;
    // importing copies an asset in with a UUID (.meta sidecar). Scenes and
    // references live project-bound: references record the asset
    // UUID + project-relative path, saves stay inside the project.
    std::string m_projectRoot; // normalized, has project.tourproj
    std::string m_projectName; // display name (marker or folder name)
    std::string m_projectGuid; // the marker's guid row — the PERSISTENT
                               // identity (empty when no project open)
    // Opens (or validates) <dir> as the project: closes the live
    // scene, repoints the artifact cache at <dir>/artifacts, persists.
    // False + log when <dir> has no project.tourproj marker.
    bool OpenProject(const std::string& dir);
    // Recent projects (prefs [projects] recentN, most recent first,
    // capped): the startup project dialog lists them.
    std::vector<std::string> m_recentProjects;
    void PushRecentProject(const std::string& dir); // dedupe + cap + save
    // THE BOOT PROJECT (the --project arg — REQUIRED): EditorLauncher
    // owns project selection (the old blocking in-editor modal is retired
    // with the split) and spawns the editor with its pick. Set from the
    // CLI before Run; Initialize opens it (a failed open fails the
    // launch — the editor cannot run project-less).
    std::string m_bootProject;
    tcp::Config m_tcpConfig;
    tcp::Endpoint m_tcp;
    uint64_t m_tcpScene = 1;
    struct SessionFeed {
        std::filesystem::path folder, captures;
        bool receive{}, failed{};
        uint64_t next{}, capture{}, scene{}, identity{};
    } m_sessionFeed;
    bool StartSessionFeed();
    void PublishPose(const EditCmd*);
    void PollSessionFeed();
    void StopSessionFeed(const char*);
    bool m_tcpActions = false;
    bool AcceptLiveInput(const tour::Event& e) override;
    uint64_t m_tcpOwner{};
    bool m_tcpInterrupt{};
    void SetTcpOwner(uint64_t owner);
    uint64_t m_projectGeneration{};
    AssetUpdates m_assetChanges;
    std::string m_assetUpdateGuid;
    double m_assetNoticeUntil{};
    void NotifyAssetChanged(const std::string& path,
                            AssetUpdates::Kind kind,
                            AssetUpdates::Source source,
                            uint64_t version,
                            uint64_t session = 0);
    tcp::Result TcpProject(const tcp::Action& a);
    struct ClipWork;
    std::future<std::shared_ptr<ClipWork>> m_tcpClip;
    const char* ResolveProjectClip(const tcp::Action& action, std::string& path);
    tcp::Result FinishProjectClip();
    tour::TerrainChannelView m_previewTerrainView = tour::TerrainChannelView::Material;
    // Valid only until the end of this frame on the editor thread.
    struct TcpPreview {
        smvk::ImageHandle image{};
        smvk::Extent2D extent{};
        ViewportRect viewport{};
        ViewMode mode{};
        uint64_t scene = 0;
    } m_tcpPreview;
    // The acquired flight retired an earlier camera. Tag it with that
    // submission's primary preview, even across a view or scale change.
    struct TcpGpuStamp {
        uint64_t scene = 0, frame = 0;
        ViewMode mode{};
        const char* profile = "helper";
        float scale = 1.f;
    };
    std::array<TcpGpuStamp, smvk::limits::MaxFramesInFlight> m_tcpGpuFlights{};
    TcpGpuStamp m_tcpGpuRetired{}, m_tcpGpuSnapshot{};
    std::vector<tcp::GpuPassInfo> m_tcpGpuPasses;
    void PumpTcp();
    tcp::Result RunTcpAction(const tcp::Action& action);
    const char* TcpStroke(const tcp::Action& action);
    tcp::Result TcpAnimation(const tcp::Action& action);
    tcp::Result TcpInspect(const tcp::Action& action);
    void ToolHistory(bool redo, Tool tool);
    tour::RunConfig m_runConfig;
    // Creates the project tree when the marker is missing, then opens
    // it (an existing project dir just opens).
    bool NewProjectOrOpen(const std::string& dir);
    // Copies a .gltf/.glb into the project's content/models/, opens
    // it (ENGINE representation ready: GPU world, streamed textures,
    // transcode cache) and targets the cook at the project's paks/.
    // Cooking the product .pak is a separate explicit step
    // (Ctrl+Shift+C) — as is Bake GI (on demand). False + log without
    // an open project, while cooking, or for foreign extensions.
    bool ImportAsset(const std::string& srcPath, bool openAfter = true);
    // THE MESH IMPORTER drive (editor side; see ImportAsset +
    // editor_project.cpp): glTF is IMPORT-ONLY — derive the .geometry
    // artifact family beside the source when stale (MeshArtifactStale),
    // return the .geometry path the session references. "" = failure
    // (logged; the caller must NOT open the glTF). Every .gltf session
    // entry (opens, tour-recorded sources, drops) lands here.
    // rederived (optional out): true when the stale gate actually
    // RE-DERIVED the artifact (false = current, no import ran) — the
    // watcher's geometry re-open flow keys on it (no re-derive = no
    // reload).
    std::string ImportMeshArtifactFor(const std::string& gltfPath,
                                      bool* rederived = nullptr,
                                      bool force = false);
    void ReimportAsset(const std::string& path);
    std::string CreateSceneAsset(const std::string& dir);
    std::string CreateAssetFolder(const std::string& dir);
    // Asset browser (the LEFT column's "Assets" tab — moved from the
    // bottom dock in the layout rework): a GRID directory
    // explorer of the project folder (Unity Project window style):
    // breadcrumb + Up navigation, folders first, SVG icons, registered
    // asset badges (green dot = assets.db GUID), double-click opens
    // scenes / enters folders, Import + Rescan in the header. No-op
    // without a project.
    void DrawAssetsPanel();
    // Browser navigation state: the browsed directory (absolute;
    // empty/invalid/out-of-project -> <root>/content at the next draw)
    // and the selected entry (absolute, "" = none).
    std::string m_assetsDir;
    // The selection: the PRIMARY (the last clicked — the single-flow
    // consumers: drag payloads, the header buttons) + the SET (the
    // multi-selection: plain click replaces it, ctrl toggles an entry,
    // shift adds the anchor..entry range over the display order).
    std::string m_assetsSel;
    std::vector<std::string> m_assetsSelSet;
    std::string m_assetsAnchor; // the shift-range anchor
    // Collection filter (0 = all/files, 1 = meshes, 2 = materials,
    // 3 = animations, 4 = GI bakes, 5 = lightmap cooks, 6 = GI volumes).
    // Cubemap and GI-cook artifacts are intentionally hidden; non-zero
    // filters list every visible asset of that kind
    // across the project's content tree (the glTF manifests for
    // meshes/materials/animations; the assetdb bake/cook rows
    // for the rest), not the directory listing.
    int m_assetsFilter = 0;
    ImGuiTextFilter m_assetSearch;
    std::string m_assetSearchDirectory;
    // Expanded glTF (absolute path): the browser shows its derived
    // assets (the manifest children) instead of the directory listing.
    // Empty = normal directory view. Unity-style: the glTF presents as
    // a FOLDER of its preprocessed assets.
    std::string m_assetsExpandGltf;
    // Cached collection-view derived-asset list. While a Meshes/Materials/
    // Animations filter is active the browser would otherwise recursively
    // scan the whole content tree for .gltf.meta and re-parse every
    // manifest EVERY FRAME (O(tree) filesystem + parse — the large-project
    // "everything slow" browser). Rebuilt only on a directory change or
    // every kAssetMetaScanRefreshFrames (~2s), so new files still surface
    // without the per-frame cost. Owned strings (NOT the frame arena).
    std::string m_assetsMetaScanDir;    // directory the cache covers
    uint64_t m_assetsMetaScanFrame = 0; // m_frameCounter when last rebuilt
    struct CachedAssetRow {
        std::string abs;  // derived asset absolute path
        std::string name; // display name (manifest name, else file)
        int kind = 0;     // smvk::assets::AssetKind
    };
    std::vector<CachedAssetRow> m_assetsMetaCache;
    // ---- SVG icon set (editor/icons/*.svg, rasterized once) ----
    // nanosvg -> premultiplied RGBA8 textures, each registered as an
    // ImGui user texture (ImGui_ImplVulkan_AddTexture) so the asset
    // browser grid can ImDrawList::AddImage them. A failed/missing
    // icon falls back to the drawn vector shapes (DrawAssetIcon).
    enum class IconType : int {
        Folder,
        Pak,
        Model,
        Scene,
        Texture,
        File,
        Light,
        Camera,
        Env,
        GI,
        Character,
        Skeleton,
        Animation,
        Timeline,
        Settings,
        ToolObject,
        ToolFace,
        ToolVertex,
        ToolFrame,
        ToolClear,
        ToolMove,
        ToolRotate,
        ToolScale,
        ToolTranspose,
        ToolLayout,
        ToolLighting,
        ToolTest,
        ToolProfile,
        Brush,
        BrushStroke,
        BrushPoints,
        BrushTrees,
        Material,
        SpriteSet,
        Particles,
        StateMachine,
        Terrain,
        Prefab,
        Spot,
        ToolSave,
        ToolUndo,
        ToolRedo,
        BrushInactive,
        TransposeInactive,
        Count
    };
    struct AssetGridEntry {
        std::string name, abs;
        bool dir = false;
        IconType icon{};
        bool gltf = false, back = false, dragMesh = false, dragMaterial = false;
        int vfilter = -1;
        bool textureSidecar = false;
    };
    struct AssetGridCache {
        std::string root, directory, expanded, search;
        int filter = -1;
        double checkAfter = 0;
        std::filesystem::file_time_type stamp{};
        std::vector<AssetGridEntry> directories, files;
        std::vector<const AssetGridEntry*> visible;
        bool hasBack = false;
    } m_assetGrid;
    struct IconTex {
        smvk::Holder<smvk::TextureHandle> tex; // keeps the image alive
        ImTextureID imgui = 0;                 // user texture id; 0 = shape fallback
    };
    IconTex m_icons[size_t(IconType::Count)];
    bool m_iconsReady = false;
    bool EnsureSvgIcons(); // rasterize + register (once; ImGui must be up)
    IconType IconTypeFor(const std::string& name, bool dir) const;
    // Fallback icon art (drawn shapes) when an SVG icon is unavailable.
    void DrawAssetIconFallback(ImDrawList* dl, const ImVec2& org, float size, IconType k) const;
    // Windows explorer /select reveal (no-op + log on failure).
    void RevealInExplorer(const std::string& absPath);
    // External DCC source link and on-demand source -> glTF build.
    void OpenAssetInDcc(const std::string& selected);
    void LinkAssetToDcc(const std::string& selected);
    void UnlinkAssetFromDcc(const std::string& selected);
    void PublishAssetFromDcc(const std::string& selected);
    bool m_dccPublishRunning = false;
    // MATERIAL ASSET drop (browser -> viewport): loads the .material
    // file, creates a cluster material (values + textures from its
    // refs, loaded from the files beside it) and assigns it to the
    // SELECTED subtree (undoable AssignMaterial). Nothing selected =
    // log + no-op.
    void AssignMaterialAsset(const std::string& assetPath);
    // COOKIE .texture import (spot-light inspector): the cookie ref's
    // .texture lands in cluster 0's pool NOW (the live view's light
    // build resolves it) + a textureAsset record rides the tour (the
    // cook replays it before the command list). Empty = nothing to
    // import; non-.texture paths are refused with a log (raw images are
    // not cluster-registered — import them as .texture first). No-op
    // during tour replay (the tour's records replay there).
    bool ImportCookieTexture(const std::string& cookieRef, bool refresh = false);
    void DrawFixtureCookie(uint32_t node);
    std::shared_ptr<FixtureCapture> m_fixtureCapture;
    void RecordFixtureCookie();
    void FinishFixtureCookie();
    void ReportCookie(std::string message);
    tour::LightCookieBake m_cookieDraft;
    std::optional<tour::LightCookieBake> m_cookieRequest;
    std::string m_cookieStatus;
    // GUID of a derived asset file (its glTF manifest entry; "" when
    // unknown). Scans the sibling .gltf.meta manifests.
    std::string DerivedAssetGuid(const std::string& assetPath);
    // Read-only inspector page for a browser-selected material/mesh
    // ASSET (view parameters only; edits happen on scenes). Draws into
    // the Inspector when m_assetsSel is a .material/.geometry file; empty
    // selection draws nothing.
    void DrawAssetReadonlyPage();
    void DrawAssetGenericPage(); // folders, text and binary fallback
    // IMPORTABLE-SOURCE page (a raw image selected in the browser, not
    // yet imported): probe + the "Import as .texture" button (the wrap
    // carries the import settings from here on).
    void DrawImportableTexturePage();
    // Asset inspection cache (loaded on selection change, never per
    // frame): the inspected file + its loaded content.
    // Generic previews are cached per selection and capped at 64 KiB.
    std::string m_assetGenericPath;
    BrowserFilePreview m_assetGenericPreview;
    // .tourAnim documents may exceed the generic 64 KiB text-preview cap.
    std::optional<tour::AnimDoc> m_animationInspectDoc;
    std::string m_animationInspectError;
    bool m_animationSourceChanged{};
    std::vector<std::string> m_animationInspectWarnings;
    int m_animationInspectClip = 0;
    std::string m_animationSourceText;
    struct CueDraft : ClipTimeline {
        int kind = 0;
        int selected = -1;
        char tag[256]{};
        std::string error;
    } m_cueDraft;
    std::map<std::string, CueChanges> m_cueEdits;
    bool LoadInspectedAnimation(bool discard = false);
    bool ValidCueSource() const;
    const char* EditClipTag(tcp::CueEdit action,
                            int index,
                            tour::CueKind kind,
                            std::string_view name);
    bool SaveCueChanges(const std::string& path);
    bool SaveAllCueChanges();
    bool CueEditsPending(const std::string& path) const;
    void DrawCueEditor(const tour::Clip& clip, int picked);
    void InspectClip(int index);
    void InspectCue(const tour::Clip& clip, int index);
    bool PrefabPlayingClip() const;
    void SyncClipTransport();
    bool StartPrefabAnimation(const tour::Clip& clip, bool graph);
    void StopPrefabAnimation();
    bool m_graphPose = false;
    int m_previewClipIndex = -1;
    std::string m_assetInspectPath;
    std::optional<smvk::assets::MaterialAsset> m_assetInspectMat;
    std::optional<smvk::assets::MeshAsset> m_assetInspectMesh;
    std::optional<smvk::cook::GiCookAsset> m_assetInspectGiCook;
    std::optional<smvk::cook::LightmapCookAsset> m_assetInspectLmCook;
    std::optional<smvk::cook::CubemapAsset> m_assetInspectCubemap;
    std::optional<smvk::cook::GivolumeAsset> m_assetInspectGivolume;
    // .texture asset page: the parsed asset + the probed SOURCE header
    // (read-only facts for KTX2 sources; LDR sources edit the settings).
    std::optional<smvk::assets::TextureAsset> m_assetInspectTex;
    TextureSourceInfo m_assetInspectTexInfo{};
    bool m_assetInspectTexInfoOk = false;
    // The copy+adopt half of ImportAsset (no scene switch, no cook
    // priming): copies a .gltf/.glb + companions into the project's
    // content/models/<stem>/, adopts its GUID (.meta sidecar + asset
    // db) and returns the in-project asset path ({} + log on failure).
    // The add-reference flow uses it to auto-import out-of-project
    // sources — scenes only ever reference in-project assets.
    std::string ImportAssetFile(const std::string& srcPath);
    // Cook-asset creation (INTERNAL: not in any menu — .gicook/.lmcook
    // are a consequence of baking, minted/updated per scene by
    // RecordBakeAssetsFromCook; this helper stays for programmatic use).
    // Writes a fresh UNBAKED manifest (<dir>/NewGiCook<N>.gicook
    // or NewLightmapCook<N>.lmcook — settings from the cook defaults,
    // scene seeded from the open scene when one exists, empty blob),
    // adopts its GUID (.meta sidecar + assetdb row kind gicook/lmcook),
    // selects it in the browser. Needs a project only (no open scene) —
    // like ImportAsset, unlike the scene-node Create entries. Returns
    // the new path ({} + log on failure).
    std::string CreateCookAsset(bool gi, const std::string& dir);
    // Typed GI product assets (content/gi/ folder): fresh UNBAKED
    // .cubemap / .givolume manifests, adopted into the registry
    // (assetdb kinds cubemap/givolume). No loose bake files — the bake
    // payload path rides blobPath inside the manifest.
    std::string CreateCubemapAsset(const std::string& dir);
    std::string CreateGivolumeAsset(const std::string& dir, uint32_t node = UINT32_MAX);
    // TEXTURE-ASSET creation (the Asset browser's New button + context
    // menu): copies the picked source image (png/jpg/jpeg/tga/bmp/ktx2)
    // into the browsed dir, writes <stem>.texture (import settings — see
    // smvk::assets::TextureAsset: colorSpace, format, mipLevels, filter,
    // wrap) + its .meta identity sidecar, adopts the GUID into the
    // assetdb (kind texture), selects it in the browser. Default
    // settings: sRGB, rgba8, full chain, linear/repeat — edit them in
    // the Inspector (KTX2 sources show colorSpace/format/mipLevels
    // READ-ONLY: the .ktx2 header pre-decided them; a jpg/png source
    // converts with them at the next import/cook). Returns the new path
    // ({} + log on failure).
    std::string CreateTextureAsset(const std::string& srcPath, const std::string& dir);
    // OS DRAG-AND-DROP (Windows Explorer -> the asset browser): the
    // backend-neutral hook (App::OnInputEvent override, below) collects
    // tour::EventType::FileDrop batches + the drop point (window coords);
    // DrawAssetsPanel routes them against its rect (the only drop target)
    // into HandleDroppedFiles — images become .texture assets in the
    // browsed dir, .gltf/.glb run the full import.
    void HandleDroppedFiles(const std::vector<std::string>& files);
    void OnInputEvent(const tour::Event& e) override;
    std::vector<std::string> m_pendingDropFiles;
    float m_pendingDropX = -1.0f; // < 0 = no pending drop
    float m_pendingDropY = -1.0f;
    // Cook-completion bookkeeping (PollCookProcess on a successful cook):
    // the cook's bake outputs become/refresh BAKE ASSETS tied to this
    // scene - the GiCook manifest (settings + any legacy world-record
    // result pointer) adopted into the project assetdb, the cubemap
    // capture-set manifest adopted when cubemaps baked - and the bake
    // GUID references land in the tour (m_bakeGiCookGuid /
    // m_bakeCubemapGuid, editorSet keys - every incremental tour save
    // carries them). No-op without a scene; logs what it recorded.
    void RecordBakeAssetsFromCook();
    // Artifact cache root (empty when no project is open). The project
    // owns its artifact cache: cache.db (processed-import registry)
    // + assets.db (GUID directory) + pak/ (per-class paks).
    std::string ProjectArtifactDir() const;
    // True when the absolute path lives inside the open project (false
    // without a project). References and scene saves require it.
    bool InProjectDir(const std::string& absPath) const;
    // Project-relative posix path ("content/models/...") for an
    // absolute path ({} when outside the project). Tour reference
    // -source slots carry this form — never absolute paths.
    std::string ProjectRelativePath(const std::string& absPath) const;
    // Records a project source file in the asset directory (reads the
    // sibling .meta, issuing + writing one when missing/invalid).
    // Silent for known assets; logs issuance. No-op without a project.
    void AdoptProjectAsset(const std::string& assetPath, const std::string& importer = "model");
    // Asset GUID for a source file (adopts first, so this issues the
    // sidecar on demand). "" without a project or for unknown files —
    // callers store it alongside the path (tour reference -guid) and
    // keep working path-only when empty.
    std::string ProjectAssetGuid(const std::string& assetPath);
    // Asset-browser delete: validates the targets (project containment,
    // not the open scene, planable) and opens the confirm modal. ONE
    // method, targets* + targetCount — the single delete is count 1;
    // the multi passes the selection set. The plans ride
    // m_assetsDeletePending (a vector; empty = no modal). The modal
    // draws + executes in DrawAssetDeleteModal (end of DrawAssetsPanel).
    void RequestAssetDelete(const std::string* targets, size_t targetCount);
    void DrawAssetDeleteModal();
    // Pending confirmed-delete plans (empty = no modal).
    std::vector<AssetDeletePlan> m_assetsDeletePending;
    // THE GENERIC DIALOG (the ONE modal mechanism — every confirm/prompt
    // rides it; the delete confirm is the first consumer): a REAL
    // BeginPopupModal behind a bool (DialogBegin owns the popup open/
    // close — the open + the begin sit on adjacent lines in it, the
    // same id stack by construction). One dialog at a time (the modal
    // contract).
    bool m_dialogUp = false;
    void DialogOpen();  // raise (idempotent)
    void DialogClose(); // drop (DialogBegin returns false after)
    bool DialogUp() const {
        return m_dialogUp;
    } // the modal cache feeds this
    // Opens + draws the centered modal. True while up (call DialogEnd
    // after the content; Cancel/confirm call DialogClose).
    bool DialogBegin(const char* title, const ImVec2& size);
    void DialogEnd();
    // The DEFERRED popup open: RequestAssetDelete records the plans from
    // deeper id stacks (the tile menu / the Delete key); the open fires
    // at the ##assets_root scope next to the modal's BeginPopupModal.
    bool m_assetsDeletePopupWanted = false;
    // <root>/paks/<stem>.pak (empty without a project/stem).
    std::string ProjectCookOutPak(const std::string& sceneStem) const;
    // Points the per-scene cook outputs (direct + dialog) at the
    // project when the user hasn't customized them.
    void PrimeProjectCookDefaults();
    static bool IsProjectDir(const std::string& dir);
    static std::string ReadProjectName(const std::string& dir);
    // The marker's guid row ("" when absent — OpenProject rejects those
    // with the recreate/re-init instructions; the pipeline's
    // Project::Open parses the same row).
    static std::string ReadProjectGuid(const std::string& dir);
    // ---- project artifact cache (no global disk) ----
    // The project OWNS its artifact cache (<root>/.tourmaline/: cache.db
    // SQLite registry + pak/ per-class paks + assets.db GUID
    // directory). There is no global/user registry: without a project
    // the cache is off (cooks/imports still work — the cache only
    // accelerates processing, never gates it).
    smvk::cache::CacheDb m_cacheDb;
    std::unique_ptr<smvk::cache::ArtifactStore> m_store; // null = cache off
    // Source-asset directory (GUID<->path over the project, Unity
    // SourceAssetDB analog). Open while a project is open with its
    // cache online; closed otherwise (global runs stay path-based).
    smvk::cache::AssetDatabase m_assetDb;
    AssetBrowserIndex m_assetIndex;
    picker::Browser m_assetPicker;
    std::optional<picker::Item> PickAsset(const char* label,
                                          picker::Type type,
                                          std::string_view current,
                                          bool clear = false,
                                          uint32_t selected = UINT32_MAX,
                                          uint32_t exclude = UINT32_MAX);
    std::string MaterialLabel(uint32_t slot) const;
    // ---- the project-scoped WATCHER (item 10's editor leg) -------
    // One FileWatcher over the project root (the ProjectDefault
    // policy + the editor's own output trees ignored: artifacts/,
    // gi/). Armed at OpenProject; the frame boundary (UpdateWysiwyg
    // Boundary) drains SETTLED changes and routes them through the
    // EXISTING selective funnels — never a per-frame project scan.
    // TOURMALINE_EDITOR_WATCH=0 disables.
    std::unique_ptr<EditorContentServer> m_contentServer;
    bool m_projectWatcherEnabled = true;
    // Arms (or re-arms) the watcher for the open project. EditorApp
    // side (editor_project.cpp).
    void ArmProjectWatcher();
    // Drains settled changes + routes them (the frame-boundary call;
    // cheap when nothing moved). Defined beside ArmProjectWatcher.
    void ConsumeWatchedProjectChanges();
    // ---- the item-16 legs (the watched-project live refresh) ------
    // The TEXTURE leg: an image source edited beside its .texture asset
    // re-imports with the importer's FORCE lane (a fresh pool entry +
    // handle under the SAME uri, the old row destroyed deferred) and
    // rewires every material slot off the old GLOBAL RHI index — the
    // per-frame pool->bindless remap publishes, NO scene reload. The
    // GEOMETRY leg: when the scene's OWN .gltf re-derived, the world
    // rebinds through QueueReference (the working document snapshot
    // PRESERVES unsaved edits — cameras/selection/dirty flag restored).
    // Both defined beside ConsumeWatchedProjectChanges.
    void LiveRefreshTextureAsset(const std::string& changedImagePath);
    // Material-slot rewire for the texture leg: every slot (in every
    // cluster's material pool) referencing the old GLOBAL RHI texture
    // pool index moves to the new one. NOT undoable (a live refresh,
    // not an authored edit — the tour's textureAsset record already
    // names the asset, and a reload/cook re-imports it fresh).
    void RewireTextureSlots(uint32_t oldRhiIndex, uint32_t newRhiIndex);
    // SourceGuidResolver over m_assetDb (source_import hook): tour
    // references carrying -guid resolve identity-first — moves/
    // renames heal through rescan + the .meta sidecars. Closed db
    // answers "" (path-only fallback, exactly the pre-GUID behavior).
    struct GuidResolverHook final : public SourceGuidResolver {
        EditorApp& app;
        explicit GuidResolverHook(EditorApp& a) : app(a) {}
        std::string PathForGuid(const std::string& guid) override;
    };
    GuidResolverHook m_guidResolver; // init: EditorApp ctor (holds *this)
    // source_import hook over the store (texture-transcode
    // acceleration; injected into every import path).
    std::unique_ptr<StoreArtifactCacheAdapter> m_texCacheAdapter;
    // Opens (creating when missing) the PROJECT's artifact dir +
    // cache.db. False when no project is open (cache stays off); the
    // editor runs fine without a db.
    bool OpenCacheDb();
    // Editor VFS: the overlay the registry class paks mount into.
    // ONLY registry ever mounts here — NEVER the release content tree:
    // editor -> release is one-way (forwards). The release pak
    // (content/paks) is a pure output; reading it back would feed
    // stale cooked content into authoring. The artifact store's
    // per-class paks mount as "registry-<class>" @20.
    smvk::OverlayVfs m_editorVfs;
    // Cook definition fingerprint (the scene artifact's cache "source"
    // key): the temp tour bytes with the volatile "//Last modified:"
    // header line stripped — deterministic per definition content.
    std::string m_cookDefHash;
    // ---- lightmap atlas inspection (.sglm, cook output) ----
    tour::SgLightmapAtlas m_sglm;
    std::string m_sglmPath;
    bool m_hasSglm = false;
    std::string m_sglmStatus = "no atlas loaded";
    char m_sglmBuf[512] = "";
    // ---- baked-irradiance GPU upload (App parity: 9 RGBA16F stream
    // layers, or the sglm v3 BC6H one-per-lobe textures)
    // Feeds FrameUniforms.lmLayers/lmLayerKind/lmEnabled for the F8 view;
    // released with the atlas (scene change / manual clear).
    smvk::Holder<smvk::TextureHandle> m_lmLayers[12];
    uint32_t m_lmLayerSlots[12] = {};
    uint32_t m_lmLayerKind = 0;
    bool m_lmGpu = false;
    void UploadSglmLayers();
    void ClearSglmLayers();
    // ---- importer data (see source_import's SourceImportImage): one row per
    // referenced image across the definition's imports (loaded AND failed),
    // collected by ApplySceneReferences. THE replacement for the old kept
    // tinygltf::Model: the path editor's texture rows + the live relink
    // read this, never a parsed glTF. Cleared with the world.
    std::vector<SourceImportImage> m_importImages;

    // ---- editor state ----
    // View modes are PER VIEWPORT (m_viewports[].viewMode; the F-keys
    // and View menu act on the ACTIVE one — UV views are panel types).
    SecondView m_secondView = SecondView::Off;
    GizmoMode m_gizmoMode = GizmoMode::Translate;
    // Object-only action-line alternative. The existing gizmo remains default.
    uint32_t m_transposeOwner = UINT32_MAX;
    glm::vec3 m_transposeA{0.0f}, m_transposeB{0.0f};
    // 0 idle, 1 reposition line, 2 object transform, 3 reposition tip, 4 draw a new line.
    int m_transposeDrag = 0; // 4 draws a new action line
    int m_transposeHandle = -1;
    glm::vec2 m_transposeMouseStart{0.0f};
    glm::vec3 m_transposeStartA{0.0f}, m_transposeStartB{0.0f};
    glm::vec3 m_transposeBaseT{0.0f}, m_transposeBaseR{0.0f}, m_transposeBaseS{1.0f};
    glm::mat4 m_transposeBaseMat{1.0f};
    // Q quick menu options: handle orientation (World default) +
    // pivot (Node origin default; BoundsCenter = the selection's
    // subtree AABB center).
    GizmoSpace m_gizmoSpace = GizmoSpace::World;
    GizmoPivot m_gizmoPivot = GizmoPivot::Node;
    // The gizmo's world pivot point per m_gizmoPivot (BoundsCenter
    // falls back to the node origin when the selection has no mesh
    // bounds). Valid while a selection exists.
    glm::vec3 GizmoPivotPoint();
    uint32_t m_selected = UINT32_MAX; // world node id (primary selection)
    // Deleted nodes (Maya delete, EditVerb::Delete): links dropped from
    // the live scene, ids kept (no renumbering). Drives the outliner
    // filter; undo/redo and tour replay add/remove entries in lockstep
    // with ExecDelete/ExecUndelete. Cleared with the world (import /
    // CloseScene reset it) and rebuilt by Delete commands at replay.
    std::unordered_set<uint32_t> m_deletedNodes;
    uint32_t m_revealNode = UINT32_MAX; // outliner reveal request (viewport pick)
    bool m_wireOverlay = true;
    bool m_uiMode = true; // false = fullscreen viewport (camera control)
    // The applied command prefix identifies the last explicit save until an
    // edit forks history or changes the document outside the command log.
    std::optional<size_t> m_tourSavedCursor = 0;
    bool TourDirty() const {
        return m_tourSavedCursor != m_historyCursor;
    }
    void SetTourDirty(bool dirty) {
        if (dirty)
            m_tourSavedCursor.reset();
        else
            m_tourSavedCursor = m_historyCursor;
    }
    // Only retire a recovery file that this document successfully replaced.
    std::string m_writtenRecovery;
    // Set by InvalidateBakeForEdit (the Do/PushDone/Undo/Redo precise path) so
    // AutosaveTour's coarse invalidate-all skips this edit — the direct
    // AutosaveTour sites (env/brush/overrides) still fall back to coarse.
    bool m_ddgiBakeEditHandled = false;
    // Shared scene-change journal (scene_multirepresentation RFC phase 2): the
    // editor owns it; producers append, providers read at their own cursor.
    tour::worldpartition::SceneChangeJournal m_sceneChanges{1024};
    uint64_t m_lightRevision = 0, m_previewLights = 0, m_lightTransforms = 0;
    uint64_t m_sceneChangeRevision = 0; // global monotonic sourceRevision seed
    bool m_showExitPrompt = false;      // Esc after unsaved scene changes
    bool m_discardOnExit = false;       // bypass automatic shutdown save on Discard
    std::string m_lastWindowTitle;      // change-detected SDL title cache
    void UpdateWindowTitle();           // "Tourmaline Editor — <scene> [*]"
    // True while the focused ImGui window sits inside the Placement Graph
    // window hierarchy (drawn last frame): ModalDelete defers to the
    // graph's own Del handler (node/wire removal) instead of the world
    // selection. Updated by DrawPlacementGraph, reset in DrawUI.
    bool m_imguiFocusInPlacementGraph = false;
    RayInspection m_raySettings;
    bool m_rayPanel{}, m_showHullPrompt{};
    // Keep the original payload key even after Save As or closing the panel.
    std::string m_pendingHullFile;
    bool AllowHullReplacement();
    const char* m_hullIssue{};
    const char* HullAction(tcp::Action::RayOp op);
    void SetRayInspection(const RayInspection* next);
    tcp::RayInspectionInfo RayInspectionStatus() const;
    void DrawRayInspection();
    bool m_showLightGizmos = true; // viewport markers for light nodes
#if defined(DS_DEBUG_VIZ)
    // Editor-session-only diagnostics: shared engine DS tile visualizers,
    // not part of the .tour authoring log. Off by default to avoid
    // instrumentation/read costs until explicitly requested.
    lighting::Report m_lightReport;
    void SetLightingMode(lighting::Mode mode);
    void DrawLightingReport();
    void DrawLightingLegend(ImDrawList* dl, const ViewportRect& rect);
    tour::DsDebugViz m_dsTileVizMode = tour::DsDebugViz::Off;
    bool m_dsTileVizOverlay = true;
    int m_dsTileVizCountCeil = 32;
    int m_dsTileVizLight = 0; // phase-1 sorted light index
#endif

    // ---- GI volume preview (LIGHTING mode, 'V' cycles; loaded
    // from the .cvmanifest next to the opened pak) ----
    // 0 = off, 1 = wireframe, 2 = wireframe + translucent fill.
    // Color-coded by PRIORITY (hue = priority * 0.13 mod 1) so stacked
    // override volumes read at a glance.
    // LIGHTING 'J' cycle: 0 off, 1 wireframe hull, 2 solid hull,
    // 3 baked probe dots (needs .givolumemanifest bake files),
    // 4 the PRE-BAKE 3D lattice (RecordGiProbeLatticePass - the
    // authored defs' would-be probe grids as instanced spheres; no
    // bake needed).
    int m_giVolumePreviewMode = 0;
    // The pre-bake lattice visual (Engine/Rendergraph/giprobe.h, mode 2:
    // flat color, no bake data touched) + its per-volume scratch tables
    // (rows re-uploaded every armed frame - authored volumes move/edit
    // live in the editor).
    smvk::giprobe::GiProbeVisual m_giProbeVisual{};
    smvk::Holder<smvk::BufferHandle> m_giProbeDraftBuf[8]{};
    uint64_t m_giProbeDraftBda[8] = {};
    void RecordGiProbeLatticePass(int vpIdx); // editor_render.cpp
    struct GiVolumePreview {
        std::string name; // bake file stem
        uint32_t priority = 0;
        glm::vec3 gridMin{0.0f}; // bake AABB (gridMin..gridMax)
        glm::vec3 gridMax{0.0f};
        glm::vec3 center{0.0f};                    // hull centroid (label anchor)
        std::vector<std::vector<glm::vec3>> polys; // convex hull polygons
        // Probe-grid preview data ("Probes" cycle mode): a strided
        // sub-lattice of the dense grid with per-sample bake state —
        // zero/invalid voxels (solid interiors, no capture support) are
        // the coverage answer the mode exists to show. sampleState is
        // z-major over ceil(dims/step) samples; 1 = any nonzero lobe.
        // sampleLum carries the per-sample SG value (the sum of the 9
        // lobe luminances — the same scalar the [CV] coeffs readout
        // uses) so the octahedra markers can be colored BY the baked
        // radiance: leaks read as bright octahedra through walls at a
        // glance. sampleLumMax normalizes the ramp.
        uint32_t sampleStep[3] = {1, 1, 1};
        uint32_t sampleCount[3] = {0, 0, 0};
        float probeSpacing = 0.5f; // vol.spacing (sample pos = gridMin + i*step*spacing)
        std::vector<uint8_t> sampleState;
        std::vector<float> sampleLum;
        float sampleLumMax = 1e-6f;
        uint64_t voxTotal = 0;   // full-volume voxel count
        uint64_t voxNonzero = 0; // voxels carrying any nonzero lobe
    };
    std::vector<GiVolumePreview> m_giVolumePreviews;
    // The editor's injected per-volume content paths in the source
    // cluster; discarded on rebake/reopen (the registry resolves bytes).
    std::vector<std::string> m_editorGiInjectedPaths;
    void DrawGiVolumePreviewOverlay(ImDrawList* dl); // editor_viewports.cpp
    // Capture balls + App-parity probe overlay (editor_viewports.cpp,
    // viewport layer, LIGHTING mode only): the scene's LOADED probe
    // rows (the cubemap bake manifest - see CubemapProbeRowsFromFile)
    // drawn exactly like the App's probe-location overlay (dot + C<idx>
    // + influence/fade rings, camera-distance colored), plus black balls
    // for authored pins with no loaded probe behind them ("nothing
    // rendered here yet"). Honors m_showProbeOverlay (loaded rows) and
    // m_showCubemapGizmos (pins); m_showProbeOctahedra swaps the dot for
    // a shaded octahedron marker (same rows, same colors).
    void DrawCaptureBallOverlay(ImDrawList* dl);
    // One loaded probe row (the bake manifest's placement half).
    struct CubemapProbeRow {
        glm::vec3 center{0.0f};
        float influence = 0.0f; // full-weight radius (m)
        float fade = 0.0f;      // fade extent past influence (m)
    };
    // Loaded probe rows parsed straight from the scene's cubemap bake
    // manifest (gi/cubemaps/<stem>.cubemanifest - the same file the
    // renderer loads at runtime), read under the project root first, then
    // the bundled content tree. Empty (no manifest / no scene) = no
    // loaded probes: the census reads all pins unbaked and the overlay
    // draws the authored pins only.
    bool CubemapProbeRowsFromFile(std::vector<CubemapProbeRow>& out) const;
    // Baked/unbaked census for the authored pins (overlay + cook dialog
    // share it): pins within kCaptureBakeMatchM of a loaded probe
    // count as baked. No probes = 0 baked.
    static constexpr float kCaptureBakeMatchM = 2.0f;
    void CaptureBakeState(size_t& bakedOut, size_t& totalOut);
    // ---- octree PRECOOK visualization (GI authoring overlay) ----
    // Fast authored overlay (no baker run): the world-field bounds tile
    // grid + authored GI volume boxes (capture balls ride the dedicated
    // DrawCaptureBallOverlay above so the two never double up).
    // Tiles split the scene AABB at the root-brick size; every tile
    // starts dirty, a bake cleans them, any scene edit dirties them
    // again (partial-update model: only dirty tiles need rebaking).
    // "Update" recomputes the grid; "auto" recomputes on scene change
    // and capture clicks select + refresh when auto is on.
    bool m_octreePreviewOn = false;
    bool m_octreeAutoUpdate = false;
    float m_octreeTileSize = 8.0f; // root-brick size (m)
    struct OctreeTile {
        glm::vec3 mn{0.0f};
        glm::vec3 mx{0.0f};
        bool dirty = true;
    };
    std::vector<OctreeTile> m_octreeTiles;
    glm::vec3 m_octreeMn{0.0f};
    glm::vec3 m_octreeMx{0.0f};
    void UpdateOctreePreview();                    // recompute tiles from the live scene
    void DrawOctreePreviewOverlay(ImDrawList* dl); // wire tiles + world bounds
    void MarkOctreeDirty();                        // scene edit -> all tiles dirty
    // ---- bake-DENSITY visualization (LIGHTING GI authoring overlays) ----
    // The density view answering "do the bake density settings fit the
    // scene" WITHOUT baking: the cubemap probe set the current cook
    // settings would place (octree placement, or the 8 m grid mirror
    // when the octree is off - same code + same BVH occlusion as the
    // cooker). Draws in the viewport window (no depth
    // test, like the App's probe overlays). Refresh is MANUAL (GI panel
    // buttons, same contract as "Update precook") plus auto-refresh when
    // the mode is toggled on with an empty cache. (The baked .sggi
    // lattice twin is retired with the octree.)
    bool m_cubemapDensityOn = false;
    struct CubemapDensityProbe {
        glm::vec3 center{0.0f};
        float influence = 10.0f; // full-weight radius (m)
        float fade = 0.0f;       // fade extent past influence (m)
        uint32_t depth = 0;      // octree emitting depth (grid = 0)
    };
    std::vector<CubemapDensityProbe> m_cubemapDensity; // prediction cache
    tour::TriangleBvh m_cubemapDensityBvh;             // occlusion source (empty = no cull)
    std::string m_cubemapDensityInfo;                  // one-line status for the GI panel
    std::string m_cubemapDensityScene;                 // scene stem the cache was built for
    void RefreshCubemapDensity();                      // rebuild BVH + placement from m_cook
    // (The SGGI density overlay — m_sggiDensity, RefreshSggiDensity, the
    // loaded .sggi lattice dots — is RETIRED with the octree: stage 3 of
    // the octree retirement. Cubemap density above is the live half.)
    void DrawBakeDensityOverlay(ImDrawList* dl); // viewport markers + captions
    bool m_wireframeAll = false;                 // Z: whole-scene wireframe (wire program)
    int m_debugMeshletMode = 0;                  // F3 color mode: 0 random, 1 cone heat
    // ---- dockable editor workspace -----------------------------------
    // ImGui owns user positioning/tabbing. The Vulkan renderer reads the
    // last completed Viewport client rectangle (one-frame drag latency).
    // No authored-scene or asset content is affected by workspace layout.
    ViewportRect m_dockViewportRect{};
    bool m_dockViewportVisible = false;
    bool m_dockViewportHovered = false;
    bool m_dockViewportDragCaptured = false; // keep orbit/pan ownership until release
    bool m_dockResetRequested = false;
    ImVec2 m_lastDockSize{};
    // Each dock tool has a close button; View > Panels can reopen it.
    bool m_showViewportPanel = true;
    bool m_showWorldMapPanel = true;
    bool m_showLeftSide = true, m_showRightSide = true;
    bool MapChannels() const {
        return m_showWorldMapPanel && m_worldMapVisible && m_ecotopes.mapActive();
    }
    bool SceneMapBrush() const {
        return m_showWorldMapPanel && m_worldMapVisible && !m_ecotopes.mapActive() &&
               m_map.tool == tour::worldmap::Tool::Sculpt;
    }
    bool ChannelHistory() const {
        if (m_uiMode && m_showWorldMapPanel && m_worldMapVisible)
            return m_ecotopes.mapActive();
        return m_tool == Tool::Channels && m_ecotopes.bound(m_landscape.directory);
    }
    void ShowBrushInspector();
    void SelectMapSource(bool channels);
    tour::worldmap::Command m_mapCommand = tour::worldmap::Command::None;
    std::string m_mapReadout;
    bool m_mapHasTerrain = false;
    void DrawWorldChannels();
    bool m_showIntersectionToolsPanel = false;
    uint32_t m_worldMapGroup = UINT32_MAX;
    tour::worldmap::State m_map;
    ecotope::Panel m_ecotopes;
    bool m_focusWorldMap = false, m_worldMapVisible = false;
    void ModalWorldMap();
    bool m_mapPainting = false, m_mapSceneFocused = false;
    void FinishMapStroke();
    void DrawWorldMapPanel();
    bool m_showOutlinerPanel = true;
    // The Reference panel does NOT autostart: it used to open as a
    // FLOATING window over the viewport stage on every boot (the default
    // dock builder never assigned it a node, so it covered the scene).
    // View > Panels reopens it - docked into the right column (the
    // default builder's "Reference" assignment in FinalizePending).
    bool m_showReferencePanel = false;
    bool m_showAssetsPanel = true;
    bool m_showConsolePanel = true;
    bool m_showOverridesPanel = true;
    bool m_showInspectorPanel = true;
    bool m_showRenderSettingsPanel = false; // Options window (Rendering/Workspace)
    bool m_showMaterialPanel = true;
    // ---- ground grid + snapping (gizmo) ----
    bool m_showGrid = true;
    float m_gridSize = 1.0f;    // cell size in meters (snap step too)
    uint32_t m_gridExtent = 40; // half-extent in cells (both axes)
    // Gizmo screen-size factor (fraction of the camera distance).
    float m_gizmoScale = 0.07f; // default: half the original 0.14
    // Shift-drag snapping: translate steps to m_gridSize, rotate to
    // m_snapRotateDeg, scale to m_snapScaleStep.
    float m_snapRotateDeg = 15.0f;
    float m_snapScaleStep = 0.1f;
    // ---- material focus (Inspector navigation) ----
    // When set, the Inspector shows a MATERIAL EDITOR page for this
    // world material (layers included) instead of the node page;
    // m_materialTrail is the back-stack ("travel between inspectors").
    uint32_t m_materialFocus = UINT32_MAX;
    std::vector<uint32_t> m_materialTrail;
    // Central viewport rect this frame (single layout; the quad layout
    // fills m_viewports[].rect — m_vp stays == m_viewports[active].rect).
    ViewportRect m_vp{};
    // Menu-bar height, cached from the last ImGui frame (ComputeViewportRect
    // runs BEFORE ImGui::NewFrame, where querying ImGui is illegal).
    float m_menuH = 19.0f;

    // ---- sun/ambient (viewport lighting) ----
    // ---- viewport lighting (see tour::SceneEnv: the live values live in the
    // scene — CurrentEnv() reads the default block or the selected node
    // block; RebuildCookedLights seeds the scene default from the cooked
    // directional sun when the scene has one, else the defaults stand in).
    // ---- cooked scene lights (KHR punctual, glTF import or pak) ----
    // First directional wins as the viewport sun (App parity). Aim is the
    // node's G*(0,0,-1): the glTF -Z convention — raw locals (the
    // coordFix basis rides the imported chain's top node; see
    // GltfPunctualAimAxis). Live Lit renders dynamic local lights.
    // Positioning views use the sun or a simplified material.
    bool m_hasCookedSun = false;
    std::string m_cookedSunName;
    uint32_t m_cookedDirs = 0, m_cookedPoints = 0, m_cookedSpots = 0;
    uint32_t m_cookedStaticSkipped = 0;
    void RebuildCookedLights(); // + seeds the scene default's sun from the sun
    const ::tour::SceneLight* FindNodeLight(
        uint32_t node,
        glm::vec3* outAimWs = nullptr) const; // + world aim for dir/spot
    // Definition for a camera node (null when the node has none).
    // Resolves through world cameraLocations -> cluster cameras pool.
    const ::tour::SceneCamera* FindNodeCamera(uint32_t node) const;

    // ---- shading resources ----
    // Frame ring holds one slice PER (flight, viewport): frameUniforms is
    // sized frames * kMaxViewports * sizeof(Frame); each viewport's addr
    // is stored in m_viewports[i].frameAddr.
    smvk::Holder<smvk::BufferHandle>
        m_frameUniforms; // ring: frames * kMaxViewports * sizeof(Frame)
    smvk::Holder<smvk::BufferHandle> m_insetFrameUniforms; // second viewport (strip aspect)
    uint64_t m_lastInsetFrameAddr = 0;                     // current flight's inset slice
    // FramePSHot hot slab (the FS reads it UN-GATED at the top of mainPS via
    // FrameUniforms::frameHot — default_lit_body.hlsli:354): the lit FS
    // dereferences the BDA before anything else, so every frame uniform the
    // editor uploads MUST carry a valid slab address — a zero-init frame
    // left it null and the first world-drawing frame took the device down
    // with an MMU read at 0x0 (Aftermath-confirmed). Mirrors the App
    // renderer's m_resources.frameHot (see UpdateFrameUniforms).
    smvk::Holder<smvk::BufferHandle>
        m_frameHotBuf; // ring: frames * kMaxViewports * sizeof(FramePSHot)
    smvk::Holder<smvk::BufferHandle>
        m_materialsBuf; // ring: frames * renderer::limits::MaxMaterials
    tour::Materials m_editorMaterialRows{};
    std::array<bool, smvk::limits::MaxFramesInFlight> m_editorMaterialFull{};
    const tour::World* m_editorMaterialWorld = nullptr;
    smvk::Holder<smvk::BufferHandle>
        m_lightsBuf; // ring: frames * renderer::limits::MaxSimultaneousLights
    smvk::Holder<smvk::BufferHandle> m_cascadeBuf; // ring: frames * GpuDirDesc
    smvk::Holder<smvk::ShaderModuleHandle> m_vsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_unlitFsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_litFsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_wireFsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_uv0FsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_uv1FsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_vcolorFsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_bakedFsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_flatUv0VsModule; // Flat UV views
    smvk::Holder<smvk::ShaderModuleHandle> m_flatUv0FsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_flatUv1VsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_flatUv1FsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_flatUvCoordFsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_lineVsModule;
    smvk::Holder<smvk::ShaderModuleHandle> m_lineFsModule;
    smvk::ShaderProgram m_unlitProgram{};
    smvk::ShaderProgram m_litProgram{};
    smvk::ShaderProgram m_uv0Program{};         // UV0 debug (falls back to Lit)
    smvk::ShaderProgram m_uv1Program{};         // lightmap-UV debug (falls back to Lit)
    smvk::ShaderProgram m_vcolorProgram{};      // vertex-color debug (falls back to Lit)
    smvk::ShaderProgram m_bakedProgram{};       // baked-irradiance debug (falls back to Lit)
    smvk::ShaderProgram m_flatUv0Program{};     // Flat UV: uvflat0.vert + uvflat0.frag
    smvk::ShaderProgram m_flatUv1Program{};     // Flat UV: uvflat1.vert + uvflat1.frag
    smvk::ShaderProgram m_flatUvCoordProgram{}; // export only: uvflat1.vert + uvflat1uv.frag
    smvk::ShaderProgram m_wireProgram{};        // selected highlight overlay
    smvk::ShaderProgram m_lineProgram{};        // gizmo/AABB lines
    smvk::DepthTarget m_depth{};
    bool m_depthSampleReady = false;
    // Preview HDR + tonemapper (the "washed out colors" fix): the editor
    // used to write the tonemap-chain shaders' RAW output straight to the
    // LDR swapchain - the lit body emits raw-lux HDR radiance (sun 10000
    // lux -> albedo*E/pi is ~3x albedo), so everything above 1.0 crushed
    // to flat white; and the 1/exposure-pre-scaled debug views (unlit/uv/
    // vertexcolor/wire, see their shader headers) would crush to black
    // the moment frame.exposure left 1.0. The preview now runs the App's
    // display chain: the scene passes write a shared FULL-WINDOW HDR at
    // the SAME offset/extent/depth rect discipline as the direct path
    // (the gizmo grid keeps its depth-tested occlusion against the scene
    // depth), a full-window clear pass blacks it (UV-shell gaps never
    // show a shrunken viewport's stale rect), then ONE TONEMAP LAYER PER
    // VIEWPORT RECT resolves it to the swap (the nvapp element-layer
    // pattern: AddTonemapPass offset/extent + Load + the srcUv sub-rect
    // window). Exposure: the authored MANUAL value (the App meters +
    // adapts at runtime - it seeds its adaptation from the same number -
    // the preview can't meter); operator: the authored tonemapMode.
    // Baked + the UV window canvas keep their own Reinhard + gamma
    // mapping and stay direct. Creation failure (HDR or tonemap SPVs)
    // falls back to the old direct write (washed out, never dead).
    smvk::HdrTarget m_sceneHdr{};
    smvk::Tonemapper m_previewTonemap{};
    std::vector<smvk::LogicalImageViewHandle> m_swapViews;
    uint32_t m_flightCount = 0;
    tour::FrameUniforms m_lastFrame{}; // CPU copy for gizmo/pick math
    glm::mat4 m_lastViewProj{1.0f};

    // per-frame upload caches
    uint64_t m_frameCounter = 0;

    // ---- gizmo drag state ----
    bool m_gizmoDragging = false;
    int m_gizmoAxis = -1; // 0/1/2 = X/Y/Z axes; 3/4/5 = YZ/XZ/XY planes
                          // (translate/scale two-axis handles); 6 =
                          // rotate arcball, 7 = free move or uniform scale
    glm::vec3 m_dragGrabPoint{0.0f};
    glm::vec3 m_dragNodeOrigin{0.0f};
    std::vector<gizmo::Snapshot> m_dragRoots;
    glm::mat3 m_dragParent{1.f};
    glm::quat m_dragParentRotation{1.f, 0.f, 0.f, 0.f};
    glm::vec3 m_dragBaseT{}, m_dragBaseR{};
    bool BeginTransformSelection(glm::vec3 pivot, bool primaryOnly);
    bool PreviewTransformSelection(GizmoMode mode, glm::vec3 value, glm::quat rotation);
    bool ApplyPendingTransforms();
    const char* TerrainContact(uint32_t node,
                               GroundOptions options,
                               ContactBudget& budget,
                               glm::vec3& point,
                               float& height,
                               float* span = nullptr,
                               glm::vec3* normal = nullptr) const;
    const char* SnapToTerrain(GroundOptions options, float clearance, float embedPercent);
    bool m_snapRawField = false;
    float m_terrainClearance = 0.f;
    float m_terrainEmbedPercent = 0.f;
    void FinishTransformSelection(GizmoMode mode);
    void CancelTransformSelection();
    glm::vec3 m_dragPlaneN{0.0f, 1.0f, 0.0f};
    glm::vec2 m_dragCursor{}; // last processed viewport sample, including button release
    bool m_dragSnap = false;
    float m_dragLastX = 0.0f;
    float m_dragLastY = 0.0f;                     // arcball previous mouse (viewport-local)
    glm::quat m_dragArcQ{1.0f, 0.0f, 0.0f, 0.0f}; // arcball accumulator
    float m_dragBaseAngle = 0.0f;                 // accumulated rotate radians
    float m_dragStartDist = 1.0f;
    // Gizmo/AABB line upload buffer.
    smvk::Holder<smvk::BufferHandle> m_gizmoLines{};
    uint32_t m_gizmoLinesCap = 0;

    // ---- Static record functions (compiled render graph ABI) ----
    struct GizmoRange {
        uint32_t first = 0, count = 0;
        glm::vec4 color{1.0f};
        bool depthTest = false;
    };
    struct GizmoFrame {
        std::span<const GizmoRange> ranges;
        glm::mat4 vpViewProj{1.0f};
    };
    static void RecordGizmo(smvk::CommandBuffer&, const smvk::FrameContext&, const smvk::PassData&);
    struct LmExportFrame {
        tour::IRenderer::PushConstants pc{};
        bool drawWires = false;
    };
    static void RecordLmExport(smvk::CommandBuffer&,
                               const smvk::FrameContext&,
                               const smvk::PassData&);
    struct MainPassFrame {
        uint64_t lightGround{};
        bool clay{};
        const std::vector<uint32_t>* draws = nullptr;
        tour::IRenderer::PushConstants pc{};
        bool selectedWireOverlay = false;
        bool bakedOnly = false;
        bool uvDbg = false;
        ViewMode mode = ViewMode::Lit;
    };
    static void RecordMainDraw(smvk::CommandBuffer&,
                               const smvk::FrameContext&,
                               const smvk::PassData&);
    struct InsetFrame {
        tour::IRenderer::PushConstants pc{};
    };
    static void RecordInset(smvk::CommandBuffer&, const smvk::FrameContext&, const smvk::PassData&);
    static void RecordTrianglePreview(smvk::CommandBuffer&,
                                      const smvk::FrameContext&,
                                      const smvk::PassData&);
    // ---- imgui ----
    tour::LinearPtr<smvk::ImGuiOverlay> m_imgui{};

    // ---- texture streaming (cheap initial mips, distance demand upgrades) ----
    // Streaming: tail-resident uploads upgraded by camera-distance demand
    // (handle-based requests: material slots are RHI pool indices, which
    // only coincide with bindless slots by creation order, so the editor
    // never keys demand by slot). Coarse: same streamer, no demand, the
    // floor decays to the single coarsest mip (flat average-color look,
    // useful for perf/bake-geometry checks). Full: no streamer at all,
    // full-resident uploads (reimport on switch).
    enum class TexMode : int {
        Streaming = 0,
        Coarse = 1,
        Full = 2,
    };
    TexMode m_texMode = TexMode::Streaming;
    tour::LinearPtr<tour::TextureStreamer> m_textureStreamer;
    bool m_textureStreamingEnabled = true;
    TextureDemand m_textureDemand;
    // RHI pool index (what MaterialValues::textures stores) -> live RHI
    // handle for demand requests. Rebuilt on every scene load; empty for
    // pak scenes (full-resident, no streamer).
    std::unordered_map<uint32_t, smvk::TextureHandle> m_texHandleBySlot;
    // RHI pool index -> bindless descriptor slot for the GPU material
    // upload. The shader indexes textures[] by bindless slot, but
    // materials store pool indices (equal only by creation-order luck),
    // so the editor remaps at upload and logs any divergence.
    std::unordered_map<uint32_t, uint32_t> m_bindlessBySlot;
    void RebuildTexHandleMap();
    bool ApplyTexMode();      // switch mode (Full reimports the scene)
    void DrawTexturePanel();  // mode switch + residency stats + dump
    void DumpStreamerStats(); // entry table to the console

    // ---- cook ----
    CookSettings m_cook{};
    console::History m_console;
    std::string m_consoleSnapshot;
    bool m_consoleSelecting = false;
    bool m_cookRunning = false;
    bool m_bakeRunning = false; // on-demand GiBaker worker (see above)
    // Cook/bake job result: the stage-exit tail (self-describing
    // failures) + the tour's fresh giAsset records (stage 1's bake
    // stamped them into the SNAPSHOT tour; the job reads them back so
    // the live-doc mirror follows without re-deriving — the bake owner
    // is the one source of the records).
    struct CookResult {
        bool ok = false;
        std::string log;
        std::vector<tour::GiAssetCmd> giAssets;
    };
    // EDITOR-ONLY job backend (see editor_fibers.h; the class keeps its
    // historical FiberBackend name): the single lane for all off-main-
    // thread sync work (the cook/bake workers below; started in
    // Initialize, pumped per frame, stopped in Shutdown BEFORE any state
    // a completion callback would touch). Plain std::thread workers —
    // nothing links Boost anymore.
    editor::FiberBackend m_fibers{};
    // Definition fingerprint the last Bake GI ran for (empty = never
    // baked this session): a cook that moves past it leaves the bakes
    // stale — the cook dialog's freshness readout says so (rebake to
    // refresh the live view's GI).
    std::string m_giBakedHash;
    // Fingerprint of the definition being baked (adopted as
    // m_giBakedHash at BakeGI completion).
    std::string m_giBakePendingHash;
    // Live cook pipe: the async worker pushes one entry per output line
    // (mutex-guarded); PollCookProcess drains it on the main thread so
    // the Console shows progress while the cook runs instead of one
    // dump at completion. Shared-ownership: the worker captures the
    // feed by value so it never dangles if the EditorApp dies mid-cook.
    struct CookFeed {
        std::mutex mutex;
        std::vector<std::string> lines;
        // Last few tool::err lines (bounded; the line sink tags them):
        // the completion handler folds them into the final failure
        // message so "Cook FAILED" names the failing stage, its exit
        // code AND the actual tool error — the console's tail can
        // scroll away or get trimmed out of a pasted excerpt.
        std::vector<std::string> errLines;
    };
    std::shared_ptr<CookFeed> m_cookFeed;
    std::shared_ptr<CookFeed> m_bakeFeed; // Bake-GI live feed (see above)
    // ---- blocking modal task window (cook / bake / publish) ----
    // Long subprocesses run on worker threads with a mutex-guarded line
    // feed (CookFeed); the completion lands through the Poll* pumps on
    // the main thread. This window is the SINGLE progress surface for
    // all of them: a blocking modal popup (viewport mouse is eaten by
    // the modal itself, keyboard shortcuts by the TaskWindowBlocking
    // gate in UpdateModalInput) with the live stage, a progress bar and
    // a scrolling detail log. Background-capable tasks can hide the popup
    // while their worker continues; project export must remain modal.
    struct ModalTaskWindow {
        bool wantOpen = false;       // a task owns the popup (armed/running/done)
        bool inBackground = false;   // user sent it behind; worker continues
        bool allowBackground = true; // false for non-cancellable project builds
        bool opened = false;         // OpenPopup consumed (re-armed on reopen)
        std::string popupId = "TaskProgress";
        std::string title;              // header, e.g. "Bake GI"
        std::string stage;              // current stage line
        float progress = -1.0f;         // <0 indeterminate, else 0..1 fraction
        std::vector<std::string> lines; // detail tail (capped below)
        bool done = false;              // process finished (success or failure)
        bool ok = false;                // result flag
        std::string result;             // one-line result for the footer
        std::string logPath;            // flushed per-job log (if writable)
    };
    ModalTaskWindow m_taskWindow;
    // True while the task popup blocks the UI (armed or up, not
    // backgrounded, result not yet acknowledged): keyboard dispatch and
    // top-bar actions consult this.
    bool TaskWindowBlocking() const {
        return m_taskWindow.wantOpen && !m_taskWindow.inBackground;
    }
    void TaskWindowBegin(const std::string& title,
                         const std::string& stage,
                         bool allowBackground = true);
    void TaskWindowPush(const std::string& line); // detail log (capped)
    void TaskWindowStage(const std::string& stage, float progress = -1.0f);
    void TaskWindowFinish(bool ok, const std::string& result);
    void ReopenTaskWindow(); // background -> foreground (top-bar button)
    void DrawTaskWindow();   // blocking modal popup (DrawMenuBar tail)
    // ---- cubemap capture face strip (cook dialog) ----
    // Live KTX2 face previews: while a cubemap cook runs, finished
    // captures appear here as tonemapped face strips (parsed from the
    // loose bake files, never PNG); with no cook running the strip shows
    // the last-baked set. Manifest-independent (single captures show).
    struct CubeFaceView {
        std::string name;    // capture name (<base>[_N])
        std::string ktxPath; // host path of the loose bake file
        std::filesystem::file_time_type mtime{};
        bool hasMtime = false;
        smvk::Holder<smvk::TextureHandle> tex; // strip texture (6 faces)
        ImTextureID imgui = 0;                 // backend binding; 0 = none
        int faceSize = 0;                      // face width px (strip is 6x wide)
    };
    std::vector<CubeFaceView> m_cubeFaces{};
    uint32_t m_cubeFaceSampler = UINT32_MAX; // preview sampler (created once)
    uint64_t m_cubeFacePollFrame = 0;        // throttle: scan every N frames
    // Cubemap progress (parsed from [CUBE] lines while a cubemap cook
    // runs; -1 = unknown total). Drives TaskWindowStage fractions.
    int m_cubeTotal = -1;
    int m_cubeDone = 0;
    bool m_cubeRunActive = false;
    void PollCubeFaces();     // scan bake files, load new/changed via libktx
    void DropCubeFaces();     // release textures + bindings (new cook, shutdown)
    void DrawCubeFaceStrip(); // cook dialog section (see editor_ui.cpp)
    void CookCubemapsNow();   // cubemap-only quick bake (skips GiBaker)
    // Bake-file roots + capture base for the strip scan (mirrors the
    // manifest reader roots and the completion adopter base).
    bool CubeWatchSpec(std::string& dirOut, std::string& baseOut) const;
    // ---- ui state ----
    char m_filterBuf[128] = "";
    // The Render tab's finished-edit edge (DrawRenderSettingsPanel):
    // true while the look soup is changing frame to frame (a drag or a
    // toggle); the first settled frame autosaves ONCE.
    bool m_renderLookEditing = false;
    // THE VERB TOAST (the command feedback over the view panels): Do()
    // records the verb's friendly label + a timestamp; DrawUI paints a
    // small fading chip centered over the ACTIVE viewport's rect (~1.6s,
    // the last 0.4 fades). Minimal by design — the action's name, not a
    // dialog.
    std::string m_verbToast;
    float m_verbToastAge = -1.0f; // -1 = none; seconds since the verb
    void ShowVerbToast(const EditCmd& c);
    void DrawVerbToast();
    // ---- ENGINE REFERENCE SCENE RENDERER (editor_reference.cpp) ----
    // Live-world snapshot is extracted synchronously; TinyBVH BVH build and
    // camera sampling run off the UI thread. A finished frame is saved as
    // a PNG plus a scene-linear HDR PFM. The cache is a normal asset-sidecar
    // image, displayed with AssetSidecarThumb in the Reference dock window.
    std::future<tour::ReferenceImage> m_referenceJob;
    std::atomic_bool m_referenceCancel{false};
    std::atomic<uint32_t> m_referenceRows{0};
    bool m_referenceRunning = false;
    bool m_referenceHaveImage = false;
    int m_referenceResolution = 256;
    int m_referenceSpp = 32;
    int m_referenceBounces = 3;
    float m_referenceExposure = 0.001f;
    float m_referenceJobExposure = 0.001f;
    std::string m_referencePath;
    std::string m_referenceStatus = "No reference render yet";
    void StartReferenceRender();
    void CancelReferenceRender();
    void DrawReferencePanel();
    std::optional<app::ThumbnailGenerator> m_thumbnails;
    uint32_t m_matBallQueuedMat = UINT32_MAX; // live preview material
    bool m_showMaterialPreview = false;
    int m_materialPreviewPrimitive = 0; // 0 sphere, 1 cube, 2 plane
    ImTextureID m_matBallPreviewTex = 0;
    bool RecordMaterialPreview();
    const tour::Material* PreviewMaterial() const;
    void OpenMaterialPreview(uint32_t mat);
    void CloseMaterialPreview();
    bool QueueMaterialThumbnail();
    tcp::Result TcpThumbnail(const tcp::Action& request);
    uint64_t m_previewTopology = 0;
    std::string m_previewGuid;
    const char* m_thumbnailSave = "none";
    bool m_previewReady = false;
    bool m_thumbnailSidecar = false;
    void DrawMaterialPreview();
    ImTextureID MaterialPreviewTexture();
    std::string m_matBallOutPath;
    void ExportMatBallPng();
    // ---- material editor texture thumbnails -------------------------------
    // A streaming retarget replaces the backing view under a stable handle.
    struct MaterialThumb {
        smvk::TextureHandle texture{};
        const void* view = nullptr;
        ImTextureID id = 0;
        uint32_t width = 0, height = 0;
    };
    MaterialThumb TextureThumb(smvk::TextureHandle texture);
    void DrawDiffusePreview(const MaterialThumb& preview, const glm::vec4& tint);
    void DropTextureThumbs();
    std::vector<MaterialThumb> m_matThumbs;
    // ---- asset browser SIDECAR thumbnails (the .material ball previews) --
    // The <file>.material.png sidecars rendered by the matball pass, shown
    // as the .material tiles' image. Cached by path + mtime (a refreshed
    // sidecar re-loads); dropped when the file vanishes (the tile falls
    // back to the generic icon).
    struct AssetThumb {
        std::string path;
        std::filesystem::file_time_type mtime{};
        bool hasMtime = false;
        smvk::Holder<smvk::TextureHandle> tex;
        ImTextureID imgui = 0; // backend binding; 0 = none
    };
    std::vector<AssetThumb> m_assetThumbs;
    struct ThumbnailPixels {
        std::string path;
        std::filesystem::file_time_type mtime{};
        std::vector<unsigned char> rgba;
    };
    std::future<ThumbnailPixels> m_thumbnailDecode;
    std::unordered_map<std::string, double> m_thumbnailCheck;
    ImTextureID AssetSidecarThumb(const std::string& pngPath);
    // Floating cook/bake tools (View menu). Export itself opens the
    // native save dialog and starts the cook immediately.
    bool m_showCookWindow = false;
    void DrawSceneOutliner();
    // (DrawUvPanel retired with the UV tab: the readouts moved to the
    // Inspector's material page + the F5/F8/F9/F10 view shortcuts stay.)
    // Content root for definition-source resolution ("models/..." style
    // references): the current scene's content dir, else ./content.
    std::string ResolveVfsRoot() const;

    // ---- add-reference dialog state ----
};

// Native Windows dialogs (editor_native_dialog.cpp): single entry
// points for scenes (.gltf/.glb/.tour), outputs (.pak) and
// project folders. False on cancel/failure.
// allFiles enables the generic DCC-document picker (Maya/Blender/etc).
bool NativeOpenFile(std::string& outPath, bool images = false, bool allFiles = false);
bool NativeOpenExternalDocument(const std::string& file, std::string& err);
bool NativeSaveFile(std::string& outPath, const std::string& suggestedName = {});
bool NativeSaveThumbnail(std::string& outPath);
bool NativeSaveTourFile(std::string& outPath, const std::string& suggestedPath);
bool NativePickFolder(std::string& outPath);

} // namespace editor
