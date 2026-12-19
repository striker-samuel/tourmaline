// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Editor UI: menu bar, outliner (hierarchy), inspector (transform /
// material / flags), cook panel, console, viewport overlay.
//
// Every edit goes through the CRUD command stack (Do/Undo/Redo); drags
// coalesce into one command per gesture via m_pending.

#include "editor_app.h"
#include "editor_asset_browser_nav.h" // collection folders belong at root
#include "editor_asset_creation.h"
#include "editor_asset_dcc.h"     // DCC source link + export build stage
#include "editor_asset_inspect.h" // generic file/directory inspector
#include "editor_attr_ui.h"       // the attribute-widget stubs (attr::Bool/...)
#include "editor_brush_presets.h"
#include "editor_controls.h"
#include "modal_bindings.h"
#include "ui/dialogs/system_modal.h"
#include "ui/panel_registry.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <memory>
#include <stdexcept>
#include <string_view>
#include <unordered_map>

#include <glm/gtc/type_ptr.hpp>

#include "editor_map_canvas.h"
#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Asset/pak.h>
#include <Engine/Asset/shape_asset.h>
#ifdef EDITOR_NATIVE_TOOLS
#include <Engine/App/world_map_zones.h>
#else
#include <Engine/ImGui/world_map_zones.h>
#endif
#include <Engine/Profile/profile.h>

#include "editor_native_window.h"
#include <Engine/Asset/spriteset.h>
#include <SDL3/SDL_filesystem.h> // SDL_GetBasePath (staged export scripts)
#include <SDL3/SDL_misc.h>       // SDL_OpenURL: launch the local asset history UI
#include <imgui.h>
#include <imgui_impl_vulkan.h> // ImGui_ImplVulkan_AddTexture (TextureThumb)
#include <imgui_internal.h>    // DockBuilder: initial workspace graph + user reset
#include <stb_image.h>         // stbi_load (AssetSidecarThumb; impl in editor_branding)

#include <ktx.h>

#include <cmath>
#include <cstdint>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <shellapi.h> // ShellExecuteA (reveal-in-explorer)
#include <windows.h>
#endif

namespace editor {
namespace {

enum class PaletteAction : int {
    Save,
    Undo,
    Redo,
    OpenProject,
    OpenScene,
    ImportAsset,
    DeleteSelection,
    DuplicateSelection,
    TogglePanels,
    ResetWorkspace,
    FrameSelection,
    FrameAll,
    SelectMesh,
    SelectFace,
    SelectVertex,
    GizmoMove,
    GizmoRotate,
    GizmoScale,
    ModeLayout,
    ModeLighting,
    ModeTest,
    ViewLit,
    ViewUnlit,
    ToggleTerrainBrush,
    ToggleScatterBrush,
    ToggleScatterErase,
    TerrainRaise,
    TerrainLower,
    TerrainFlatten,
    TerrainSmooth,
    OpenPlacementGraph,
    OpenParticleSources,
    EditSelectedPrefab,
    CreateLocator,
    CreatePointLight,
    CreateSpotLight,
    CreateCamera,
    CreateTerrain,
    CreateSpatialVolume,
    DrawSpatialVolumeBox,
    ShowInspector,
    ShowViewport,
    ShowWorldMap,
    ShowOutliner,
    ShowAssets,
    ShowMaterial,
    ShowReferences,
    ShowOverrides,
    ShowConsole,
    OpenOptions,
    BakeGi,
};

struct PaletteCommand {
    PaletteAction action;
    const char* category;
    const char* name;
    const char* detail;
    const char* shortcut;
    const char* keywords;
};

constexpr PaletteCommand kPaletteCommands[] = {
    {PaletteAction::Save,
     "Scene",
     "Save scene",
     "Save the current .tour document",
     "Ctrl+S",
     "tour document"},
    {PaletteAction::Undo, "Scene", "Undo", "Undo the last scene edit", "Ctrl+Z", "history"},
    {PaletteAction::Redo, "Scene", "Redo", "Redo the last scene edit", "Ctrl+Shift+Z", "history"},
    {PaletteAction::OpenProject,
     "Project",
     "Open project",
     "Choose a project folder",
     "",
     "browse folder"},
    {PaletteAction::OpenScene,
     "Content",
     "Open scene or definition",
     "Load a .gltf, .glb, or .tour file",
     "",
     "file load"},
    {PaletteAction::ImportAsset,
     "Content",
     "Import asset",
     "Bring source content into the open project",
     "",
     "content project"},
    {PaletteAction::DeleteSelection,
     "Scene",
     "Delete selection",
     "Remove editor-created content or clear a selection",
     "Del",
     "remove"},
    {PaletteAction::DuplicateSelection,
     "Scene",
     "Duplicate selection",
     "Copy eligible selected content",
     "Ctrl+D",
     "copy"},
    {PaletteAction::CreateLocator,
     "Content",
     "Create locator",
     "Add a named scene anchor",
     "",
     "marker spawn point"},
    {PaletteAction::CreatePointLight,
     "Content",
     "Create point light",
     "Add an authored point light",
     "",
     "lighting"},
    {PaletteAction::CreateSpotLight,
     "Content",
     "Create spot light",
     "Add an authored spot light",
     "",
     "lighting"},
    {PaletteAction::CreateCamera,
     "Content",
     "Create camera",
     "Add an authored scene camera",
     "",
     "view"},
    {PaletteAction::CreateTerrain,
     "Content",
     "Create terrain",
     "Create a heightfield for brush editing",
     "",
     "heightfield landscape"},
    {PaletteAction::CreateSpatialVolume,
     "Content",
     "Create spatial volume",
     "Add an authored spatial volume",
     "",
     "box"},
    {PaletteAction::DrawSpatialVolumeBox,
     "Content",
     "Draw spatial volume box",
     "Size a volume directly in the viewport",
     "",
     "bounds volume"},
    {PaletteAction::ToggleTerrainBrush,
     "Brushes",
     "Terrain sculpt brush",
     "Raise, lower, flatten, or smooth selected terrain",
     "",
     "sculpt paint heightfield"},
    {PaletteAction::ToggleScatterBrush,
     "Brushes",
     "Point scatter brush",
     "Paint scatter density using visible screen depth",
     "",
     "placement foliage erase depth"},
    {PaletteAction::ToggleScatterErase,
     "Brushes",
     "Toggle scatter eraser",
     "Switch the scatter brush between add and erase",
     "",
     "mask"},
    {PaletteAction::TerrainRaise,
     "Brushes",
     "Terrain operation: raise",
     "Set the terrain brush to raise",
     "",
     "sculpt"},
    {PaletteAction::TerrainLower,
     "Brushes",
     "Terrain operation: lower",
     "Set the terrain brush to lower",
     "",
     "sculpt"},
    {PaletteAction::TerrainFlatten,
     "Brushes",
     "Terrain operation: flatten",
     "Set the terrain brush to flatten",
     "",
     "sculpt"},
    {PaletteAction::TerrainSmooth,
     "Brushes",
     "Terrain operation: smooth",
     "Set the terrain brush to smooth",
     "",
     "sculpt"},
    {PaletteAction::OpenPlacementGraph,
     "Content",
     "Open placement graph",
     "Inspect and edit procedural scatter content",
     "",
     "scatter graph instancer"},
    {PaletteAction::OpenParticleSources,
     "Content",
     "Open particle sources",
     "Inspect typed particle sources, filters, and emitters",
     "",
     "effects graph points emitter particles"},
    {PaletteAction::EditSelectedPrefab,
     "Content",
     "Edit selected prefab",
     "Open the selected .tour source in the prefab world pane",
     "",
     "reference reusable scene"},
    {PaletteAction::FrameSelection,
     "Viewport",
     "Frame selection",
     "Center the view on selected content",
     "F",
     "focus camera"},
    {PaletteAction::FrameAll,
     "Viewport",
     "Frame all",
     "Center the view on all scene content",
     "Shift+F",
     "focus camera"},
    {PaletteAction::SelectMesh,
     "Viewport",
     "Selection mode: mesh",
     "Select scene objects",
     "Q, 1",
     "object"},
    {PaletteAction::SelectFace,
     "Viewport",
     "Selection mode: face",
     "Highlight faces for inspection",
     "Q, 2",
     "subobject"},
    {PaletteAction::SelectVertex,
     "Viewport",
     "Selection mode: vertex",
     "Highlight vertices for inspection",
     "Q, 3",
     "subobject"},
    {PaletteAction::GizmoMove,
     "Viewport",
     "Transform tool: move",
     "Move selected content",
     "W",
     "translate"},
    {PaletteAction::GizmoRotate,
     "Viewport",
     "Transform tool: rotate",
     "Rotate selected content",
     "E",
     ""},
    {PaletteAction::GizmoScale,
     "Viewport",
     "Transform tool: scale",
     "Scale selected content",
     "R",
     ""},
    {PaletteAction::ModeLayout,
     "Workspace",
     "Workspace: layout",
     "Scene and content authoring",
     "1",
     ""},
    {PaletteAction::ModeLighting,
     "Workspace",
     "Workspace: lighting",
     "Light and GI authoring",
     "2",
     ""},
    {PaletteAction::ModeTest,
     "Workspace",
     "Workspace: test",
     "Cook and inspect runtime views",
     "3",
     ""},
    {PaletteAction::ViewLit,
     "Viewport",
     "View: fully lit",
     "Show the lit scene with baked GI",
     "F1",
     "shading render"},
    {PaletteAction::ViewUnlit,
     "Viewport",
     "View: unlit",
     "Show base color without lighting",
     "F2",
     "shading render"},
    {PaletteAction::ShowInspector,
     "Panels",
     "Show inspector",
     "Open detailed properties for the selection",
     "",
     "properties"},
    {PaletteAction::ShowViewport,
     "Panels",
     "Show viewport",
     "Show the scene and brush stage",
     "",
     "stage"},
    {PaletteAction::ShowWorldMap,
     "Panels",
     "Show world map",
     "Open the top-down terrain and content view",
     "",
     "terrain map"},
    {PaletteAction::ShowOutliner,
     "Panels",
     "Show outliner",
     "Browse scene hierarchy and content nodes",
     "",
     "hierarchy"},
    {PaletteAction::ShowAssets,
     "Panels",
     "Show assets",
     "Browse and inspect project content",
     "",
     "browser"},
    {PaletteAction::ShowMaterial,
     "Panels",
     "Show material editor",
     "Edit material values and texture slots",
     "",
     "shader surface"},
    {PaletteAction::ShowReferences,
     "Panels",
     "Show reference editor",
     "Inspect linked scene references",
     "",
     ""},
    {PaletteAction::ShowOverrides,
     "Panels",
     "Show overrides",
     "Edit pattern-based scene overrides",
     "",
     ""},
    {PaletteAction::ShowConsole, "Panels", "Show console", "Open the editor log", "", "log"},
    {PaletteAction::TogglePanels,
     "Workspace",
     "Toggle workspace panels",
     "Show or hide the editor chrome",
     "I",
     "focus"},
    {PaletteAction::ResetWorkspace,
     "Workspace",
     "Reset workspace layout",
     "Restore the default dock layout",
     "",
     "panels"},
    {PaletteAction::OpenOptions,
     "Workspace",
     "Open editor options",
     "Adjust rendering and workspace settings",
     "",
     "settings"},
    {PaletteAction::BakeGi,
     "Build",
     "Bake global illumination",
     "Run the current scene bake",
     "",
     "cook lighting"},
};

std::string LowerAscii(std::string_view value) {
    std::string out(value);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool PaletteMatch(const PaletteCommand& command, const char* filter) {
    const std::string haystack = LowerAscii(std::string(command.category) + " " + command.name +
                                            " " + command.detail + " " + command.keywords);
    const std::string query = LowerAscii(filter ? filter : "");
    size_t at = 0;
    while (at < query.size()) {
        while (at < query.size() && std::isspace(static_cast<unsigned char>(query[at])))
            ++at;
        const size_t end = query.find_first_of(" \t\r\n", at);
        const std::string_view token(query.data() + at,
                                     (end == std::string::npos ? query.size() : end) - at);
        if (!token.empty() && haystack.find(token) == std::string::npos)
            return false;
        if (end == std::string::npos)
            break;
        at = end + 1;
    }
    return true;
}

} // namespace

// Dock windows own their placement and tabs. RenderFrame consumes the
// last completed "Viewport" client rectangle for its GPU scene pass.

// Coalesced drag helpers (member functions for world access).
void EditorApp::DrawBrushPresetControls(bool scatter) {
    using namespace brush;
    attr::ScopedID brushScope(scatter ? "scatter_preset" : "terrain_preset");
    char* nameBuf = scatter ? m_scatterPresetName : m_terrainPresetName;
    attr::SeparatorText(scatter ? "Scatter brush presets" : "Terrain brush presets");
    if (attr::Section("Load brush preset")) {
        for (const auto& path : Assets()) {
            Preset p;
            if (!Load(path, p) || p.kind != (scatter ? Kind::Scatter : Kind::Terrain))
                continue;
            if (attr::Button(p.name.c_str())) {
                std::snprintf(nameBuf, 64, "%s", p.name.c_str());
                if (scatter) {
                    m_scatterBrushRadius = p.radius;
                    m_scatterBrushStrength = std::clamp(p.strength, 0.0f, 1.0f);
                    m_scatterBrushSpacing = p.spacing;
                } else {
                    m_paintRadius = p.radius;
                    m_paintStrength = p.strength;
                    m_paintStrokeSpacing = p.spacing;
                }
                if (!scatter) {
                    m_paintOp = p.operation;
                } else if (auto* graph = m_placement.current()) {
                    m_placement.pushUndo();
                    for (auto& [id, node] : graph->nodes) {
                        using placement::NodeKind;
                        if (node.kind == NodeKind::Density)
                            placement::SetAttr(node, "value", p.density);
                        else if (node.kind == NodeKind::Transform) {
                            placement::SetAttr(node, "minScale", p.minScale);
                            placement::SetAttr(node, "maxScale", p.maxScale);
                        } else if (node.kind == NodeKind::Spacing)
                            placement::SetAttr(node, "minSpacing", p.minDistance);
                    }
                    MarkPlacementDirty();
                }
                Log("Loaded brush preset: " + p.name);
            }
        }
        attr::EndSection();
    }
    attr::Text("Asset name", nameBuf, 64, nullptr);
    if (scatter)
        attr::Note("Applies to Density, Transform and Spacing nodes; brush shape controls "
                   "viewport mask painting.");
    else
        attr::Float(
            "Stroke spacing", &m_paintStrokeSpacing, 0.02f, 0.05f, 2.0f, "%.2f radius", nullptr);
    if (attr::Button("Save brush preset")) {
        Preset p;
        p.name = nameBuf;
        p.kind = scatter ? Kind::Scatter : Kind::Terrain;
        p.radius = scatter ? m_scatterBrushRadius : m_paintRadius;
        p.strength = scatter ? m_scatterBrushStrength : m_paintStrength;
        p.spacing = scatter ? m_scatterBrushSpacing : m_paintStrokeSpacing;
        p.operation = m_paintOp;
        if (scatter) {
            if (const auto* graph = m_placement.current()) {
                for (const auto& [id, node] : graph->nodes) {
                    using placement::NodeKind;
                    if (node.kind == NodeKind::Density)
                        p.density = float(placement::GetAttr(node, "value"));
                    else if (node.kind == NodeKind::Transform) {
                        p.minScale = float(placement::GetAttr(node, "minScale"));
                        p.maxScale = float(placement::GetAttr(node, "maxScale"));
                    } else if (node.kind == NodeKind::Spacing)
                        p.minDistance = float(placement::GetAttr(node, "minSpacing"));
                }
            }
        }
        Log(Save(p) ? "Saved brush preset asset: " + p.name
                    : "Brush preset save failed (check name and parameter ranges).");
    }
}

void EditorApp::FinalizePending() {
    if (!m_pending.active)
        return;
    EditCmd& c = m_pending.cmd;
    switch (c.verb) {
    case EditVerb::Translate:
    case EditVerb::Rotate:
    case EditVerb::Scale: {
        glm::vec3 t, r, s;
        ReadLocalTRS(c.node, t, r, s);
        if (c.verb == EditVerb::Translate)
            c.afterVec = t;
        else if (c.verb == EditVerb::Rotate)
            c.afterVec = r;
        else
            c.afterVec = s;
        break;
    }
    case EditVerb::SetMatAttr: {
        glm::vec4 v4;
        double num = 0.0;
        ReadSharedMatAttr(c.matWorld, c.attr, v4, num);
        c.vec4 = v4;
        c.number = num;
        break;
    }
    default:
        break;
    }
    PushDone(c);
    m_pending.active = false;
    m_pending.cmd = EditCmd{};
}

bool EditorApp::TrackDrag(EditVerb verb,
                          uint32_t node,
                          const glm::mat4& beforeMat,
                          bool activated) {
    if (activated) {
        if (m_pending.active && (m_pending.cmd.verb != verb || m_pending.cmd.node != node))
            FinalizePending(); // switching controls mid-gesture
        m_pending.active = true;
        m_pending.cmd = EditCmd{};
        m_pending.cmd.verb = verb;
        m_pending.cmd.node = node;
        m_pending.cmd.beforeMat = beforeMat;
        return true;
    }
    return m_pending.active && m_pending.cmd.verb == verb && m_pending.cmd.node == node;
}

void EditorApp::FinishDrag() {
    PushDone(m_pending.cmd);
    m_pending.active = false;
    m_pending.cmd = EditCmd{};
}

// Editor world-map top view: world X is right, +Z is down. The base grid
// uses the viewport grid at close range and metric divisions at world scale.
void EditorApp::DrawWorldMapPanel() {
    const auto& stylus = m_input.pen();
    if (m_ecotopes.draw(ActiveCam().target,
                        stylus.inProximity ? stylus.pressure() : 1.f,
                        m_penPressureToRadius,
                        m_penPressureToStrength))
        return;
    std::vector<uint32_t> ids;
    if (m_world) {
        for (const auto& [id, g] : m_terrainGroups)
            if (!g.deleted && g.data.heights.width > 1 && g.data.heights.height > 1 &&
                g.data.params.size > 0.0f)
                ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    const uint32_t selected = m_world ? TerrainGroupOf(m_selected) : UINT32_MAX;
    if (selected != UINT32_MAX && selected != m_worldMapGroup &&
        std::binary_search(ids.begin(), ids.end(), selected)) {
        m_worldMapGroup = selected;
        m_map.view.scale = 0.f;
    }
    if (!ids.empty() && !std::binary_search(ids.begin(), ids.end(), m_worldMapGroup)) {
        m_worldMapGroup = ids.front();
        m_map.view.scale = 0.f;
    }
    const bool hasTerrain = !ids.empty();
    uint32_t group = hasTerrain ? m_worldMapGroup : UINT32_MAX;
    if (hasTerrain) {
        if (controls::Menu("Terrain group", std::to_string(group).c_str())) {
            for (uint32_t id : ids)
                if (controls::MenuItem(std::to_string(id).c_str(), id == group))
                    group = id;
            controls::EndMenu();
        }
        if (group != m_worldMapGroup) {
            m_worldMapGroup = group;
            m_map.view.scale = 0.f;
            SetSelection(group);
        }
    } else if (m_worldMapGroup != UINT32_MAX) {
        m_worldMapGroup = UINT32_MAX;
        m_map.view.scale = 0.f;
    }

    const auto* data = hasTerrain ? &m_terrainGroups.at(group).data : nullptr;
    const auto* p = data ? &data->params : nullptr;
    const float cell = std::max(m_gridSize, 0.05f);
    const int extent = int(std::clamp<uint32_t>(m_gridExtent, 2, 512));
    const float gridRadius = float(extent) * cell;
    namespace wm = editor::mapui;
    const wm::Bounds bounds = p ? wm::Bounds{p->origin, p->origin + p->size}
                                : wm::Bounds{glm::vec2(-gridRadius), glm::vec2(gridRadius)};
    const auto height = [&](glm::vec2 at) -> std::optional<float> {
        if (data && bounds.contains(at))
            return data->heights.sampleHeight(at.x, at.y);
        return {};
    };
    BoundCameraPose pose{};
    const bool bound = BoundCameraPoseFor(m_activeVp, pose);
    auto& camera = ActiveCam();
    const auto eye = wm::xz(bound ? pose.eye : EditorCamEye(camera));
    const auto forward = bound ? wm::xz(pose.fwd) : wm::xz(camera.target) - eye;
    const auto* scene = m_world ? &m_world->m_hierarchy : nullptr;
    const auto visible = [&](uint32_t node) {
        return scene && node < scene->globalTransform.size() && !m_deletedNodes.contains(node) &&
               tour::IsVisibleNode(*scene, int(node));
    };
    wm::toolbar(
        m_map,
        bounds,
        eye,
        hasTerrain,
        true,
        [&] {
            if (data)
                controls::Check("Terrain tiles", &m_map.tiles);
            controls::Check("Scene markers", &m_map.markers);
            wm::hint("Lights in gold, cameras in cyan, cubemaps in violet. Click to select.");
        },
        [&] {
            if (visible(m_selected) && controls::Button("Selection"))
                m_map.view.focus(wm::xz(scene->globalTransform[m_selected][3]));
            if (!bound && controls::Button("Orbit target"))
                m_map.view.focus(wm::xz(camera.target));
            if (scene)
#ifdef EDITOR_NATIVE_TOOLS
            {
                if (!scene->tables.envs.empty() &&
                    controls::Menu("Environment zones", "Focus zone")) {
                    for (const auto& row : scene->tables.envs) {
                        if (!visible(row.node))
                            continue;
                        if (controls::MenuItem(
                                (wm::nodeName(*scene, row.node) + "##" + std::to_string(row.node))
                                    .c_str())) {
                            auto& g = scene->globalTransform[row.node];
                            auto center = wm::xz(g[3]);
                            auto half = glm::max(glm::abs(wm::xz(g[0])) + glm::abs(wm::xz(g[2])),
                                                 glm::vec2(2)) *
                                        1.35f;
                            m_map.frame = wm::Bounds{center - half, center + half};
                        }
                    }
                    controls::EndMenu();
                }
            }
#else
                wm::zoneLocations(m_map, *scene, visible);
#endif
        });
    const bool sculpt = data && m_map.tool == wm::Tool::Sculpt;
    if (sculpt) {
        const char* names[] = {"Raise", "Lower", "Flatten", "Smooth"};
        controls::Choice("Brush", &m_paintOp, names, 4);
        controls::Float("Radius (m)", &m_paintRadius, 0.25f, 0.5f, 256.f);
        controls::Float("Strength", &m_paintStrength, 0.01f, 0.01f, 64.f);
    }

    wm::Canvas canvas{m_map};
    if (!canvas.begin(bounds, eye))
        return;
    auto* draw = canvas.dl;
    float interval = 0;
    if (data) {
        interval = wm::relief(
            canvas,
            bounds,
            0.f,
            p->height,
            std::nullopt,
            [&](glm::vec2 point) { return data->heights.sampleHeight(point.x, point.y); },
            [](glm::vec2, glm::vec3 color) { return color; });
    }
    canvas.grid(cell, extent);
    if (data && m_map.tiles) {
        // Use the terrain's shared sample boundaries, including uneven splits.
        const float step = p->size / float(data->heights.width - 1);
        for (uint32_t tz = 0; tz < data->tilesZ; ++tz)
            for (uint32_t tx = 0; tx < data->tilesX; ++tx) {
                uint32_t x0, x1, z0, z1;
                tour::TerrainTileRange(*data, tx, tz, x0, x1, z0, z1);
                const auto a = p->origin + glm::vec2(x0, z0) * step;
                const auto b = p->origin + glm::vec2(x1, z1) * step;
                draw->AddRect(
                    canvas.project(a), canvas.project(b), wm::mapColor(240, 203, 113, 196));
            }
    }
    uint32_t hit = UINT32_MAX;
    if (scene) {
        hit = wm::zones(canvas, *scene, visible).pointed;
        if (m_map.markers) {
            const auto view = canvas.visible();
            const auto markers = [&](const auto& rows, uint32_t color, const char* kind) {
                unsigned count = 0;
                for (const auto& row : rows) {
                    if (count >= 512)
                        break;
                    if (!visible(row.node))
                        continue;
                    const auto point = wm::xz(scene->globalTransform[row.node][3]);
                    if (!view.contains(point))
                        continue;
                    ++count;
                    const auto center = canvas.screen(point);
                    draw->AddCircleFilled(wm::pixel(center), 5, wm::ink);
                    draw->AddCircleFilled(wm::pixel(center), 3.5f, color);
                    if (canvas.hovered && glm::distance(center, canvas.mouse) < 7.f) {
                        hit = row.node;
                        canvas.hint("%s   %s  #%u", kind, wm::nodeName(*scene, hit).c_str(), hit);
                    }
                }
            };
            markers(scene->tables.lights, wm::gold, "Light");
            markers(scene->tables.cameras, wm::mapColor(93, 200, 255, 255), "Camera");
            markers(scene->tables.cubemaps, wm::mapColor(213, 142, 255, 255), "Cubemap");
        }
        if (visible(m_selected)) {
            const auto where = wm::xz(scene->globalTransform[m_selected][3]);
            draw->AddCircle(canvas.project(where), 10, wm::gold, 24, 2);
            if (canvas.visible().contains(where))
                canvas.tag(canvas.screen(where) + glm::vec2(12, 4),
                           wm::nodeName(*scene, m_selected).c_str(),
                           wm::gold);
        }
    }
    const auto cursor = canvas.cursor;
    const auto ground = height(cursor);
    if (canvas.click) {
        if (hit != UINT32_MAX)
            SetSelection(hit);
        else if (!bound)
            camera.target = glm::vec3(cursor.x, ground.value_or(camera.target.y), cursor.y);
    }
    if (m_map.camera && !bound)
        draw->AddCircle(canvas.project(wm::xz(camera.target)), 5, wm::mint, 16, 1.5f);
    canvas.camera(eye, forward);

    const auto& pen = m_input.pen();
#ifdef EDITOR_NATIVE_TOOLS
    const bool penOnMap = pen.inProximity && canvas.hovered;
#else
    const bool penOnMap = pen.inProximity && pen.x >= canvas.pos.x && pen.y >= canvas.pos.y &&
                          pen.x < canvas.pos.x + canvas.size.x &&
                          pen.y < canvas.pos.y + canvas.size.y;
#endif
    const float mapPressure = penOnMap ? std::clamp(pen.pressure(), 0.0f, 1.0f) : 1.0f;
    const float mapRadiusScale =
        penOnMap && m_penPressureToRadius ? 0.05f + 0.95f * mapPressure : 1.0f;
    const float mapStrengthScale =
        penOnMap && m_penPressureToStrength ? 0.05f + 0.95f * mapPressure : 1.0f;
    if (canvas.hovered && sculpt && ground)
        draw->AddCircle(wm::pixel(canvas.mouse),
                        m_paintRadius * mapRadiusScale * m_map.view.scale,
                        wm::mapColor(141, 239, 157, 255),
                        48,
                        1.5f);
    char info[80]{};
    if (bound)
        std::snprintf(info, sizeof(info), "Locked scene camera");
    else if (interval > 0)
        std::snprintf(info, sizeof(info), "Contours %g m", interval);
    canvas.finish(eye, height, info);
    if (!canvas.painting)
        m_worldMapLastStamp = glm::vec2(-1e9f);
    if (data && ground && canvas.painting &&
        glm::distance(cursor, m_worldMapLastStamp) >=
            std::max(0.1f, m_paintRadius * m_paintStrokeSpacing * mapRadiusScale)) {
        static const char* ops[] = {"raise", "lower", "flatten", "smooth"};
        EditCmd cmd{};
        cmd.verb = EditVerb::TerrainPaint;
        cmd.node = group;
        cmd.terrainOp = ops[std::clamp(m_paintOp, 0, 3)];
        cmd.vec4 = glm::vec4(cursor.x,
                             cursor.y,
                             m_paintRadius * mapRadiusScale,
                             m_paintOp == 2 ? data->heights.sampleHeight(cursor.x, cursor.y) : 0.f);
        cmd.number = double(m_paintStrength * mapStrengthScale);
        Do(cmd);
        m_worldMapLastStamp = cursor;
    }
}

// ---- the live-view image lane (the offscreen scene RT) ----------
// Bind the WYSIWYG inline LDR target as an ImGui user texture for BOTH
// docked and detached Viewport windows. ImGui's own draw order and clip
// rects keep the scene below the dock chrome, panels, and popups. The same shape
// as TextureThumb: a cached descriptor rebuilt when the physical
// view changes (an inline-target recreate) and released on
// teardown/recreate - never per frame.
#ifndef EDITOR_NATIVE_TOOLS
ImTextureID EditorApp::WysiwygStageTexture() {
    if (!m_wysiwyg || !m_wysiwygValid || !m_context || !m_imgui)
        return ImTextureID(0);
    const smvk::ImageViewHandle view = m_wysiwyg->InlineTargetView();
    if (view.empty() || view != m_renderedInlineView)
        return ImTextureID(0);
    if (m_wysiwygDetachedTex != 0 && m_wysiwygDetachedPhysical == view)
        return m_wysiwygDetachedTex;
    DropWysiwygStageTexture();
    const void* vkView = m_context->GetImageViewVkImageView(view);
    if (!vkView)
        return ImTextureID(0);
    // The same linear/clamp sampler the main-swapchain composite
    // samples the target with (lazy-shared with the thumbnail lane).
    if (m_cubeFaceSampler == UINT32_MAX) {
        m_cubeFaceSampler = m_context->GetOrCreateSampler(
            smvk::SamplerCreateInfo{.magFilter = smvk::Filter::Linear,
                                    .minFilter = smvk::Filter::Linear,
                                    .mipmapMode = smvk::MipmapMode::Nearest,
                                    .addressU = smvk::AddressMode::ClampToEdge,
                                    .addressV = smvk::AddressMode::ClampToEdge,
                                    .addressW = smvk::AddressMode::ClampToEdge,
                                    .maxAnisotropy = 1.0f});
    }
    const void* vkSampler = m_context->GetVkSamplerOpaque(m_cubeFaceSampler);
    if (!vkSampler)
        return ImTextureID(0);
    VkDescriptorSet set = ImGui_ImplVulkan_AddTexture(VkSampler(const_cast<void*>(vkSampler)),
                                                      VkImageView(const_cast<void*>(vkView)),
                                                      VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (set == VK_NULL_HANDLE)
        return ImTextureID(0);
    m_wysiwygDetachedTex = ImTextureID(reinterpret_cast<ImU64>(set));
    m_wysiwygDetachedPhysical = view;
    return m_wysiwygDetachedTex;
}

#endif
void EditorApp::DropWysiwygStageTexture() {
#ifndef EDITOR_NATIVE_TOOLS
    if (m_wysiwygDetachedTex == 0) {
        m_wysiwygDetachedPhysical = smvk::ImageViewHandle{};
        return;
    }
    ImGui_ImplVulkan_RemoveTexture(reinterpret_cast<VkDescriptorSet>(ImU64(m_wysiwygDetachedTex)));
    m_wysiwygDetachedTex = 0;
    m_wysiwygDetachedPhysical = smvk::ImageViewHandle{};
#endif
}
#ifndef EDITOR_NATIVE_TOOLS

ImTextureID EditorApp::LegacyStageTexture() {
    if (!m_imgui || !m_context || m_legacyStageView.empty())
        return ImTextureID(0);
    const smvk::ImageViewHandle view = m_legacyStageView;
    if (m_legacyStageTex != 0 && m_legacyStagePhysical == view)
        return m_legacyStageTex;
    DropLegacyStageTexture();
    const void* vkView = m_context->GetImageViewVkImageView(view);
    if (!vkView)
        return ImTextureID(0);
    if (m_cubeFaceSampler == UINT32_MAX) {
        m_cubeFaceSampler = m_context->GetOrCreateSampler(
            smvk::SamplerCreateInfo{.magFilter = smvk::Filter::Linear,
                                    .minFilter = smvk::Filter::Linear,
                                    .mipmapMode = smvk::MipmapMode::Nearest,
                                    .addressU = smvk::AddressMode::ClampToEdge,
                                    .addressV = smvk::AddressMode::ClampToEdge,
                                    .addressW = smvk::AddressMode::ClampToEdge,
                                    .maxAnisotropy = 1.0f});
    }
    const void* vkSampler = m_context->GetVkSamplerOpaque(m_cubeFaceSampler);
    if (!vkSampler)
        return ImTextureID(0);
    const VkDescriptorSet set =
        ImGui_ImplVulkan_AddTexture(VkSampler(const_cast<void*>(vkSampler)),
                                    VkImageView(const_cast<void*>(vkView)),
                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    if (set == VK_NULL_HANDLE)
        return ImTextureID(0);
    m_legacyStageTex = ImTextureID(reinterpret_cast<ImU64>(set));
    m_legacyStagePhysical = view;
    return m_legacyStageTex;
}

#endif
void EditorApp::DropLegacyStageTexture() {
#ifndef EDITOR_NATIVE_TOOLS
    if (m_legacyStageTex != 0)
        ImGui_ImplVulkan_RemoveTexture(reinterpret_cast<VkDescriptorSet>(ImU64(m_legacyStageTex)));
    m_legacyStageTex = 0;
    m_legacyStagePhysical = {};
#endif
}

void EditorApp::DrawUI(smvk::Extent2D targetExtent) {
    (void)targetExtent;
#ifdef EDITOR_NATIVE_TOOLS
    bool blocked = native::Blocking();
    native::FrameStart(false);
#else
    bool blocked =
        ImGui::IsPopupOpen(nullptr, ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);

#endif
    if (m_desktop.BeginFrame(blocked)) {
        DrawMenuBar();
        m_desktop.Publish();
    }
#ifndef EDITOR_NATIVE_TOOLS
    else if (ImGui::BeginMainMenuBar()) {
        DrawMenuBar();
        ImGui::EndMainMenuBar();
    }
#endif
    // A normal floating project configuration window must not be
    // nested in ImGui's main menu-bar window stack.
    DrawViewTools();
    DrawProjectExportWindow();
    DrawImportWindow();
    DrawIntersectionToolsWindow();
    // Options is a large standalone settings window, not a dock tab.
    // Render settings retain their existing live-update/autosave behavior.
#ifndef _WIN32
    if (m_showRenderSettingsPanel) {
        ImGui::SetNextWindowSize(ImVec2(900.0f, 700.0f), ImGuiCond_FirstUseEver);
        if (ImGui::Begin("Options", &m_showRenderSettingsPanel, ImGuiWindowFlags_NoDocking)) {
            if (ImGui::BeginTabBar("OptionsTabs")) {
                if (ImGui::BeginTabItem("Rendering")) {
                    ImGui::BeginChild("RenderingOptions", ImVec2(0, 0));
                    DrawRenderSettingsPanel();
                    ImGui::EndChild();
                    ImGui::EndTabItem();
                }
                if (ImGui::BeginTabItem("Workspace")) {
                    ImGui::SeparatorText("Editor workspace");
                    attr::Check("Ground grid", &m_showGrid, "Show the viewport ground grid");
                    attr::Check(
                        "Selection wire overlay", &m_wireOverlay, "Show selected mesh outlines");
                    attr::Check("Light gizmos", &m_showLightGizmos, "Show light icons");
                    attr::Check("Camera frustums", &m_showCameraGizmos, "Show camera frustums");
                    attr::Check("GI volume boxes", &m_showGiVolumeGizmos, "Show GI volume bounds");
                    attr::Check(
                        "Cubemap capture markers", &m_showCubemapGizmos, "Show cubemap markers");
                    ImGui::EndTabItem();
                }
                ImGui::EndTabBar();
            }
        }
        ImGui::End();
    }
#endif
    // Tool topbar: tabbed toolbar directly under the menu bar (hidden
    // with the panels via m_uiMode). Everything below keys off the
    // combined menu+toolbar offset (m_menuH), so panels, splitters and
    // the rendered viewport rects stay in lockstep. The dockspace
    // occupies the remaining space above the status strip; moving its
    // Viewport window changes the GPU render rectangle on the next frame.
#ifdef EDITOR_NATIVE_TOOLS
    const float menuBarH = 0.f;
#else
    const float menuBarH = m_desktop.Active() ? 0.f : ImGui::GetFrameHeight();
#endif
    const float toolbarH = (m_uiMode || m_workspace.Active()) ? DrawToolTabs(menuBarH) : 0.0f;
    m_menuH = menuBarH + toolbarH;
    const float menuH = m_menuH; // panels/viewport math use the combined offset
    const float vh = float(targetExtent.height);
    // Del-key routing resets here: DrawPlacementGraph re-sets it when its
    // window hierarchy holds the keyboard focus (ModalDelete vs the
    // graph's own node/wire delete).
    m_imguiFocusInPlacementGraph = false;
    // Window title tracks the scene + dirty star (change-detected).
    UpdateWindowTitle();

    // The Windows client area is partitioned once for all tools and views.
    const auto mainPos = StageOrigin();
    const int statusH = m_workspace.Active() ? m_workspace.StatusHeight() : int(kEditorStatusH);
    m_desktop.Layout(m_uiMode, int(menuH), statusH);
    const bool compare = m_desktop.control.lab && m_uiMode && m_vpLayout == 0;
    bool nativeInspector = false;
    if (m_workspace.Active()) {
        if (m_dockResetRequested) {
            m_workspace.Reset();
            m_dockResetRequested = false;
        }
        if (m_focusWorldMap)
            m_workspace.Focus(Workspace::WorldMap);
        m_workspace.Arrange({&m_showOutlinerPanel,
                             &m_showAssetsPanel,
                             &m_showOverridesPanel,
                             &m_showInspectorPanel,
                             &m_showMaterialPanel,
                             &m_showReferencePanel,
                             &m_showWorldMapPanel,
                             &m_showConsolePanel},
                            {m_desktop.Left(),
                             int(menuH),
                             int(targetExtent.width) - m_desktop.Left() - m_desktop.Right(),
                             int(targetExtent.height) - int(menuH) - statusH},
                            m_uiMode && !compare,
                            blocked);
#ifdef _WIN32
        nativeInspector = UpdateNativeTools(m_uiMode && !compare, blocked);
#endif
    }
#ifndef _WIN32
    if (!compare) {
        ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
        ImGui::SetNextWindowPos(ImVec2(mainPos.x + m_desktop.Left(), mainPos.y + menuH),
                                ImGuiCond_Always);
        ImGui::SetNextWindowSize(
            ImVec2(float(targetExtent.width) - m_desktop.Left() - m_desktop.Right(),
                   std::max(1.0f, vh - menuH - kEditorStatusH)),
            ImGuiCond_Always);
        const ImGuiWindowFlags hostFlags =
            ImGuiWindowFlags_NoDocking | ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoCollapse |
            ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
            ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNavFocus |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
            ImGuiWindowFlags_NoBackground | (m_uiMode ? 0 : ImGuiWindowFlags_NoInputs);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
        const bool hostVisible = ImGui::Begin("##TourmalineDockHost", nullptr, hostFlags);
        if (hostVisible) {
            const ImGuiID dockId = ImGui::GetID("TourmalineDockspace");
            // Build once, only for a new user or an explicit reset.
            // Existing ImGui .ini nodes win over the compiled defaults.
            if (m_uiMode && (m_dockResetRequested || !ImGui::DockBuilderGetNode(dockId))) {
                ImGui::DockBuilderRemoveNode(dockId);
                ImGui::DockBuilderAddNode(
                    dockId, ImGuiDockNodeFlags_DockSpace | ImGuiDockNodeFlags_PassthruCentralNode);
                ImGui::DockBuilderSetNodePos(dockId, ImVec2(mainPos.x, mainPos.y + menuH));
                ImGui::DockBuilderSetNodeSize(
                    dockId,
                    ImVec2(float(targetExtent.width) - m_desktop.Left() - m_desktop.Right(),
                           std::max(1.0f, vh - menuH - kEditorStatusH)));
                ImGuiID center = dockId;
                ImGuiID left =
                    ImGui::DockBuilderSplitNode(center, ImGuiDir_Left, 0.24f, nullptr, &center);
                ImGuiID right =
                    ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, 0.28f, nullptr, &center);
                ImGuiID bottom =
                    ImGui::DockBuilderSplitNode(center, ImGuiDir_Down, 0.22f, nullptr, &center);
                ImGuiID leftUpper =
                    ImGui::DockBuilderSplitNode(left, ImGuiDir_Up, 0.54f, nullptr, &left);
                ImGuiID mapNode =
                    ImGui::DockBuilderSplitNode(center, ImGuiDir_Right, 0.38f, nullptr, &center);
                ImGui::DockBuilderDockWindow("Viewport", center);
                ImGui::DockBuilderDockWindow("World Map", mapNode);
                ImGui::DockBuilderDockWindow("Outliner", leftUpper);
                ImGui::DockBuilderDockWindow("Assets", left);
                ImGui::DockBuilderDockWindow("Console", bottom);
                ImGui::DockBuilderDockWindow("Overrides", left);
                ImGui::DockBuilderDockWindow("Inspector", right);
                ImGui::DockBuilderDockWindow("Material", right);
                // The Reference panel gets a dock HOME in the default tree
                // (the right column, tabbed with Inspector/Material). It
                // starts hidden now (m_showReferencePanel), but the builder
                // assignment lands in the window SETTINGS - DockBuilder-
                // DockWindow docks never-created windows through their
                // settings - so the first View > Panels open lands DOCKED
                // instead of a floating window over the viewport stage.
                ImGui::DockBuilderDockWindow("Reference", right);
                ImGui::DockBuilderFinish(dockId);
                m_dockResetRequested = false;
            }
            // Never paint an opaque dockspace background over the swapchain
            // scene. Tool windows keep their normal opaque backgrounds.
            ImGui::PushStyleColor(ImGuiCol_DockingEmptyBg, ImVec4(0.0f, 0.0f, 0.0f, 0.0f));
            // Submitting KeepAliveOnly while panels are hidden preserves
            // dock assignments, even if the user toggles fullscreen with I.
            ImGui::DockSpace(dockId,
                             ImVec2(0.0f, 0.0f),
                             m_uiMode ? ImGuiDockNodeFlags_PassthruCentralNode
                                      : ImGuiDockNodeFlags_KeepAliveOnly);
            ImGui::PopStyleColor();
            // When a right-edge dock is squeezed to an unusable strip,
            // close its tabs on release. The View menu can reopen them;
            // their dock assignments remain saved by ImGui.
            static bool rightDockWasMouseDown = false;
            const bool rightDockMouseDown = ImGui::IsMouseDown(ImGuiMouseButton_Left);
            if (m_uiMode && rightDockWasMouseDown && !rightDockMouseDown) {
                ImGuiWindow* inspector = ImGui::FindWindowByName("Inspector");
                ImGuiWindow* material = ImGui::FindWindowByName("Material");
                ImGuiWindow* reference = ImGui::FindWindowByName("Reference");
                ImGuiDockNode* rightDock = inspector && inspector->DockNode
                                               ? inspector->DockNode
                                               : (material ? material->DockNode : nullptr);
                if (rightDock && rightDock->IsLeafNode() && rightDock->Size.x > 0.0f &&
                    rightDock->Size.x < 96.0f &&
                    rightDock->Pos.x + rightDock->Size.x >=
                        mainPos.x + float(targetExtent.width) - 3.0f) {
                    if (inspector && inspector->DockNode == rightDock)
                        m_showInspectorPanel = false;
                    if (material && material->DockNode == rightDock)
                        m_showMaterialPanel = false;
                    if (reference && reference->DockNode == rightDock)
                        m_showReferencePanel = false;
                }
            }
            rightDockWasMouseDown = rightDockMouseDown;
            // THE DEGENERATE-LAYOUT SELF-HEAL (the squeezed-central-node
            // bug): ImGui persists dock splits as ABSOLUTE pixel SizeRefs.
            // A layout authored in a large window (maximized on a big
            // monitor) loads in a smaller one with every side panel keeping
            // its absolute width - ImGui's sizing policy gives non-central
            // children their explicit size and hands the central node the
            // REMAINDER (imgui.cpp DockNodeTreeUpdatePosSize rule 3), so the
            // central node (the Viewport's home) absorbs the whole deficit
            // and collapses to a ~24-64 px sliver. The live view then floors
            // at its 64 px minimum target and composites into a sliver rect:
            // "the docked viewport doesn't render". Heal ONCE, early in the
            // session and never mid-drag: rebuild the compiled default
            // layout (the proven View > Reset workspace path), loudly. The
            // saved panel arrangement is deliberately NOT preserved - a
            // layout that starves the viewport below usability is broken
            // state, not a preference.
            if (m_uiMode && !m_dockResetRequested && !m_dockLayoutHealed && m_frameCounter < 600 &&
                !ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                if (ImGuiDockNode* central = ImGui::DockBuilderGetCentralNode(dockId);
                    central && central->Size.x >= 1.0f &&
                    (central->Size.x < 240.0f || central->Size.y < 160.0f)) {
                    m_dockLayoutHealed = true;
                    m_dockResetRequested = true;
                    Log("Workspace: the saved dock layout squeezes the "
                        "viewport stage below usable size (central node " +
                        std::to_string(int(central->Size.x)) + "x" +
                        std::to_string(int(central->Size.y)) +
                        " px) - rebuilding the default layout (View > "
                        "Reset workspace to customize)");
                }
            }
        }
        ImGui::End();
        ImGui::PopStyleVar();
    }
#endif
    m_dockViewportHovered = false;
    // Drop mouse ownership at release, even if the pointer has left
    // the window. Mouse-down inside the canvas starts a captured orbit.
    if (!m_input.isMouseButtonHeld(tour::MouseButton::Left) &&
        !m_input.isMouseButtonHeld(tour::MouseButton::Right) &&
        !m_input.isMouseButtonHeld(tour::MouseButton::Middle))
        m_dockViewportDragCaptured = false;
    // A hidden dock tab must not retain the previous live-view capture.
    // DrawLiveViewStage may set this again only for a visible viewport.
    m_wysiwygLiveRectFresh = false;
#ifdef EDITOR_NATIVE_TOOLS
    m_prefabRectFresh = false;
#endif
    if (compare) {
        const float width = float(targetExtent.width) - m_desktop.Left() - m_desktop.Right();
        m_dockViewportRect = {mainPos.x + m_desktop.Left(),
                              mainPos.y + menuH + 26,
                              std::max(1.f, (width - 6) * .5f),
                              std::max(1.f, vh - menuH - statusH - 26)};
        m_dockStageDetached = m_worldMapVisible = false;
        m_ecotopes.deactivate();
        m_dockViewportVisible = true;
        DrawLabView();
        DrawStatusBar();
    } else if (m_uiMode) {
        // Render the live scene as a normal ImGui image in BOTH docked
        // and detached windows. The old main-swapchain composite ran
        // before ImGui and was subsequently covered by dock-node/window
        // draw commands (visible in RenderDoc as a healthy scene draw
        // followed by an opaque UI draw). An image in the Viewport draw
        // list obeys normal dock/tab clipping and Z-order. Non-live modes
        // retain their legacy direct-to-swapchain rendering when docked.
        m_dockViewportVisible = false;
        if (m_desktop.control.lab)
            m_prefabRectFresh = false;
        m_dockStageDetached = false;
        if (m_showViewportPanel && m_workspace.Active()) {
            const auto r = m_workspace.Stage();
            m_dockViewportVisible = r.usable();
            m_dockViewportRect = {mainPos.x + r.x, mainPos.y + r.y, float(r.w), float(r.h)};
#ifdef EDITOR_NATIVE_TOOLS
            if (m_prefabDocked && m_showPrefabWindow && m_prefab.world && m_vpLayout == 0 &&
                r.w >= 200) {
                float half = std::floor((float(r.w) - 6) * .5f);
                m_dockViewportRect.w = half;
                ViewportRect isolated{float(r.x) + half + 6, float(r.y), half, float(r.h)};
                auto rect = StageViewportRect(isolated, 0, 0);
                m_prefabRectMin = {rect.x, rect.y};
                m_prefabRectMax = {rect.x + rect.w, rect.y + rect.h};
                m_prefabRectFresh = rect.w >= 48 && rect.h >= 48;
                float px = float(m_input.getMouseX()), py = float(m_input.getMouseY());
                if (!blocked && native::OwnsPointer() && px >= rect.x && px < rect.x + rect.w &&
                    py >= rect.y && py < rect.y + rect.h) {
                    if (m_input.isMouseButtonHeld(tour::MouseButton::Right)) {
                        m_prefab.yaw -= float(m_input.getMouseDeltaX()) * .008f;
                        m_prefab.pitch = std::clamp(
                            m_prefab.pitch + float(m_input.getMouseDeltaY()) * .008f, -1.4f, 1.4f);
                    }
                    m_prefab.distance = std::clamp(
                        m_prefab.distance * std::pow(.88f, float(m_input.getScrollDeltaY())),
                        .25f,
                        500.f);
                }
            }
#endif
#ifdef EDITOR_NATIVE_TOOLS
            float px = float(m_input.getMouseX()), py = float(m_input.getMouseY());
            m_dockViewportHovered = !blocked && native::OwnsPointer() && px >= r.x &&
                                    px < r.x + m_dockViewportRect.w && py >= r.y && py < r.y + r.h;
            if (m_dockViewportHovered && (m_input.isMouseButtonPressed(tour::MouseButton::Left) ||
                                          m_input.isMouseButtonPressed(tour::MouseButton::Right) ||
                                          m_input.isMouseButtonPressed(tour::MouseButton::Middle)))
                m_dockViewportDragCaptured = true;
#else
            const auto mouse = ImGui::GetMousePos();
            m_dockViewportHovered =
                !blocked && !ImGui::IsWindowHovered(ImGuiHoveredFlags_AnyWindow) &&
                mouse.x >= mainPos.x + r.x && mouse.y >= mainPos.y + r.y &&
                mouse.x < mainPos.x + r.x + m_dockViewportRect.w && mouse.y < mainPos.y + r.y + r.h;
            if (m_dockViewportHovered &&
                (ImGui::IsMouseClicked(0) || ImGui::IsMouseClicked(1) || ImGui::IsMouseClicked(2)))
                m_dockViewportDragCaptured = true;
#endif
        }
#ifndef _WIN32
        if (m_showViewportPanel) {
            ImGui::SetNextWindowBgAlpha(0.0f);
            ImGui::SetNextWindowSize(ImVec2(880, 620), ImGuiCond_FirstUseEver);
            if (ImGui::Begin("Viewport",
                             &m_showViewportPanel,
                             ImGuiWindowFlags_NoBackground | ImGuiWindowFlags_NoScrollbar |
                                 ImGuiWindowFlags_NoScrollWithMouse |
                                 ImGuiWindowFlags_NoCollapse)) {
                const ImVec2 pos = ImGui::GetCursorScreenPos();
                const ImVec2 avail = ImGui::GetContentRegionAvail();
                if (avail.x >= 8.0f && avail.y >= 8.0f) {
                    m_dockViewportRect = ViewportRect{pos.x, pos.y, avail.x, avail.y};
                    m_dockViewportVisible = true;
                    // The host viewport decides the lane: a window outside
                    // the main viewport presents through ImGui's own
                    // swapchain (RenderPlatformWindows), which the editor's
                    // rendergraph never touches.
                    m_dockStageDetached =
                        ImGui::GetWindowViewport()->ID != ImGui::GetMainViewport()->ID;
                    const ImVec2 mouse = ImGui::GetMousePos();
                    m_dockViewportHovered = ImGui::IsWindowHovered() && mouse.x >= pos.x &&
                                            mouse.x < pos.x + m_dockViewportRect.w &&
                                            mouse.y >= pos.y && mouse.y < pos.y + avail.y;
                    if (m_dockViewportHovered && (ImGui::IsMouseClicked(ImGuiMouseButton_Left) ||
                                                  ImGui::IsMouseClicked(ImGuiMouseButton_Middle) ||
                                                  ImGui::IsMouseClicked(ImGuiMouseButton_Right)))
                        m_dockViewportDragCaptured = true;
                    // The inline target is rendered before this UI pass. Sample
                    // it inside the Viewport window rather than compositing
                    // behind the dockspace, where opaque ImGui draw calls
                    // can hide it. Both lanes share descriptor lifetime.
                    // ASPECT LOCK: the drive renders the target at the 4:3
                    // stage extent (StageViewportRect's aspect-locked fit -
                    // the projection derives from it), so the image draws
                    // at the SAME stage rect, letterboxed inside the window.
                    // A stretch over the full panel would distort the
                    // projection whenever the panel is not 4:3.
                    const int liveVp = LiveViewViewport();
                    const bool live = liveVp >= 0;
                    // The legacy preview is rendered in primary-window pixel
                    // coordinates. Subrect UVs sample that exact area inside
                    // the docked Viewport's normal draw list, with clipping and
                    // Z-order identical to the live image lane.
                    const auto drawLegacy = [&]() {
                        if (m_dockStageDetached)
                            return;
                        const ImTextureID oldTex = LegacyStageTexture();
                        if (oldTex == 0 || m_legacyStageExtent.width == 0 ||
                            m_legacyStageExtent.height == 0)
                            return;
                        const ImVec2 origin = ImGui::GetMainViewport()->Pos;
                        const float tw = float(m_legacyStageExtent.width);
                        const float th = float(m_legacyStageExtent.height);
                        for (int vp = 0; vp < ViewportCount(); ++vp) {
                            if (vp == liveVp)
                                continue;
                            const ViewportRect& r = m_viewports[vp].rect;
                            if (r.w < 8.0f || r.h < 8.0f || r.x < 0.0f || r.y < 0.0f ||
                                r.x + r.w > tw || r.y + r.h > th)
                                continue;
                            ImGui::SetCursorScreenPos(ImVec2(origin.x + r.x, origin.y + r.y));
                            ImGui::Image(oldTex,
                                         ImVec2(r.w, r.h),
                                         ImVec2(r.x / tw, r.y / th),
                                         ImVec2((r.x + r.w) / tw, (r.y + r.h) / th));
                        }
                    };
                    const ImTextureID tex = live ? WysiwygStageTexture() : ImTextureID(0);
                    if (tex != 0) {
                        // Reserve the FULL canvas first (the rect capture
                        // above and the hover/drag math key on the whole
                        // window content), then draw the image at the
                        // stage sub-rect.
                        ImGui::Dummy(avail);
                        ViewportRect stage;
                        if (m_dockStageDetached) {
                            // The detached window's own content rect is
                            // already in ImGui/global coords - the same
                            // derivation DrawLiveViewStage's detached
                            // branch feeds the drive's extent.
                            stage = StageViewportRect(m_dockViewportRect, liveVp, m_vpLayout);
                        } else {
                            // Docked: the computed stage is SDL-window
                            // local; convert to ImGui's global desktop
                            // coords exactly once - the pairing of
                            // DrawLiveViewStage's docked conversion, and
                            // the same one-frame rect lag the old
                            // composite had.
                            const ViewportRect& local = m_viewports[liveVp].rect;
                            const ImVec2 origin = ImGui::GetMainViewport()->Pos;
                            stage = ViewportRect{
                                origin.x + local.x, origin.y + local.y, local.w, local.h};
                        }
                        if (stage.w >= 8.0f && stage.h >= 8.0f) {
                            ImGui::SetCursorScreenPos(ImVec2(stage.x, stage.y));
                            ImGui::Image(tex, ImVec2(stage.w, stage.h));
                        }
                        drawLegacy(); // other non-live viewports in multi-view layouts
                    } else if (!live && !m_dockStageDetached) {
                        ImGui::Dummy(avail);
                        drawLegacy();
                    } else if (m_dockStageDetached || live) {
                        ImGui::Dummy(avail);
                        ImGui::SetCursorPos(ImVec2(ImGui::GetCursorPos().x,
                                                   ImGui::GetCursorPos().y - avail.y * 0.5f));
                        ImGui::TextDisabled("%s",
                                            live ? "scene render unavailable (attach failed)"
                                                 : "this view mode renders in the editor window -\n"
                                                   "dock the Viewport back or switch to Lit (F1)");
                    } else
                        ImGui::Dummy(avail); // legacy view renders to the swapchain
                }
            }
            ImGui::End();
        }

#endif
        m_worldMapVisible = false;
        if (m_showWorldMapPanel && m_workspace.Draw(Workspace::WorldMap)) {
#ifdef EDITOR_NATIVE_TOOLS
            m_focusWorldMap = false;
            m_worldMapVisible = native::Begin("World Map",
                                              &m_showWorldMapPanel,
                                              1160,
                                              780,
                                              334,
                                              m_workspace.Body(Workspace::WorldMap));
            if (m_worldMapVisible) {
                DrawWorldMapPanel();
                native::End();
            }
#else
            if (m_focusWorldMap)
                ImGui::SetNextWindowFocus();
            m_focusWorldMap = false;
            m_worldMapVisible =
                ImGui::Begin("World Map",
                             &m_showWorldMapPanel,
                             ImGuiWindowFlags_NoScrollWithMouse |
                                 PanelRegistry::Place(m_workspace, Workspace::WorldMap));
            if (m_worldMapVisible)
                DrawWorldMapPanel();
            ImGui::End();
#endif
        }
        if (!m_worldMapVisible || !m_showWorldMapPanel)
            m_ecotopes.deactivate();
        // Register dockable panels in a single place. Panel lifetime and
        // ImGui Begin/End ownership are managed by PanelRegistry.
        // NOTE (#155 merge): "Render Settings" is NOT a registry panel -
        // it lives in the standalone NoDocking "Options" window above
        // (the EVSM consolidation); the branch's registry entry for it
        // is dropped here. The World Map panel (#153) keeps its own
        // Begin/End block above until it migrates to the registry.
#ifdef EDITOR_NATIVE_TOOLS
        auto panel = [&](Workspace::Tool id, bool& show, auto draw) {
            if (m_workspace.Draw(id) &&
                native::Begin(Workspace::Labels[id], &show, 560, 760, 0, m_workspace.Body(id))) {
                (this->*draw)();
                native::End();
            }
        };
        panel(Workspace::Assets, m_showAssetsPanel, &EditorApp::DrawAssetsPanel);
        panel(Workspace::Overrides, m_showOverridesPanel, &EditorApp::DrawOverridesPanel);
        panel(Workspace::Reference, m_showReferencePanel, &EditorApp::DrawReferencePanel);
        DrawAssetDeleteModal();
#else
        EditorActions uiActions{
            [this](const EditCmd& cmd) { Do(cmd); },
            [this](EditVerb verb, uint32_t node, const glm::mat4& before, bool activated) {
                return TrackDrag(verb, node, before, activated);
            },
            [this]() { FinishDrag(); }};
        EditorContext uiContext{m_selected, uiActions};
        PanelRegistry panels(m_workspace);
        panels.Register(
            "Outliner",
            m_showOutlinerPanel,
            [this](EditorContext&) { DrawOutliner(); },
            [this]() {
                ImGui::MenuItem("Show Non-DAG", nullptr, &m_showNonDag);
                ImGui::SetItemTooltip("Show image, material and editor camera rows.");
            });
        panels.Register(
            "Reference", m_showReferencePanel, [this](EditorContext&) { DrawReferencePanel(); });
        panels.Register("Assets", m_showAssetsPanel, [this](EditorContext&) { DrawAssetsPanel(); });
        panels.Register(
            "Console", m_showConsolePanel, [this](EditorContext&) { DrawConsolePanel(); });
        panels.Register(
            "Overrides", m_showOverridesPanel, [this](EditorContext&) { DrawOverridesPanel(); });
        if (!nativeInspector)
            panels.Register(
                "Inspector", m_showInspectorPanel, [this](EditorContext&) { DrawInspector(); });
        panels.Register(
            "Material", m_showMaterialPanel, [this](EditorContext&) { DrawMaterialEditor(); });
        panels.DrawAll(uiContext);

#endif
        DrawStatusBar(); // pinned editor chrome, never docked
    } // m_uiMode

    if (m_showComponentTable)
        DrawComponentTable();
    DrawInsetTag();
    DrawViewportChrome(); // borders, camera chips, box-select rect
    // Viewport chrome overlays the image; presentation aspect is 4:3.
    DrawLiveViewStage();
    DrawVerbToast();
    DrawCookWindow();      // floating cook/bake tools (View menu)
    DrawSelectionRadial(); // Q radial: Mesh/Face/Vertex highlight modes
    DrawReferencesPanel(); // Maya-style reference list (View menu)
    DrawPrefabWindow();    // separate .tour World + source editor
    DrawMaterialPreview(); // live primitive material preview
    DrawPathsPanel();      // consolidated file/path view (File menu)
    DrawGiVizWindow();     // GI-authoring legend + probe overlay controls
    // The WYSIWYG view is part of the dockable Viewport window.
    if (m_placement.showGraph)
        DrawPlacementGraph();
    if (m_showParticleSourcePanel)
        DrawParticleSourcePanel();
    if (m_showPlugGraph)
        DrawPlugGraph();
    if (m_audioGraph.show)
        m_imguiFocusInPlacementGraph |= m_audioGraph.Draw({m_assetDb, m_projectRoot});
    if (m_proceduralGraph.show) {
        m_proceduralGraph.Draw();
        m_imguiFocusInPlacementGraph |= m_proceduralGraph.Focused();
    }
    if (m_stateGraph.show) {
        m_stateGraph.Draw();
        m_imguiFocusInPlacementGraph |= m_stateGraph.Focused();
    }
    // Frame-time histogram (View menu only): a SEPARATE bottom strip —
    // full-width horizontal bucket graph pinned to the bottom of the
    // screen, drawn last so it sits on top of the panels/docks. Zero cost
    // while disabled: one flag check.
#ifdef EDITOR_NATIVE_TOOLS
    if (tour::profiler::FrameHistogramEnabled() && m_vp.w > 180 && m_vp.h > 140) {
        auto data = tour::profiler::GetFrameHistogramData();
        auto dl = StageDraw(true);
        float x = m_vp.x + 8, y = m_vp.y + m_vp.h - 110, width = m_vp.w - 16;
        dl->AddRectFilled({x, y}, {x + width, y + 100}, IM_COL32(19, 23, 31, 230), 4);
        char line[196];
        std::snprintf(line,
                      sizeof(line),
                      "%zu frames   avg %.2f   p50 %.2f   p95 %.2f   p99 %.2f   max %.2f ms",
                      data.count,
                      data.avgMs,
                      data.p50Ms,
                      data.p95Ms,
                      data.p99Ms,
                      data.maxMs);
        dl->AddText({x + 8, y + 5}, IM_COL32_WHITE, line);
        float peak = float(
            std::max(1u, *std::max_element(std::begin(data.buckets), std::end(data.buckets))));
        float step = (width - 16) / data.kBucketCount;
        for (size_t i = 0; i < data.kBucketCount; ++i) {
            float left = x + 8 + step * float(i);
            dl->AddRectFilled({left, y + 76 - 49.f * data.buckets[i] / peak},
                              {left + step - 1, y + 76},
                              i == 32 ? IM_COL32(245, 141, 111, 255) : IM_COL32(73, 186, 175, 255));
            if (i % 8 == 0) {
                std::snprintf(line, sizeof(line), "%d%s", int(i) / 2, i == 32 ? "+" : "");
                dl->AddText({std::min(left, x + width - 32), y + 79}, IM_COL32_WHITE, line);
            }
        }
    }
#else
    if (tour::profiler::FrameHistogramEnabled())
        tour::profiler::DrawFrameHistogramUi();
#endif
    DrawCommandPalette();
#ifdef _WIN32
    native::FrameEnd();
#endif
}

void EditorApp::DrawCommandPalette() {
#ifdef EDITOR_NATIVE_TOOLS
    bool focus = m_commandPaletteRequest;
    if (focus) {
        m_commandPaletteRequest = false;
        m_commandPaletteOpen = true;
        m_commandPaletteFilter[0] = 0;
    }
    if (!native::BeginModal("Command Palette", m_commandPaletteOpen, 750, 530))
        return;
    auto& form = controls::Form();
    form.Filter("Search", m_commandPaletteFilter, sizeof(m_commandPaletteFilter), focus);
#else
    if (!TaskWindowBlocking() && !ImGui::GetIO().WantTextInput && !ImGui::IsAnyItemActive() &&
        ImGui::GetIO().KeyCtrl && ImGui::IsKeyPressed(ImGuiKey_K, false) && !m_commandPaletteOpen)
        m_commandPaletteRequest = true;

    if (m_commandPaletteRequest) {
        m_commandPaletteRequest = false;
        m_commandPaletteOpen = true;
        m_commandPaletteFilter[0] = '\0';
        m_commandPaletteLastFilter.clear();
        m_commandPaletteSelected = 0;
        ImGui::OpenPopup("Command Palette");
    }
    if (!m_commandPaletteOpen)
        return;

    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::SetNextWindowSize(ImVec2(650.0f, 470.0f), ImGuiCond_Appearing);
    if (!ImGui::BeginPopupModal("Command Palette",
                                &m_commandPaletteOpen,
                                ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoResize))
        return;

    ImGui::TextDisabled("SCENE  /  CONTENT  /  BRUSHES  /  WORKSPACE");
    ImGui::SetNextItemWidth(-1.0f);
    if (ImGui::InputTextWithHint("##command_palette_filter",
                                 "Search actions, brushes, and panels...",
                                 m_commandPaletteFilter,
                                 sizeof(m_commandPaletteFilter))) {
        if (m_commandPaletteLastFilter != m_commandPaletteFilter)
            m_commandPaletteSelected = 0;
    }
    if (ImGui::IsWindowAppearing())
        ImGui::SetKeyboardFocusHere(-1);

#endif
    const std::string filter = m_commandPaletteFilter;
    if (m_commandPaletteLastFilter != filter) {
        m_commandPaletteSelected = 0;
        m_commandPaletteLastFilter = filter;
    }
    std::vector<const PaletteCommand*> matches;
    matches.reserve(std::size(kPaletteCommands));
    for (const PaletteCommand& command : kPaletteCommands)
        if (PaletteMatch(command, m_commandPaletteFilter))
            matches.push_back(&command);
    const auto commandEnabled = [this](PaletteAction action) {
        switch (action) {
        case PaletteAction::ImportAsset:
            return !m_projectRoot.empty() && !m_cookRunning && !m_bakeRunning;
        case PaletteAction::CreateLocator:
        case PaletteAction::CreatePointLight:
        case PaletteAction::CreateSpotLight:
        case PaletteAction::CreateCamera:
        case PaletteAction::CreateTerrain:
        case PaletteAction::CreateSpatialVolume:
        case PaletteAction::DrawSpatialVolumeBox:
            return m_world != nullptr && !m_cookRunning && !m_bakeRunning;
        case PaletteAction::ToggleTerrainBrush:
        case PaletteAction::TerrainRaise:
        case PaletteAction::TerrainLower:
        case PaletteAction::TerrainFlatten:
        case PaletteAction::TerrainSmooth:
            return m_world && TerrainGroupOf(m_selected) != UINT32_MAX && !m_cookRunning &&
                   !m_bakeRunning;
        case PaletteAction::ToggleScatterBrush:
        case PaletteAction::ToggleScatterErase:
        case PaletteAction::OpenPlacementGraph:
        case PaletteAction::OpenParticleSources:
            return m_world != nullptr && !m_cookRunning && !m_bakeRunning;
        case PaletteAction::EditSelectedPrefab: {
            std::string extension = std::filesystem::path(m_assetsSel).extension().string();
            std::transform(extension.begin(),
                           extension.end(),
                           extension.begin(),
                           [](unsigned char c) { return char(std::tolower(c)); });
            return extension == ".tour" && !m_cookRunning && !m_bakeRunning && !m_prefab.dirty;
        }
        case PaletteAction::FrameSelection:
            return m_world && (m_selected != UINT32_MAX || m_worldSelected);
        case PaletteAction::DeleteSelection:
        case PaletteAction::DuplicateSelection:
            return m_world && (m_selected != UINT32_MAX || !m_selection.empty()) &&
                   !m_cookRunning && !m_bakeRunning;
        case PaletteAction::BakeGi:
            return m_world && !SceneEmpty() && !m_cookRunning && !m_bakeRunning;
        default:
            return true;
        }
    };
#ifdef EDITOR_NATIVE_TOOLS
    std::vector<native::Row> rows;
    for (const auto* command : matches) {
        rows.push_back({std::to_string(int(command->action)),
                        {command->name,
                         command->shortcut[0] ? command->shortcut : command->category,
                         command->detail},
                        commandEnabled(command->action)});
    }
    auto event = form.List("Commands",
                           {{"Command", 215}, {"Shortcut", 100}, {"Description", 380}},
                           std::move(rows),
                           0,
                           true);
    native::End();
    if (event.activate)
        for (auto* item : matches) {
            if (event.key != std::to_string(int(item->action)) || !commandEnabled(item->action))
                continue;
            m_commandPaletteOpen = false;
            RunCommandPaletteAction(int(item->action));
            break;
        }
#else
    if (!matches.empty()) {
        if (ImGui::IsKeyPressed(ImGuiKey_DownArrow, false))
            m_commandPaletteSelected = (m_commandPaletteSelected + 1) % int(matches.size());
        if (ImGui::IsKeyPressed(ImGuiKey_UpArrow, false))
            m_commandPaletteSelected =
                (m_commandPaletteSelected + int(matches.size()) - 1) % int(matches.size());
    } else
        m_commandPaletteSelected = 0;

    ImGui::BeginChild("##command_palette_results", ImVec2(0.0f, 350.0f), true);
    int runAction = -1;
    for (size_t i = 0; i < matches.size(); ++i) {
        const PaletteCommand& command = *matches[i];
        const PaletteAction action = command.action;
        const bool enabled = commandEnabled(action);

        ImGui::BeginDisabled(!enabled);
        ImGui::PushID(int(action));
        const bool selected = int(i) == m_commandPaletteSelected;
        const bool clicked = ImGui::Selectable("##command", selected, 0, ImVec2(0.0f, 46.0f));
        const ImVec2 p = ImGui::GetItemRectMin();
        const ImVec2 size = ImGui::GetItemRectSize();
        ImDrawList* draw = ImGui::GetWindowDrawList();
        draw->AddText(
            ImVec2(p.x + 12.0f, p.y + 5.0f), ImGui::GetColorU32(ImGuiCol_Text), command.name);
        draw->AddText(ImVec2(p.x + 12.0f, p.y + 25.0f),
                      ImGui::GetColorU32(ImGuiCol_TextDisabled),
                      command.detail);
        const char* badge = command.shortcut[0] ? command.shortcut : command.category;
        const ImVec2 badgeSize = ImGui::CalcTextSize(badge);
        draw->AddText(ImVec2(p.x + size.x - badgeSize.x - 12.0f, p.y + 14.0f),
                      ImGui::GetColorU32(ImGuiCol_TextDisabled),
                      badge);
        if (clicked)
            runAction = int(action);
        ImGui::PopID();
        ImGui::EndDisabled();
    }
    if (matches.empty())
        ImGui::TextDisabled("No matching actions");
    ImGui::EndChild();
    ImGui::TextDisabled("Enter runs   Up/Down selects   Esc closes");

    if (runAction < 0 && !matches.empty() && ImGui::IsKeyPressed(ImGuiKey_Enter, false)) {
        const PaletteCommand& selected = *matches[size_t(m_commandPaletteSelected)];
        if (commandEnabled(selected.action))
            runAction = int(selected.action);
    }
    if (ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
        m_commandPaletteOpen = false;
        ImGui::CloseCurrentPopup();
    }
    if (runAction >= 0) {
        RunCommandPaletteAction(runAction);
        m_commandPaletteOpen = false;
        ImGui::CloseCurrentPopup();
    }
    ImGui::EndPopup();
#endif
}

void EditorApp::RunCommandPaletteAction(int actionValue) {
    const PaletteAction action = static_cast<PaletteAction>(actionValue);
    switch (action) {
    case PaletteAction::Save:
        ModalSave();
        break;
    case PaletteAction::Undo:
        Undo();
        break;
    case PaletteAction::Redo:
        Redo();
        break;
    case PaletteAction::OpenScene: {
        std::string path;
        if (NativeOpenFile(path) && !path.empty())
            OpenAnySceneFile(path);
        break;
    }
    case PaletteAction::OpenProject: {
        std::string path;
        if (NativePickFolder(path) && !path.empty())
            NewProjectOrOpen(path);
        break;
    }
    case PaletteAction::ImportAsset:
        m_showImportWindow = true;
        break;
    case PaletteAction::DeleteSelection:
        ModalDelete();
        break;
    case PaletteAction::DuplicateSelection:
        ModalDuplicate();
        break;
    case PaletteAction::TogglePanels:
        ModalUiToggle();
        break;
    case PaletteAction::ResetWorkspace:
        m_dockResetRequested = true;
        m_showViewportPanel = m_showWorldMapPanel = m_showOutlinerPanel = true;
        m_showAssetsPanel = m_showConsolePanel = m_showOverridesPanel = true;
        m_showInspectorPanel = m_showMaterialPanel = true;
        m_showReferencePanel = true;
        break;
    case PaletteAction::FrameSelection:
        FrameSelection();
        break;
    case PaletteAction::FrameAll:
        FrameAll();
        break;
    case PaletteAction::SelectMesh:
        m_selMode = SelMode::Mesh;
        ClearSubSelection();
        break;
    case PaletteAction::SelectFace:
        m_selMode = SelMode::Face;
        ClearSubSelection();
        break;
    case PaletteAction::SelectVertex:
        m_selMode = SelMode::Vertex;
        ClearSubSelection();
        break;
    case PaletteAction::GizmoMove:
        m_gizmoMode = GizmoMode::Translate;
        break;
    case PaletteAction::GizmoRotate:
        m_gizmoMode = GizmoMode::Rotate;
        break;
    case PaletteAction::GizmoScale:
        m_gizmoMode = GizmoMode::Scale;
        break;
    case PaletteAction::ModeLayout:
        SetMode(EditorMode::Layout);
        break;
    case PaletteAction::ModeLighting:
        SetMode(EditorMode::Lighting);
        break;
    case PaletteAction::ModeTest:
        SetMode(EditorMode::Test);
        break;
    case PaletteAction::ViewLit:
        ModalViewLit();
        break;
    case PaletteAction::ViewUnlit:
        ModalViewUnlit();
        break;
    case PaletteAction::ToggleTerrainBrush:
        if (!m_paintTerrain) {
            m_paintScatter = false;
            m_volumeBrushArmed = false;
            m_paintTerrain = true;
        } else
            m_paintTerrain = false;
        break;
    case PaletteAction::ToggleScatterBrush:
        if (!m_paintScatter) {
            m_paintTerrain = false;
            m_volumeBrushArmed = false;
            if (!m_placement.current()) {
                m_placement.pushUndo();
                m_placement.addGraph("");
                MarkPlacementDirty();
            }
            EnsureScatterMaskGraph();
            m_paintScatter = true;
            m_placement.showGraph = true;
        } else {
            m_paintScatter = false;
            m_scatterPaintLast = glm::vec2(-1e9f);
        }
        break;
    case PaletteAction::ToggleScatterErase:
        m_eraseScatter = !m_eraseScatter;
        break;
    case PaletteAction::TerrainRaise:
        m_paintOp = 0;
        m_paintTerrain = true;
        m_paintScatter = false;
        m_volumeBrushArmed = false;
        break;
    case PaletteAction::TerrainLower:
        m_paintOp = 1;
        m_paintTerrain = true;
        m_paintScatter = false;
        m_volumeBrushArmed = false;
        break;
    case PaletteAction::TerrainFlatten:
        m_paintOp = 2;
        m_paintTerrain = true;
        m_paintScatter = false;
        m_volumeBrushArmed = false;
        break;
    case PaletteAction::TerrainSmooth:
        m_paintOp = 3;
        m_paintTerrain = true;
        m_paintScatter = false;
        m_volumeBrushArmed = false;
        break;
    case PaletteAction::OpenPlacementGraph:
        if (!m_placement.current()) {
            m_placement.pushUndo();
            m_placement.addGraph("");
            MarkPlacementDirty();
        }
        m_placement.showGraph = true;
        break;
    case PaletteAction::OpenParticleSources:
        m_showParticleSourcePanel = true;
        break;
    case PaletteAction::EditSelectedPrefab:
        RequestOpenPrefab(m_assetsSel);
        break;
    case PaletteAction::CreateLocator:
        DraftCreateLocator();
        break;
    case PaletteAction::CreatePointLight:
        DraftCreateLight(false);
        break;
    case PaletteAction::CreateSpotLight:
        DraftCreateLight(true);
        break;
    case PaletteAction::CreateCamera:
        DraftCreateCamera();
        break;
    case PaletteAction::CreateTerrain:
        std::snprintf(
            m_terrainNameBuf, sizeof(m_terrainNameBuf), "%s", UniqueTerrainName().c_str());
        m_terrainMat = UINT32_MAX;
        m_showTerrainDialog = true;
        break;
    case PaletteAction::CreateSpatialVolume:
        DraftCreateSpatialVolume();
        break;
    case PaletteAction::DrawSpatialVolumeBox:
        m_volumeBrushArmed = !m_volumeBrushArmed;
        m_volumeBrushDragging = false;
        m_volumeBrushStage = 0;
        break;
    case PaletteAction::ShowInspector:
        m_workspace.Focus(Workspace::Inspector);
        m_showInspectorPanel = true;
        break;
    case PaletteAction::ShowViewport:
        m_showViewportPanel = true;
        break;
    case PaletteAction::ShowWorldMap:
        m_focusWorldMap = m_showWorldMapPanel = true;
        break;
    case PaletteAction::ShowOutliner:
        m_workspace.Focus(Workspace::Outliner);
        m_showOutlinerPanel = true;
        break;
    case PaletteAction::ShowAssets:
        m_workspace.Focus(Workspace::Assets);
        m_showAssetsPanel = true;
        break;
    case PaletteAction::ShowMaterial:
        m_workspace.Focus(Workspace::Material);
        m_showMaterialPanel = true;
        break;
    case PaletteAction::ShowReferences:
        m_workspace.Focus(Workspace::Reference);
        m_showReferencePanel = true;
        break;
    case PaletteAction::ShowOverrides:
        m_workspace.Focus(Workspace::Overrides);
        m_showOverridesPanel = true;
        break;
    case PaletteAction::ShowConsole:
        m_workspace.Focus(Workspace::Console);
        m_showConsolePanel = true;
        break;
    case PaletteAction::OpenOptions:
        m_showRenderSettingsPanel = true;
        break;
    case PaletteAction::BakeGi:
        BakeGI();
        break;
    }
}

// ---- Maya-like bottom status strip (process progress) --------------
// Always visible in UI mode: left = what is happening (task stage,
// sticky result, else Ready), right = determinate progress while a
// task reports fractions, else a reopen button for backgrounded
// tasks. Derived per frame from live state — no stored message.
// ---- THE VERB TOAST (the command feedback over the view panels' rect)
// The verb's friendly name — minimal (the action's word, not a dialog).
void EditorApp::ShowVerbToast(const EditCmd& c) {
    const char* v = "?";
    switch (c.verb) {
    case EditVerb::Translate:
        v = "move";
        break;
    case EditVerb::Rotate:
        v = "rotate";
        break;
    case EditVerb::Scale:
        v = "scale";
        break;
    case EditVerb::Rename:
        v = "rename";
        break;
    case EditVerb::Parent:
        v = "reparent";
        break;
    case EditVerb::CreateLight:
        v = "create light";
        break;
    case EditVerb::CreateTerrain:
        v = "create terrain";
        break;
    case EditVerb::Delete:
        v = "delete";
        break;
    case EditVerb::AssignMaterial:
        v = "assign material";
        break;
    case EditVerb::SetMatAttr:
        v = c.attr.empty() ? "material" : c.attr.c_str();
        break;
    case EditVerb::SetVisibility:
        v = "visibility";
        break;
    case EditVerb::SetLightAttr:
        v = c.lightAttr.empty() ? "light attr" : c.lightAttr.c_str();
        break;
    default:
        break;
    }
    m_verbToast = v;
    m_verbToastAge = 0.0f;
}

void EditorApp::DrawVerbToast() {
    if (m_verbToastAge < 0.0f)
        return;
    // ~1.6s lifetime, the last 0.4s fades out.
    constexpr float kToastLife = 1.6f;
    m_verbToastAge += m_editorDeltaTime;
    if (m_verbToastAge >= kToastLife) {
        m_verbToastAge = -1.0f;
        return;
    }
    const float alpha =
        m_verbToastAge < kToastLife - 0.4f ? 1.0f : (kToastLife - m_verbToastAge) / 0.4f;
    // The chip: centered over the ACTIVE viewport's rect, near the top
    // (above the content, below the chrome).
    const ViewportRect& vp = m_viewports[m_activeVp].rect;
    auto* dl = StageDraw();
#ifdef EDITOR_NATIVE_TOOLS
    const OverlayPoint ts{dl->Width(m_verbToast.c_str()), 15.f};
#else
    const OverlayPoint ts = ImGui::CalcTextSize(m_verbToast.c_str());
#endif
    // Scene rect is primary-window-local; ImGui draw lists are global.
    const OverlayPoint origin = StageOrigin();
    const OverlayPoint c(origin.x + vp.x + vp.w * 0.5f, origin.y + vp.y + 26.0f);
    const OverlayPoint bmin(c.x - ts.x * 0.5f - 10.0f, c.y - 4.0f);
    const OverlayPoint bmax(c.x + ts.x * 0.5f + 10.0f, c.y + ts.y + 4.0f);
    dl->AddRectFilled(bmin, bmax, IM_COL32(18, 22, 30, int(200 * alpha)), 5.0f);
    dl->AddRect(bmin, bmax, IM_COL32(120, 200, 255, int(120 * alpha)), 5.0f);
    dl->AddText(OverlayPoint(bmin.x + 10.0f, bmin.y + 3.0f),
                IM_COL32(220, 235, 255, int(235 * alpha)),
                m_verbToast.c_str());
}

void EditorApp::DrawStatusBar() {
#ifdef _WIN32
    static const char* modes[] = {"Layout", "Lighting", "Test", "Profile"};
    std::string status = modes[std::clamp(int(m_mode), 0, 3)];
    status += "    Ctrl+K Commands    ";
    const bool active = m_cookRunning || m_bakeRunning || m_dccPublishRunning;
    status += active ? (m_taskWindow.stage.empty() ? "Working..." : m_taskWindow.stage)
                     : (m_taskWindow.done ? m_taskWindow.result : "Ready");
    if (m_input.pen().inProximity && (m_paintTerrain || m_paintScatter))
        status += "    Pen " + std::to_string(int(100 * m_input.pen().pressure())) + "%";
    if (!m_verbToast.empty())
        status += "    " + m_verbToast;
    if (!m_consoleLines.empty())
        status += "    " + m_consoleLines.back();
    m_workspace.Status(status, m_taskWindow.wantOpen, active ? m_taskWindow.progress : -1.f);
#else
    const float vw = float(ImGui::GetIO().DisplaySize.x);
    const float vh = float(targetExtent.height);
    // The bar's own padding: the theme's 10px WindowPadding plus a
    // 24px strip clipped the text into the window's bottom edge (the
    // "collides with the bottom" report) — a tight (6,3) padding and
    // one line of breathing room (kEditorStatusH 28) keeps the text
    // off the edges.
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(6.0f, 3.0f));
    const auto mainPos = StageOrigin();
    ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
    ImGui::SetNextWindowPos(ImVec2(mainPos.x, mainPos.y + vh - kEditorStatusH), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(vw, kEditorStatusH), ImGuiCond_Always);
    if (!ImGui::Begin("##statusbar",
                      nullptr,
                      ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
                          ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoTitleBar |
                          ImGuiWindowFlags_NoScrollbar)) {
        ImGui::End();
        ImGui::PopStyleVar();
        return;
    }
    const bool running = m_cookRunning || m_bakeRunning;
    // THE MODE LEGEND (color-coded, always visible): which editor
    // mode is live + the F-keys that switch — the bottom bar's
    // persistent orientation row (the toolbar's number chips show
    // it too; this is the at-a-glance color code).
    {
        static const char* kModeNames[4] = {"1 LAYOUT", "2 LIGHTING", "3 TEST", "4 PROFILE"};
        // The mode color code: layout blue, lighting amber, test
        // green, profile violet (the chips + the legend agree).
        static const ImVec4 kModeColors[4] = {ImVec4(0.45f, 0.65f, 1.00f, 1.0f),
                                              ImVec4(1.00f, 0.75f, 0.30f, 1.0f),
                                              ImVec4(0.45f, 0.95f, 0.55f, 1.0f),
                                              ImVec4(0.80f, 0.60f, 1.00f, 1.0f)};
        const int mode = std::clamp(int(m_mode), 0, 3);
        ImGui::TextColored(kModeColors[mode], "%s", kModeNames[mode]);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Editor mode (keys 1-4 anywhere).\n"
                              "Layout: build. Lighting: the look + GI authoring.\n"
                              "Test: the run preview. Profile: capture + stats.");
        ImGui::SameLine(0.0f, 12.0f);
    }
    ImGui::TextDisabled("Ctrl+K Commands");
    if (m_input.pen().inProximity && (m_paintTerrain || m_paintScatter)) {
        ImGui::SameLine(0.0f, 10.0f);
        ImGui::TextDisabled("Pen %.0f%%", 100.0f * m_input.pen().pressure());
    }
    ImGui::SameLine(0.0f, 12.0f);
    // Reserve a right-side task/progress lane before drawing status text.
    // Long errors are clipped with a tooltip rather than pushing
    // interactive controls beyond the status bar window.
    const bool hasTask = m_taskWindow.wantOpen;
    const bool activeTask = running || m_dccPublishRunning;
    const float available = ImGui::GetContentRegionAvail().x;
    const float laneW = activeTask ? std::min(250.0f, std::max(90.0f, available * 0.45f))
                                   : (hasTask ? std::min(54.0f, available * 0.25f) : 0.0f);
    std::string status = activeTask
                             ? (!m_taskWindow.stage.empty() ? m_taskWindow.stage : "Working...")
                             : (m_taskWindow.done ? m_taskWindow.result : "Ready");
    if (!m_verbToast.empty())
        status += "  |  Last: " + m_verbToast;
    if (!m_consoleLines.empty())
        status += "  |  Console: " + m_consoleLines.back();
    const std::string fullStatus = status;
    const float textW = std::max(0.0f, available - laneW - 8.0f);
    if (ImGui::CalcTextSize(status.c_str()).x > textW) {
        const std::string ellipsis = "...";
        size_t lo = 0, hi = status.size();
        while (lo < hi) {
            const size_t mid = (lo + hi + 1) / 2;
            const std::string trial = status.substr(0, mid) + ellipsis;
            if (ImGui::CalcTextSize(trial.c_str()).x <= textW)
                lo = mid;
            else
                hi = mid - 1;
        }
        status = lo ? status.substr(0, lo) + ellipsis : "";
    }
    ImGui::BeginChild("##status_text",
                      ImVec2(textW, ImGui::GetFrameHeight()),
                      false,
                      ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    if (m_taskWindow.done && !activeTask)
        ImGui::TextColored(m_taskWindow.ok ? ImVec4(0.4f, 1.0f, 0.5f, 1.0f)
                                           : ImVec4(1.0f, 0.45f, 0.4f, 1.0f),
                           "%s",
                           status.c_str());
    else
        ImGui::TextUnformatted(status.c_str());
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("%s", fullStatus.c_str());
    ImGui::EndChild();
    if (activeTask || hasTask) {
        ImGui::SameLine();
        if (activeTask) {
            const float progressW = std::max(34.0f, laneW - (hasTask ? 52.0f : 0.0f));
            if (running && m_taskWindow.progress >= 0.0f)
                ImGui::ProgressBar(m_taskWindow.progress, ImVec2(progressW, 0), "");
            else
                ImGui::ProgressBar(-1.0f, ImVec2(progressW, 0), "...");
            if (hasTask)
                ImGui::SameLine();
        }
        if (hasTask && ImGui::SmallButton("Task"))
            ReopenTaskWindow();
        if (hasTask && ImGui::IsItemHovered())
            ImGui::SetTooltip("Reopen the operation log and result.");
    }
    ImGui::End();
    ImGui::PopStyleVar();
#endif
}

void EditorApp::DrawImportWindow() {
    if (!m_showImportWindow)
        return;
    if (controls::Start("Import Asset", &m_showImportWindow, 550, 360)) {
        controls::Note("%s", "Source file");
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SetNextItemWidth(-100.0f);
#endif
        controls::Edit("##import_source", m_importSourceBuf, sizeof(m_importSourceBuf));
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        if (controls::Button("Browse...")) {
            std::string picked;
            if (NativeOpenFile(picked) && !picked.empty())
                std::snprintf(m_importSourceBuf, sizeof(m_importSourceBuf), "%s", picked.c_str());
        }
        std::string ext = std::filesystem::path(m_importSourceBuf).extension().string();
        for (char& c : ext)
            c = char(std::tolower(static_cast<unsigned char>(c)));
        const bool supported = ext == ".gltf" || ext == ".glb" || ext == ".obj";
        controls::Heading("Import settings");
        if (ext == ".gltf")
            controls::Note("glTF: copies external buffers, images and "
                           "source dependencies into the project, then derives geometry, "
                           "materials and animations with persistent asset GUIDs.");
        else if (ext == ".glb")
            controls::Note("GLB: imports the binary model and its "
                           "embedded resources, deriving the runtime asset set.");
        else if (ext == ".obj")
            controls::Note("OBJ: imports geometry and linked MTL "
                           "dependencies; no skeletal animation is expected.");
        else
            controls::Note("Choose a supported model: .gltf, .glb, .obj.");
        controls::Check("Open imported model as active scene", &m_importOpenAfter);
        controls::Note("Unchecked: import into Assets without "
                       "replacing the current scene.");
        controls::Disable(!supported || m_projectRoot.empty() || m_cookRunning);
        if (controls::Button("Import")) {
            TaskWindowBegin("Import asset", "Importing source model...");
            TaskWindowStage("Copying dependencies and deriving assets...", 0.05f);
            const bool success = ImportAsset(m_importSourceBuf, m_importOpenAfter);
            TaskWindowFinish(
                success, success ? "Import complete." : "Import failed; see Console for details.");
            if (success)
                m_showImportWindow = false;
        }
        controls::Enable();
        if (m_projectRoot.empty())
            controls::Note("Open a project before importing.");
        controls::End();
    }
}

void EditorApp::DrawViewTools() {
    if (m_showViewTools) {
        if (controls::Start("Grid and snapping", &m_showViewTools, 440, 460)) {
            {
                float cell = m_gridSize;
                if (controls::Float("Grid cell (m)", &cell, 0.05f, 0.05f, 50.0f))
                    m_gridSize = std::max(cell, 0.05f);
                controls::Hint("Also the Shift-drag translate snap step.");
                int ext = int(m_gridExtent);
                if (controls::Integer("Grid half-extent (cells)", &ext, 2, 512))
                    m_gridExtent = uint32_t(std::clamp(ext, 2, 512));
            }
#ifndef EDITOR_NATIVE_TOOLS
            ImGui::Separator();
#endif
            {
                float gs = m_gizmoScale;
                if (controls::Float("Gizmo size", &gs, .01f, 0.02f, 0.3f))
                    m_gizmoScale = std::clamp(gs, 0.02f, 0.3f);
                controls::Hint("Screen-size factor of the camera distance (default 0.07, "
                               "half the original 0.14).");
                controls::Float("Rotate snap (deg)", &m_snapRotateDeg, 1.0f, 1.0f, 90.0f);
                controls::Float("Scale snap", &m_snapScaleStep, 0.01f, 0.01f, 1.0f);
                controls::Note("Shift while dragging = snap "
                               "(translate: grid cell)");
            }
#ifndef EDITOR_NATIVE_TOOLS
            ImGui::Separator();
#endif
            controls::End();
        }
    }
    if (m_showTileTools) {
        if (controls::Start("Viewport diagnostics", &m_showTileTools, 460, 440)) {
            // The retained engine visualizers inspect the actual deferred-
            // shadow tile lists (which also consume Forward+ lights). Their
            // GPU reads are available only in DS_DEBUG_VIZ builds, and only
            // the Live Lit viewport runs the full renderer.
#if defined(DS_DEBUG_VIZ)
            {
                const char* modes[] = {
                    "Off",
                    "Approximate count (phase 2)",
                    "Accurate count (phase 3)",
                    "Final light count (phase 4)",
                    "Overestimate (approx - accurate)",
                    "Cull stage (selected light)",
                    "List membership (selected light)",
                    "Visibility (selected light)",
                };
                int mode = int(m_dsTileVizMode);
                if (controls::Choice("Tile visualization", &mode, modes, 8)) {
                    m_dsTileVizMode = tour::DsDebugViz(mode);
                    if (mode != 0) {
                        ActiveViewMode() = ViewMode::Lit;
                        m_litView = 0;
                    }
                }
                if (mode != 0) {
                    controls::Check("Overlay on lit", &m_dsTileVizOverlay);
                    if (mode >= 1 && mode <= 4)
                        controls::Integer("Count heat ceiling",
                                          &m_dsTileVizCountCeil,
                                          1,
                                          int(smvk::kDsMaxLightsPerTile));
                    if (mode >= 5)
                        controls::Integer("Sorted light index", &m_dsTileVizLight);
                    m_dsTileVizLight = std::max(0, m_dsTileVizLight);
                    controls::Note("Requires deferred shadows; Live Lit viewport.");
                    controls::Note("Light index is phase-1 sorted, not outliner order.");
                    controls::Note("Diagnostic readout, not measured GPU time.");
                }
            }
#else
            {
                controls::Note("Build with -DTOURMALINE_DS_VIZ=ON");
                controls::Note("and compile the corresponding shaders.");
            }
#endif
            if (ActiveViewMode() == ViewMode::Meshlets) {
                const char* meshletModes[] = {"Random per meshlet", "Cone-cutoff heat"};
                controls::Choice("Meshlet color mode", &m_debugMeshletMode, meshletModes, 2);
            }
            controls::End();
        }
    }
    if (m_showTerrainTools && m_world && LiveViewViewport() >= 0) {
        if (controls::Start("Terrain preview", &m_showTerrainTools, 480, 640)) {
            if (!m_world->terrainSource.hasTerrain) {
                controls::Note("Select the folder containing terrain.meta");
                bool water = m_runConfig.terrainWaterLevel.has_value();
                if (controls::Check("Water plane", &water)) {
                    if (water)
                        m_runConfig.terrainWaterLevel = 0.f;
                    else
                        m_runConfig.terrainWaterLevel.reset();
                }
                if (m_runConfig.terrainWaterLevel)
                    controls::Float(
                        "Sea level", &*m_runConfig.terrainWaterLevel, .1f, -10000.f, 10000.f);
                if (controls::Button("Load terrain folder...")) {
                    std::string folder;
                    if (NativePickFolder(folder) && !folder.empty()) {
                        SetTerrainPreview(std::move(folder), std::nullopt);
                        m_proceduralGraph.show = true;
                    }
                }
            } else {
                const auto& field = m_world->terrainSource.hfield;
                auto& camera = m_editorCams[m_viewports[LiveViewViewport()].camIdx];
                if (!m_previewView)
                    m_previewView = std::array<float, 5>{camera.target.x,
                                                         camera.target.z,
                                                         camera.dist,
                                                         glm::degrees(camera.yaw),
                                                         glm::degrees(camera.pitch)};
                auto& v = *m_previewView;
#ifndef EDITOR_NATIVE_TOOLS
                ImGui::SetNextItemWidth(210.f);
#endif
                controls::Float("Target X", &v[0], .1f);
                controls::Float("Target Z", &v[1], .1f);
                controls::Float("Distance", &v[2], .2f, .1f, 50000.f);
                controls::Float("Yaw", &v[3], .5f, -360.f, 360.f);
                controls::Float("Pitch", &v[4], .5f, -360.f, 360.f);
                if (controls::Button("Frame terrain") &&
                    std::all_of(v.begin(), v.end(), [](float f) { return std::isfinite(f); })) {
                    const auto& meta = field.meta;
                    const float x = std::clamp(v[0], meta.originX, meta.originX + meta.worldSize);
                    const float z = std::clamp(v[1], meta.originZ, meta.originZ + meta.worldSize);
                    camera.target = {x, smvk::terrain::SampleHeight(field, x, z), z};
                    camera.dist = v[2];
                    camera.yaw = glm::radians(v[3]);
                    camera.pitch = glm::radians(std::clamp(v[4], -89.f, 89.f));
                }
#ifndef EDITOR_NATIVE_TOOLS
                ImGui::SameLine();
#endif
                if (controls::Button("From camera"))
                    m_previewView.reset();
            }
            controls::End();
        }
    }
}
void EditorApp::DrawMenuBar() {
    if (m_desktop.BeginMenu("File")) {
        // Project first (Unity/Unreal style): a project folder owns
        // content/, paks/, gi/ and its own .tourmaline/ cache. Imports
        // land in it and the editor shows them
        // pipeline — no manual staging.
        if (m_desktop.MenuItem(
                "New / Open Project...", nullptr, false, !m_cookRunning && !m_bakeRunning)) {
            std::string picked;
            if (NativePickFolder(picked) && !picked.empty())
                NewProjectOrOpen(picked);
        }
        if (!m_projectRoot.empty()) {
            if (m_desktop.MenuItem("New scene...", nullptr, false, !m_cookRunning))
                CreateSceneAsset(
                    (std::filesystem::path(m_projectRoot) / "content" / "scenes").generic_string());
            if (m_desktop.MenuItem("Import asset...", nullptr, false, !m_cookRunning))
                m_showImportWindow = true;
            m_desktop.TextDisabled("project: %s", m_projectName.c_str());
            m_desktop.Separator();
        }
        // Single entry point: native dialog (.gltf/.glb/.tour, in C:/),
        // dispatched by extension (tours replay into the stack; paks are
        // refused — they run in the App).
        // The source history agent is optional and entirely local. This
        // command only opens its browser UI; the editor remains usable
        // if the offline service is not installed or running.
        if (m_desktop.MenuItem("Browse source asset history...")) {
            constexpr const char* kHistoryUrl = "http://127.0.0.1:8765/";
            if (!SDL_OpenURL(kHistoryUrl)) {
                controls::Copy(kHistoryUrl);
                Log("Asset history: could not open browser; URL copied to clipboard.");
            }
        }
        m_desktop.Separator();
        if (m_desktop.MenuItem("Open file...", nullptr, false, !m_cookRunning && !m_bakeRunning)) {
            std::string picked;
            if (NativeOpenFile(picked) && !picked.empty())
                OpenAnySceneFile(picked);
        }
        if (m_desktop.MenuItem("Add scene reference...",
                               nullptr,
                               false,
                               m_world != nullptr && !m_cookRunning && !m_bakeRunning)) {
            // File browser pick (.gltf/.tour; the name defaults to the
            // path stem, the reference binds into its own namespace).
            std::string picked;
            if (NativeOpenFile(picked) && !picked.empty())
                AddSceneReference(picked, {});
        }
        if (!m_fullPrefabParentSnapshot.empty()) {
            m_desktop.Separator();
            if (m_desktop.MenuItem("Save prefab && return to scene"))
                RequestReturnFromPrefab(true);
            if (m_desktop.MenuItem("Discard prefab edits && return"))
                RequestReturnFromPrefab(false);
            m_desktop.Separator();
        }
        if (m_desktop.MenuItem("Save tour...",
                               nullptr,
                               false,
                               m_world != nullptr && !m_cookRunning && !m_bakeRunning)) {
            // The startup document is transient; an explicit Save tour
            // should offer a permanent project asset, not its temp path.
            const std::string saveDefault =
                !m_startupTempTour.empty() && TourTarget() == m_startupTempTour
                    ? (std::filesystem::path(m_projectRoot) / "content" / "scenes" /
                       "New Scene.tour")
                          .string()
                    : TourTarget();
            std::snprintf(m_savePathBuf, sizeof(m_savePathBuf), "%s", saveDefault.c_str());
#ifdef _WIN32
            std::string target;
            if (NativeSaveTourFile(target, m_savePathBuf) && !target.empty()) {
                if (SaveTourTo(target))
                    Log("Tour saved: " + target);
            }
#else
            m_showSaveDialog = true;
#endif
        }
        if (m_desktop.MenuItem("Save tour incremental",
                               "Ctrl+Alt+S",
                               false,
                               m_world != nullptr && !m_cookRunning && !m_bakeRunning))
            ModalSaveIncremental();
        if (m_desktop.MenuItem("Build / Export...",
                               "Ctrl+Shift+C",
                               false,
                               !m_projectRoot.empty() && !m_cookRunning && !m_bakeRunning))
            ModalExportProject();
        m_desktop.Separator();
        if (m_desktop.MenuItem("Close scene",
                               nullptr,
                               false,
                               m_world != nullptr && !m_cookRunning && !m_bakeRunning))
            CloseScene();
        m_desktop.Separator();
        if (m_desktop.MenuItem("Quit")) {
            if (m_tourDirty || m_ecotopes.dirty() || m_proceduralGraph.Dirty() ||
                m_stateGraph.Dirty() || m_audioGraph.Dirty() || m_projectExportDirty)
                m_showExitPrompt = true;
            else
                RequestClose();
        }
        m_desktop.EndMenu();
    }
    if (m_desktop.BeginMenu("Create")) {
        // Editor-authored punctual lights (point/spot): appended as world
        // nodes with pool definitions (undoable), persisted as
        // createLight/setLightAttr tour verbs so cooks replay them.
        const bool canCreate = m_world != nullptr;
        if (m_desktop.MenuItem("Point light", nullptr, false, canCreate))
            DraftCreateLight(false);
        if (m_desktop.MenuItem("Spot light", nullptr, false, canCreate))
            DraftCreateLight(true);
        if (m_desktop.MenuItem("Spatial Volume", nullptr, false, canCreate))
            DraftCreateSpatialVolume();
        if (m_desktop.MenuItem("Draw Spatial Volume Box", nullptr, m_volumeBrushArmed, canCreate)) {
            m_volumeBrushArmed = !m_volumeBrushArmed;
            m_volumeBrushDragging = false;
            m_volumeBrushStage = 0;
        }
        if (m_desktop.MenuItem("Convex volume (GI)", nullptr, false, canCreate))
            DraftCreateGiVolume();
        if (m_desktop.MenuItem("Cubemap capture (pinned)", nullptr, false, canCreate))
            DraftCreateCubemap();
        if (m_desktop.MenuItem("Camera", nullptr, false, canCreate))
            DraftCreateCamera();
        if (m_desktop.MenuItem("Audio source", nullptr, false, canCreate)) {
            // An emitter association (the AudioSource node type): a
            // plain transform + the node-local ::tour::SceneAudioSource
            // payload (volume/spatial distances + sound slots —
            // asset refs, never playing voices). Persisted as
            // createAudioSource + tabulated setAudioAttr/
            // addAudioSound lines; the emitter POSE resolves from
            // the node's global transform at use.
            DraftCreateAudioSource();
        }
        if (m_desktop.MenuItem("Audio room", nullptr, false, canCreate)) {
            // An environmental-reverb volume (docs/audio_graph.md):
            // a transform whose box is the room (the givolume
            // placement convention) + the node-local SceneAudioRoom
            // payload. Persisted as createNode -at audioRoom +
            // tabulated setAudioRoomAttr lines; a GI volume may
            // ALSO carry a room (one placement, two associations —
            // the inspector's Enable button attaches it).
            DraftCreateAudioRoom();
        }
        if (m_desktop.MenuItem("Locator", nullptr, false, canCreate)) {
            // A named bare transform (no mesh/light/pool) — a game
            // code anchor: spawn points, trigger zones, patrol
            // markers. Tour: createNode -at transform; the runtime
            // finds it by NAME (::tour::findNodeByName).
            DraftCreateLocator();
        }
        if (m_desktop.MenuItem("Terrain...", nullptr, false, canCreate)) {
            // Seed the dialog defaults (name, material) once per open.
            std::snprintf(
                m_terrainNameBuf, sizeof(m_terrainNameBuf), "%s", UniqueTerrainName().c_str());
            m_terrainMat = UINT32_MAX;
            m_showTerrainDialog = true;
        }
        if (m_desktop.MenuItem("Placement graph", nullptr, false, canCreate)) {
            // (The toolbar's old "New graph" button — creation belongs
            // here, the bar keeps the live overlays/actions.)
            m_placement.pushUndo();
            m_placement.addGraph("");
            MarkPlacementDirty();
        }
        if (m_desktop.MenuItem("Image...", nullptr, false, canCreate)) {
            // Maya file node: an image definition (path + sampling
            // settings) held OUTSIDE the DAG — editor-only state until
            // a material uses it.
            std::string picked;
            if (NativeOpenFile(picked, true) && !picked.empty())
                AddImageDef(picked);
        }
        // NOTE: cook assets (.gicook/.lmcook) are intentionally NOT
        // menu-creatable: they are an internal consequence of baking
        // (RecordBakeAssetsFromCook mints/updates them per scene).
        if (!canCreate)
            m_desktop.TextDisabled("open a scene first");
        m_desktop.EndMenu();
    }
    if (m_desktop.BeginMenu("Edit")) {
        if (m_desktop.MenuItem("Command Palette...", "Ctrl+K"))
            m_commandPaletteRequest = true;
        m_desktop.Separator();
        const std::string ul = UndoLabel();
        const std::string rl = RedoLabel();
        if (m_desktop.MenuItem(("Undo " + ul).c_str(), "Ctrl+Z", false, !ul.empty()))
            Undo();
        if (m_desktop.MenuItem(("Redo " + rl).c_str(), "Ctrl+Shift+Z", false, !rl.empty()))
            Redo();
        m_desktop.Separator();
        // Del-key twin (modal registry 'Del'): deletes the editor-created
        // content in the selection (created lights, terrain groups);
        // imports/references are refused with a log (ids must stay
        // stable — hide those instead).
        if (m_desktop.MenuItem("Delete selection",
                               "Del",
                               false,
                               m_world && (m_selected != UINT32_MAX || !m_selection.empty()) &&
                                   !m_cookRunning))
            ModalDelete();
        // Ctrl+D twin (modal registry 'Ctrl+D'): fresh Creates seeded
        // from the LIVE state of every selected duplicable node
        // (lights/cameras/cubemaps/GI volumes/transforms under the same
        // parent); imports/terrain are refused with a log.
        if (m_desktop.MenuItem("Duplicate selection",
                               "Ctrl+D",
                               false,
                               m_world && (m_selected != UINT32_MAX || !m_selection.empty()) &&
                                   !m_cookRunning))
            ModalDuplicate();
        if (m_desktop.MenuItem("Hide / unhide selection",
                               "Ctrl+H",
                               false,
                               m_world && !m_selection.empty() && !m_cookRunning))
            ModalToggleVisibility();
        m_desktop.Separator();
        // Collapse the stack to the current state: superseded per-node /
        // per-attr edits drop (their LAST occurrence already carries the
        // live state), the redo tail clears, the .tour lightens. Creates
        // and terrain paint stamps stay (structure / ordered bake). NOT
        // undoable — same contract as Maya's delete-history.
        if (m_desktop.MenuItem(
                ("Coalesce history (" + std::to_string(UndoDepth()) + " cmds)").c_str(),
                nullptr,
                false,
                UndoDepth() > 1)) {
            const size_t dropped = CoalesceHistory();
            Log("Coalesced history: " + std::to_string(UndoDepth()) + " commands kept, " +
                std::to_string(dropped) + " dropped (redo tail cleared).");
        }
#ifndef EDITOR_NATIVE_TOOLS
        if (!m_desktop.Active() && ImGui::IsItemHovered())
            ImGui::SetTooltip("Keeps only the last edit per node/attr "
                              "channel — the surviving state — so the tour replays "
                              "identically from fewer commands.");
#endif
        m_desktop.EndMenu();
    }
    if (m_desktop.BeginMenu("Geometry")) {
        if (m_desktop.MenuItem("Intersection curves / seam bake..."))
            m_showIntersectionToolsPanel = true;
        m_desktop.EndMenu();
    }
    if (m_desktop.BeginMenu("Mode")) {
        // vi-style modal operation: the ACTIVE mode's keymap interprets
        // keys (editor_modal.cpp); 1-4 switch modes from any mode.
        const struct {
            EditorMode m;
            const char* key;
            const char* hint;
        } modes[] = {
            {EditorMode::Layout, "1", "object editing: gizmos, selection"},
            {EditorMode::Lighting, "2", "sun/env + lightmap views"},
            {EditorMode::Test, "3", "cook, run in App, debug views"},
            {EditorMode::Profile, "4", "perf (stub)"},
        };
        for (const auto& e : modes)
            if (m_desktop.MenuItem(EditorModeName(e.m), e.key, m_mode == e.m))
                SetMode(e.m);
        m_desktop.Separator();
        m_desktop.TextDisabled("Modal (vi-style): the active mode interprets");
        m_desktop.TextDisabled("keys; the viewport legend shows the mode line.");
        m_desktop.Separator();
#if defined(TOURMALINE_EDITOR_GAME_LINKED)
        if (m_desktop.MenuItem(
                "Run linked game code", nullptr, false, m_world && !m_gameSession.Active()))
            m_gamePlayRequest = true;
        if (m_desktop.MenuItem("Stop linked game code", nullptr, false, m_gameSession.Active()))
            m_gamePlayRequest = false;
#else
        m_desktop.TextDisabled("Game entry: not statically linked");
#endif
        m_desktop.EndMenu();
    }
    // DCC actions belong in the application menu, not the Assets grid.
    // A multi-selection must never silently operate on just its last item.
    if (m_desktop.BeginMenu("DCC")) {
        std::error_code fileError;
        const bool oneAsset = m_assetsSelSet.size() == 1 && !m_assetsSel.empty() &&
                              m_assetsSelSet.front() == m_assetsSel &&
                              std::filesystem::is_regular_file(m_assetsSel, fileError);
        if (oneAsset)
            m_desktop.TextDisabled("%s",
                                   std::filesystem::path(m_assetsSel).filename().string().c_str());
        else
            m_desktop.TextDisabled("Select exactly one file in Assets");
        m_desktop.Separator();
        if (m_desktop.MenuItem("Open in DCC", nullptr, false, oneAsset))
            OpenAssetInDcc(m_assetsSel);
        if (m_desktop.MenuItem("Link DCC source...", nullptr, false, oneAsset))
            LinkAssetToDcc(m_assetsSel);
        if (m_desktop.MenuItem("Publish glTF", nullptr, false, oneAsset && !m_dccPublishRunning))
            PublishAssetFromDcc(m_assetsSel);
        if (m_desktop.MenuItem("Unlink DCC source", nullptr, false, oneAsset))
            UnlinkAssetFromDcc(m_assetsSel);
        m_desktop.EndMenu();
    }
    if (m_desktop.BeginMenu("Window")) {
        if (m_desktop.MenuItem("Particle lab", nullptr, m_desktop.control.lab))
            SetParticleLab(!m_desktop.control.lab);
        if (m_desktop.Active()) {
            if (m_desktop.BeginMenu("Move panel")) {
                for (unsigned i = 0; i < Workspace::Count; ++i) {
                    auto t = Workspace::Tool(i);
                    if (!m_desktop.BeginMenu(Workspace::Labels[i]))
                        continue;
                    const char* sides[] = {"Dock left", "Dock right", "Dock below", "Float"};
                    for (int j = 0; j <= Workspace::Detached; ++j)
                        if (m_desktop.MenuItem(
                                sides[j], nullptr, m_workspace.settings.dock[i] == j))
                            m_workspace.MoveTool(t, Workspace::Side(j));
                    m_desktop.EndMenu();
                }
                m_desktop.EndMenu();
            }
            if (m_desktop.BeginMenu("Lab controls")) {
                if (m_desktop.MenuItem("Show", nullptr, m_desktop.Visible())) {
                    if (m_desktop.Visible())
                        m_desktop.Hide();
                    else
                        m_desktop.ShowLab();
                }
                if (m_desktop.MenuItem("Left", nullptr, m_desktop.Side() == Desktop::Dock::Left))
                    m_desktop.SetDock(Desktop::Dock::Left);
                if (m_desktop.MenuItem("Right", nullptr, m_desktop.Side() == Desktop::Dock::Right))
                    m_desktop.SetDock(Desktop::Dock::Right);
                if (m_desktop.MenuItem(
                        "Float", nullptr, m_desktop.Side() == Desktop::Dock::Floating))
                    m_desktop.SetDock(Desktop::Dock::Floating);
                if (m_desktop.MenuItem("Hide"))
                    m_desktop.Hide();
                m_desktop.EndMenu();
            }
            m_desktop.Separator();
        }
        m_desktop.MenuItem("Import Asset", nullptr, &m_showImportWindow);
        m_desktop.MenuItem("Viewport", nullptr, &m_showViewportPanel);
        m_desktop.MenuItem(
            "World Map", m_mode == EditorMode::Test ? nullptr : "C", &m_showWorldMapPanel);
        m_desktop.MenuItem("Outliner", nullptr, &m_showOutlinerPanel);
        m_desktop.MenuItem("Reference", nullptr, &m_showReferencePanel);
        m_desktop.MenuItem("Assets", nullptr, &m_showAssetsPanel);
        m_desktop.MenuItem("Console", nullptr, &m_showConsolePanel);
        m_desktop.MenuItem("Overrides", nullptr, &m_showOverridesPanel);
        m_desktop.MenuItem("Inspector", nullptr, &m_showInspectorPanel);
        m_desktop.MenuItem("Material", nullptr, &m_showMaterialPanel);
        m_desktop.Separator();
        if (m_desktop.MenuItem("Reset dock layout")) {
            m_dockResetRequested = true;
            m_showViewportPanel = true;
            m_showWorldMapPanel = true;
            m_showOutlinerPanel = true;
            m_showReferencePanel = true;
            m_showAssetsPanel = true;
            m_showConsolePanel = true;
            m_showOverridesPanel = true;
            m_showInspectorPanel = true;
            m_showMaterialPanel = true;
        }
        m_desktop.EndMenu();
    }
    if (m_desktop.BeginMenu("View")) {
        m_desktop.TextDisabled("Debug views: F1..F6, F8..F11. P parents"
                               " the selection; Z toggles wireframe in Layout.");
        // Shading: the GI tri-view (the bake workflow's three looks),
        // ONE block — the old F1/F2 pair ("Unlit"/"Lit") duplicated
        // these (same ViewMode targets; the tri-view adds the ambient
        // split below). Unlit (albedo) = pure albedo; Fully Lit
        // renders the baked GI sources (world field + convex volumes
        // + cubemaps); Realtime Lit = the analytic look (direct sun +
        // sky IBL, no bake). The latter two both ride the Lit frame;
        // the difference is the ambient source (SetAmbientMode All vs
        // SkyIbl, driven every frame with the debug views).
        if (m_desktop.MenuItem("Unlit (albedo)", "F2", ActiveViewMode() == ViewMode::Unlit))
            ActiveViewMode() = ViewMode::Unlit;
        if (m_desktop.MenuItem(
                "Fully Lit (with GI)", "F1", ActiveViewMode() == ViewMode::Lit && m_litView == 0))
            ModalViewLit();
        if (m_desktop.MenuItem(
                "Realtime Lit", nullptr, ActiveViewMode() == ViewMode::Lit && m_litView == 1)) {
            ActiveViewMode() = ViewMode::Lit;
            m_litView = 1;
        }
        m_desktop.Separator();
        if (m_desktop.MenuItem("Meshlets", "F3", ActiveViewMode() == ViewMode::Meshlets))
            ModalViewMeshlets();
        if (m_desktop.MenuItem(
                "Shadow cascade coverage", "F4", ActiveViewMode() == ViewMode::Cascades))
            ActiveViewMode() = ViewMode::Cascades;
        if (m_desktop.MenuItem("LODs", "F5", ActiveViewMode() == ViewMode::Lods))
            ActiveViewMode() = ViewMode::Lods;
        if (m_desktop.MenuItem("Vertex colors", "F6", ActiveViewMode() == ViewMode::VertexColors))
            ActiveViewMode() = ViewMode::VertexColors;
        if (m_desktop.MenuItem("Parallax (POM)", "F11", ActiveViewMode() == ViewMode::Pom))
            ActiveViewMode() = ViewMode::Pom;
        if (m_desktop.MenuItem(
                "Baked irradiance", "F8", ActiveViewMode() == ViewMode::Baked, m_world != nullptr))
            ModalViewBaked();

        m_desktop.MenuItem("Viewport diagnostics...", nullptr, &m_showTileTools);
        m_desktop.Separator();
        if (m_desktop.MenuItem(
                "Isolate Selected", "Ctrl+1", m_isolateVisibility.active(), m_world != nullptr))
            ModalIsolateSelect();
#ifndef EDITOR_NATIVE_TOOLS
        if (!m_desktop.Active())
            ImGui::SetItemTooltip("Temporarily show only selected nodes and "
                                  "their descendants. Ctrl+1 again (or with no selection) "
                                  "restores authored visibility; not saved to the scene.");
#endif
        if (m_desktop.MenuItem("Wireframe (hidden-line)", "Z (Layout)", m_wireframeAll))
            ModalWireframeToggle();
#ifndef EDITOR_NATIVE_TOOLS
        if (!m_desktop.Active())
            ImGui::SetItemTooltip("Line polygon mode over the Fill depth"
                                  "prepass — lines never draw over the objects in front.");
#endif
        m_desktop.Separator();
        // Frame-time histogram (View menu only; F12 stays unbound — a
        // debugger breakpoint hotkey): the shared profiler state + a
        // separate full-width bottom strip drawn at the end of DrawUI.
        // Zero cost while disabled.
        if (m_desktop.MenuItem(
                "Frame-time histogram", nullptr, tour::profiler::FrameHistogramEnabled()))
            ModalFrameHistogramToggle();
#ifndef EDITOR_NATIVE_TOOLS
        if (!m_desktop.Active())
            ImGui::SetItemTooltip("Live frame-time distribution (last 1024"
                                  " frames): a full-width horizontal bucket graph pinned to the"
                                  " bottom of the viewport, with avg/p50/p95/p99/max.");
#endif
        m_desktop.Separator();
        if (m_desktop.MenuItem("Single viewport", "V", m_vpLayout == 0) && m_vpLayout != 0)
            ModalVpLayoutToggle();
        if (m_desktop.MenuItem("Quad viewports (4 panels)", "V", m_vpLayout == 1) &&
            m_vpLayout != 1)
            ModalVpLayoutToggle();
        if (m_desktop.BeginMenu("Panels")) {
            m_desktop.MenuItem("Viewport", nullptr, &m_showViewportPanel);
            m_desktop.MenuItem(
                "World Map", m_mode == EditorMode::Test ? nullptr : "C", &m_showWorldMapPanel);
            m_desktop.MenuItem("Outliner", nullptr, &m_showOutlinerPanel);
            m_desktop.MenuItem("Reference", nullptr, &m_showReferencePanel);
            m_desktop.MenuItem("Assets", nullptr, &m_showAssetsPanel);
            m_desktop.MenuItem("Console", nullptr, &m_showConsolePanel);
            m_desktop.MenuItem("Overrides", nullptr, &m_showOverridesPanel);
            m_desktop.MenuItem("Inspector", nullptr, &m_showInspectorPanel);
            m_desktop.MenuItem("Material", nullptr, &m_showMaterialPanel);
            m_desktop.EndMenu();
        }
        if (m_desktop.MenuItem("Reset dock layout")) {
            m_dockResetRequested = true;
            // A reset restores the default workspace, including closed tools.
            m_showViewportPanel = true;
            m_showWorldMapPanel = true;
            m_showOutlinerPanel = true;
            m_showAssetsPanel = true;
            m_showConsolePanel = true;
            m_showOverridesPanel = true;
            m_showInspectorPanel = true;
            m_showMaterialPanel = true;
        }
#ifndef EDITOR_NATIVE_TOOLS
        if (!m_desktop.Active())
            ImGui::SetItemTooltip("Restore the default Viewport, Outliner, "
                                  "Assets, Console, Overrides, Inspector and Material positions.");
#endif
        m_desktop.Separator();
        m_desktop.MenuItem("Ground grid", nullptr, &m_showGrid);
        m_desktop.MenuItem("Grid and snapping...", nullptr, &m_showViewTools);
        if (m_desktop.MenuItem("UV0", "F9", ActiveViewMode() == ViewMode::Uv0))
            ActiveViewMode() = ViewMode::Uv0;
        if (m_desktop.MenuItem("UV1 (lightmap)", "F10", ActiveViewMode() == ViewMode::Uv1))
            ActiveViewMode() = ViewMode::Uv1;
        m_desktop.Separator();
        if (m_desktop.MenuItem(("UV inset: " + std::string(SecondViewName(m_secondView))).c_str(),
                               "Shift+F5 (LIGHTING)"))
            ModalUvInsetCycle();
        m_desktop.Separator();
        if (m_desktop.MenuItem(
                "Translate gizmo", "W (Layout/Lighting)", m_gizmoMode == GizmoMode::Translate))
            m_gizmoMode = GizmoMode::Translate;
        if (m_desktop.MenuItem(
                "Rotate gizmo", "E (Layout/Lighting)", m_gizmoMode == GizmoMode::Rotate))
            m_gizmoMode = GizmoMode::Rotate;
        if (m_desktop.MenuItem(
                "Scale gizmo", "R (Layout/Lighting)", m_gizmoMode == GizmoMode::Scale))
            m_gizmoMode = GizmoMode::Scale;
        m_desktop.Separator();
        if (m_desktop.MenuItem(
                "Classic Transpose line (object only)", nullptr, m_transposeEnabled) &&
            !m_transposeDrag) {
            m_transposeEnabled = !m_transposeEnabled;
            m_transposeOwner = UINT32_MAX;
        }
        if (m_transposeEnabled && m_desktop.MenuItem("Reset Transpose line") && !m_transposeDrag)
            m_transposeOwner = UINT32_MAX;
        m_desktop.Separator();
        if (m_desktop.MenuItem("Selection radial...", "Q"))
            m_showSelRadial = true;
        if (m_desktop.MenuItem("Select: Mesh", "Q > 1", m_selMode == SelMode::Mesh)) {
            m_selMode = SelMode::Mesh;
            ClearSubSelection();
        }
        if (m_desktop.MenuItem("Select: Face", "Q > 2", m_selMode == SelMode::Face)) {
            m_selMode = SelMode::Face;
            ClearSubSelection();
        }
        if (m_desktop.MenuItem("Select: Vertex", "Q > 3", m_selMode == SelMode::Vertex)) {
            m_selMode = SelMode::Vertex;
            ClearSubSelection();
        }
        m_desktop.TextDisabled("mode: %s (highlight only)", SelModeName(m_selMode));
        m_desktop.Separator();
        if (m_desktop.MenuItem("Frame selection", "F (Layout/Lighting)"))
            FrameSelection();
        if (m_desktop.MenuItem("Frame all", "Shift+F (Layout/Lighting)"))
            FrameAll();
        // The old floating UV editor is retired; UV0/UV1 use the
        // current viewport modes and the integrated inset.
        m_desktop.Separator();
        if (m_desktop.BeginMenu("Node Editor")) {
            if (m_desktop.MenuItem("Particle lab", nullptr, m_desktop.control.lab))
                SetParticleLab(!m_desktop.control.lab);
            m_desktop.MenuItem("State machine", nullptr, &m_stateGraph.show);
            m_desktop.MenuItem("Procedural", nullptr, &m_proceduralGraph.show);
            m_desktop.MenuItem("Placement", nullptr, &m_placement.showGraph);
            m_desktop.MenuItem("Particle sources", nullptr, &m_showParticleSourcePanel);
            m_desktop.MenuItem("Scene plugs", nullptr, &m_showPlugGraph);
            m_desktop.MenuItem("Audio", nullptr, &m_audioGraph.show);
            m_desktop.EndMenu();
        }
        m_desktop.MenuItem(
            "Terrain preview...", nullptr, &m_showTerrainTools, m_world && LiveViewViewport() >= 0);
        m_desktop.MenuItem("Component Spreadsheet...", nullptr, &m_showComponentTable);
        if (m_desktop.MenuItem("Prefab World...", nullptr, m_showPrefabWindow)) {
            if (m_desktop.control.lab)
                SetParticleLab(false);
            if (m_showPrefabWindow && m_prefab.dirty)
                m_prefab.error = "Save or Revert unsaved prefab edits before closing.";
            else
                m_showPrefabWindow = !m_showPrefabWindow;
        }
        if (m_desktop.MenuItem("Reference editor...", nullptr, m_showReferencesPanel))
            m_showReferencesPanel = !m_showReferencesPanel;
        if (m_desktop.MenuItem("Path editor...", nullptr, m_showPathsPanel))
            m_showPathsPanel = !m_showPathsPanel;
        m_desktop.Separator();
        m_desktop.MenuItem("Selection wire overlay", nullptr, &m_wireOverlay);
        if (m_desktop.MenuItem("Light gizmos", "L", m_showLightGizmos))
            m_showLightGizmos = !m_showLightGizmos;
        if (m_desktop.MenuItem("GI volume boxes", nullptr, m_showGiVolumeGizmos))
            m_showGiVolumeGizmos = !m_showGiVolumeGizmos;
        if (m_desktop.MenuItem("Audio room boxes", nullptr, m_showAudioRoomGizmos))
            m_showAudioRoomGizmos = !m_showAudioRoomGizmos;
        if (m_desktop.MenuItem("Cubemap capture markers", nullptr, m_showCubemapGizmos))
            m_showCubemapGizmos = !m_showCubemapGizmos;
        // GI VISUALIZATION CLUSTER — ONE entry: the probe-viz window
        // owns every probe/density toggle (overlay on/off, octahedra
        // markers, rings, labels, density previews, sizes, distances).
        // The individual items used to live here too — that was the
        // duplicated-entries state; the window is the single control
        // surface for this cluster now.
        if (m_desktop.MenuItem("GI probe viz...", nullptr, m_showGiVizWindow))
            m_showGiVizWindow = !m_showGiVizWindow;
#ifndef EDITOR_NATIVE_TOOLS
        if (!m_desktop.Active() && ImGui::IsItemHovered())
            ImGui::SetTooltip("Legend + controls: the probe overlay,\n"
                              "octahedra markers, labels, density previews,\n"
                              "sizes/distances, and the probe counts (in level /\n"
                              "in view / per octree level) — LIGHTING only.");
#endif
        // (The WYSIWYG live view needs NO toggle anymore: it IS the Lit
        // view mode (F1) — the active viewport in Lit renders through the
        // engine's full pipeline. Every other mode (F2 Unlit, F3..) is
        // the editor's own approximation pass, exactly as before.)
        if (m_desktop.MenuItem("Camera frustums", nullptr, m_showCameraGizmos))
            m_showCameraGizmos = !m_showCameraGizmos;
        m_desktop.Separator();
        {
            // Convex GI volume preview (LIGHTING 'J'): off/wire/
            // solid/probes/lattice (the probe mode draws the dense
            // bake lattice — coverage: green = baked nonzero, red =
            // zero/invalid; the lattice mode draws the AUTHORED
            // defs' would-be grids as instanced 3D spheres —
            // location/density BEFORE any bake).
            const char* cvNames[5] = {"Off", "Wireframe", "Solid", "Probes", "Lattice (pre-bake)"};
            if (m_desktop.BeginMenu("GI volumes (J)")) {
                for (int i = 0; i < 5; ++i)
                    if (m_desktop.MenuItem(cvNames[i], nullptr, m_giVolumePreviewMode == i))
                        m_giVolumePreviewMode = i;
                m_desktop.EndMenu();
            }
        }
        if (m_desktop.MenuItem("Workspace panels", "I", m_uiMode))
            ModalUiToggle();
        if (m_desktop.MenuItem("Cook & bake window", nullptr, m_showCookWindow))
            m_showCookWindow = !m_showCookWindow;
        m_desktop.EndMenu();
    }

    if (m_desktop.BeginMenu("Options")) {
        if (m_desktop.MenuItem("Open Options...", nullptr, m_showRenderSettingsPanel))
            m_showRenderSettingsPanel = true;
        m_desktop.EndMenu();
    }

#ifdef EDITOR_NATIVE_TOOLS
    DrawTaskWindow();
    if (native::BeginModal("Save scene changes?", m_showExitPrompt, 480, 390)) {
        if (m_projectExportDirty)
            controls::Note("The export profile has unsaved changes.");
        if (m_stateGraph.Dirty())
            controls::Note("The state machine has unsaved changes.");
        if (m_audioGraph.Dirty())
            controls::Note("The audio graph has unsaved changes.");
        if (m_proceduralGraph.Dirty())
            controls::Note("The procedural graph has unsaved changes.");
        if (m_ecotopes.dirty())
            controls::Note("World channel settings or paint have unsaved changes.");
        if (m_tourDirty)
            controls::Note("The current scene has unsaved changes.");
        controls::Note("Save all changes before closing the editor?");
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::Separator();
#endif
        if (controls::Button("Save and exit")) {
            std::string recipePath;
            if ((!m_projectExportDirty || SaveProjectExportRecipe(recipePath)) &&
                (!m_proceduralGraph.Dirty() || m_proceduralGraph.Save()) &&
                (!m_stateGraph.Dirty() || m_stateGraph.Save()) &&
                (!m_audioGraph.Dirty() || m_audioGraph.Save({m_assetDb, m_projectRoot})) &&
                (!m_ecotopes.dirty() || m_ecotopes.save()) && (!m_tourDirty || SaveTour())) {
                m_showExitPrompt = false;
                RequestClose();
            } else
                Log("Exit canceled: scene could not be saved.");
        }
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        if (controls::Button("Discard")) {
            m_discardOnExit = true;
            m_showExitPrompt = false;
            RequestClose();
        }
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::SameLine();
#endif
        if (controls::Button("Cancel"))
            m_showExitPrompt = false;
        native::End();
    }
    if (m_showRecoverDialog) {
        m_showRecoverDialog = false;
        m_recoverArmed = true;
    }
    DrawRecoverDialog();
    DrawCreateTerrainDialog();
#else
    if (m_showSaveDialog) {
        ImGui::OpenPopup("Save tour as");
        m_showSaveDialog = false;
    }
    DrawSaveDialog();
    // Esc exit confirmation: only opened for unsaved scene changes.
    // No implicit write occurs on Cancel or Discard.
    if (m_showExitPrompt) {
        ImGui::OpenPopup("Save scene changes?");
        m_showExitPrompt = false;
    }
    ui::PrepareSystemModal();
    if (ImGui::BeginPopupModal("Save scene changes?",
                               nullptr,
                               ui::kSystemModalFlags | ImGuiWindowFlags_AlwaysAutoResize)) {
        if (ui::SystemModalCloseRequested())
            ImGui::CloseCurrentPopup(); // OS X is Cancel, never Discard
        else {
            if (m_projectExportDirty)
                ImGui::TextWrapped("The export profile has unsaved changes.");
            if (m_stateGraph.Dirty())
                ImGui::TextWrapped("The state machine has unsaved changes.");
            if (m_audioGraph.Dirty())
                ImGui::TextWrapped("The audio graph has unsaved changes.");
            if (m_proceduralGraph.Dirty())
                ImGui::TextWrapped("The procedural graph has unsaved changes.");
            if (m_ecotopes.dirty())
                ImGui::TextWrapped("World channel settings or paint have unsaved changes.");
            if (m_tourDirty)
                ImGui::TextWrapped("The current scene has unsaved changes.");
            ImGui::TextWrapped("Save the scene before closing Tourmaline Editor?");
            ImGui::Separator();
            if (ImGui::Button("Save and exit", ImVec2(140, 0))) {
                std::string recipePath;
                if ((!m_projectExportDirty || SaveProjectExportRecipe(recipePath)) &&
                    (!m_proceduralGraph.Dirty() || m_proceduralGraph.Save()) &&
                    (!m_stateGraph.Dirty() || m_stateGraph.Save()) &&
                    (!m_audioGraph.Dirty() || m_audioGraph.Save({m_assetDb, m_projectRoot})) &&
                    (!m_ecotopes.dirty() || m_ecotopes.save()) && (!m_tourDirty || SaveTour())) {
                    ImGui::CloseCurrentPopup();
                    RequestClose();
                } else
                    Log("Exit canceled: scene could not be saved.");
            }
            ImGui::SameLine();
            if (ImGui::Button("Discard", ImVec2(90, 0))) {
                m_discardOnExit = true;
                ImGui::CloseCurrentPopup();
                RequestClose();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel", ImVec2(90, 0)))
                ImGui::CloseCurrentPopup();
        }
        ImGui::EndPopup();
    }

    if (m_showRecoverDialog) {
        ImGui::OpenPopup("Recover autosave");
        m_showRecoverDialog = false;
        m_recoverArmed = true;
    }
    DrawRecoverDialog();
    if (m_showTerrainDialog)
        ImGui::OpenPopup("Create Terrain");
    // m_showTerrainDialog stays true while the modal is up (the dialog
    // clears it on Create/Cancel); OpenPopup is idempotent.
    DrawCreateTerrainDialog();
    // Blocking task window (cook / bake / publish progress): drawn last
    // so its modal sits on top of every other popup.
    DrawTaskWindow();
#endif
    // (The startup project dialog is RETIRED with the editor/launcher
    // split: EditorLauncher owns project selection; the editor boots
    // straight into the --project pick.)
}

// Compact, icon-led authoring toolbar. Tool actions reuse the editor's
// existing selection/gizmo/mode commands, preserving keyboard shortcuts.
float EditorApp::DrawToolTabs(float top) {
#ifdef _WIN32
    const bool running = m_bakeRunning || m_cookRunning;
    unsigned checks = (1u << (Workspace::Mesh + int(m_selMode))) |
                      (1u << (Workspace::Move + int(m_gizmoMode))) |
                      (1u << (Workspace::Layout + int(m_mode))) |
                      (unsigned(m_transposeEnabled) << Workspace::Transpose) |
                      (unsigned(m_proceduralGraph.show) << Workspace::Graph) |
                      (unsigned(m_desktop.control.lab) << Workspace::Lab);
    const auto action = m_workspace.Toolbar(m_uiMode, checks, running || !SceneEmpty());
    if (action <= Workspace::Vertex && int(m_selMode) != action) {
        m_selMode = SelMode(action);
        ClearSubSelection();
    } else if (action >= Workspace::Move && action <= Workspace::Scale)
        m_gizmoMode = GizmoMode(action - Workspace::Move);
    else if (action >= Workspace::Layout && action <= Workspace::Profile &&
             int(m_mode) != action - Workspace::Layout)
        SetMode(EditorMode(action - Workspace::Layout));
    else
        switch (action) {
        case Workspace::Frame:
            FrameSelection();
            break;
        case Workspace::Clear:
            ClearSelection();
            break;
        case Workspace::Transpose:
            if (!m_transposeDrag) {
                m_transposeEnabled = !m_transposeEnabled;
                m_transposeOwner = UINT32_MAX;
            }
            break;
        case Workspace::GI:
            if (running)
                ReopenTaskWindow();
            else
                BakeGI();
            break;
        case Workspace::Commands:
            m_commandPaletteRequest = true;
            break;
        case Workspace::Task:
            ReopenTaskWindow();
            break;
        case Workspace::Lab:
            SetParticleLab(!m_desktop.control.lab);
            break;
        case Workspace::Graph:
            m_proceduralGraph.show = !m_proceduralGraph.show;
            break;
        default:
            break;
        }
    return m_uiMode ? float(m_workspace.ToolbarHeight()) : 0;
#else
    constexpr float h = 58.0f;
    const auto mainPos = StageOrigin();
    ImGui::SetNextWindowViewport(ImGui::GetMainViewport()->ID);
    ImGui::SetNextWindowPos(ImVec2(mainPos.x, mainPos.y + top), ImGuiCond_Always);
    ImGui::SetNextWindowSize(ImVec2(float(ImGui::GetIO().DisplaySize.x), h), ImGuiCond_Always);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(9.0f, 4.0f));
    if (!ImGui::Begin("##toptoolbar",
                      nullptr,
                      ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoMove |
                          ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoResize |
                          ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoScrollbar |
                          ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoNav)) {
        ImGui::End();
        ImGui::PopStyleVar();
        return 0.0f;
    }
    // Each caption belongs to its own button hitbox, not a detached
    // keyboard-legend row. This also keeps tooltips on the whole tool.
    const auto tool =
        [&](const char* id, IconType icon, bool active, const char* caption, const char* tooltip) {
            ImGui::PushID(id);
            const ImVec2 size(49.0f, 46.0f);
            const bool pressed = ImGui::InvisibleButton("##tool", size);
            const bool hover = ImGui::IsItemHovered();
            const ImVec2 p = ImGui::GetItemRectMin();
            ImDrawList* dl = ImGui::GetWindowDrawList();
            if (active || hover) {
                dl->AddRectFilled(p,
                                  ImVec2(p.x + size.x, p.y + size.y),
                                  active ? IM_COL32(111, 71, 33, 255) : IM_COL32(67, 70, 72, 255),
                                  3.0f);
                dl->AddRect(p,
                            ImVec2(p.x + size.x, p.y + size.y),
                            active ? IM_COL32(237, 157, 73, 255) : IM_COL32(100, 104, 106, 255),
                            3.0f);
            }
            const ImVec2 a(p.x + 12.0f, p.y + 2.0f);
            const ImVec2 b(a.x + 25.0f, a.y + 25.0f);
            const IconTex& image = m_icons[size_t(icon)];
            if (image.imgui != 0)
                dl->AddImage(image.imgui,
                             a,
                             b,
                             ImVec2(0, 0),
                             ImVec2(1, 1),
                             active ? IM_COL32(255, 220, 171, 255) : IM_COL32(214, 218, 219, 255));
            else
                DrawAssetIconFallback(dl, a, 25.0f, icon);
            const ImVec2 labelSize = ImGui::CalcTextSize(caption);
            dl->AddText(ImVec2(p.x + (size.x - labelSize.x) * 0.5f, p.y + 30.0f),
                        IM_COL32(210, 213, 217, 255),
                        caption);
            if (hover)
                ImGui::SetTooltip("%s", tooltip);
            ImGui::PopID();
            return pressed;
        };
    const auto next = []() { ImGui::SameLine(0.0f, 3.0f); };
    const auto split = []() {
        ImGui::SameLine(0.0f, 8.0f);
        const ImVec2 pos = ImGui::GetCursorScreenPos();
        ImGui::GetWindowDrawList()->AddLine(ImVec2(pos.x + 2.0f, pos.y + 2.0f),
                                            ImVec2(pos.x + 2.0f, pos.y + 44.0f),
                                            ImGui::GetColorU32(ImGuiCol_Separator));
        ImGui::Dummy(ImVec2(5.0f, 46.0f));
        ImGui::SameLine(0.0f, 8.0f);
    };
    ImGui::PushID("select");
    const IconType selectionIcons[3] = {
        IconType::ToolObject, IconType::ToolFace, IconType::ToolVertex};
    const char* selectionLabels[3] = {"Mesh", "Face", "Vertex"};
    for (int i = 0; i < 3; ++i) {
        if (i)
            next();
        if (tool(selectionLabels[i],
                 selectionIcons[i],
                 int(m_selMode) == i,
                 selectionLabels[i],
                 selectionLabels[i]) &&
            int(m_selMode) != i) {
            m_selMode = SelMode(i);
            ClearSubSelection();
        }
    }
    next();
    if (tool("frame", IconType::ToolFrame, false, "Frame", "Frame selection (F)"))
        FrameSelection();
    next();
    if (tool("clear", IconType::ToolClear, false, "Clear", "Clear selection"))
        ClearSelection();
    ImGui::PopID();
    split();
    ImGui::PushID("transform");
    const IconType transformIcons[3] = {
        IconType::ToolMove, IconType::ToolRotate, IconType::ToolScale};
    const char* transformNames[3] = {"Move (W)", "Rotate (E)", "Scale (R)"};
    const char* transformCaptions[3] = {"Move", "Rotate", "Scale"};
    for (int i = 0; i < 3; ++i) {
        if (i)
            next();
        if (tool(transformNames[i],
                 transformIcons[i],
                 int(m_gizmoMode) == i,
                 transformCaptions[i],
                 transformNames[i]))
            m_gizmoMode = GizmoMode(i);
    }
    next();
    if (tool("transpose",
             IconType::ToolTranspose,
             m_transposeEnabled,
             "Trans",
             "Toggle the classic object Transpose line")) {
        if (!m_transposeDrag) {
            m_transposeEnabled = !m_transposeEnabled;
            m_transposeOwner = UINT32_MAX;
        }
    }
    ImGui::PopID();
    split();
    ImGui::PushID("workspace");
    const IconType modeIcons[4] = {
        IconType::ToolLayout, IconType::ToolLighting, IconType::ToolTest, IconType::ToolProfile};
    const char* modeNames[4] = {"Layout (1)", "Lighting (2)", "Test (3)", "Profile (4)"};
    const char* modeCaptions[4] = {"Layout", "Light", "Test", "Profile"};
    for (int i = 0; i < 4; ++i) {
        if (i)
            next();
        if (tool(modeNames[i], modeIcons[i], int(m_mode) == i, modeCaptions[i], modeNames[i]) &&
            int(m_mode) != i)
            SetMode(EditorMode(i));
    }
    ImGui::PopID();
    split();
    const bool taskLive = m_bakeRunning || m_cookRunning;
    ImGui::BeginDisabled(!taskLive && SceneEmpty());
    if (tool("update_gi",
             IconType::GI,
             taskLive,
             "GI",
             taskLive ? "Reopen cook / GI bake progress"
                      : "Update GI — rebake the current world and convex GI volumes")) {
        if (taskLive)
            ReopenTaskWindow();
        else
            BakeGI();
    }
    ImGui::EndDisabled();
    ImGui::End();
    ImGui::PopStyleVar();
    return h;
#endif
}

#ifndef EDITOR_NATIVE_TOOLS
void EditorApp::DrawSaveDialog() {
    namespace fs = std::filesystem;
    ui::PrepareSystemModal(ImVec2(620, 420), ImGuiCond_FirstUseEver);
    if (!ImGui::BeginPopupModal("Save tour as", nullptr, ui::kSystemModalFlags))
        return;
    auto closeDlg = [&]() {
        m_saveBrowseDir.clear();
        m_saveBrowseSel.clear();
        ImGui::CloseCurrentPopup();
    };
    if (ui::SystemModalCloseRequested()) {
        closeDlg();
        ImGui::EndPopup();
        return;
    }
    if (m_saveBrowseDir.empty()) {
        // First frame: start from the target field's parent dir.
        std::error_code ec;
        fs::path d = fs::path(m_savePathBuf).parent_path();
        if (d.empty())
            d = fs::current_path(ec);
        if (!fs::is_directory(d, ec))
            d = ".";
        m_saveBrowseDir = d.string();
    }
    ImGui::InputText("##savepath", m_savePathBuf, sizeof(m_savePathBuf));
    ImGui::SameLine();
    if (ImGui::Button("Up")) {
        std::error_code ec;
        fs::path p(m_saveBrowseDir);
        if (p.has_parent_path()) {
            fs::path up = p.parent_path();
            if (fs::is_directory(up, ec))
                m_saveBrowseDir = up.string();
        }
        m_saveBrowseSel.clear();
    }
    ImGui::TextDisabled("%s", m_saveBrowseDir.c_str());
    ImGui::BeginChild("##savebrowse", ImVec2(0, -60), true);
    {
        std::error_code ec;
        std::vector<fs::directory_entry> dirs, files;
        for (fs::directory_iterator it(m_saveBrowseDir, ec), end; !ec && it != end;
             it.increment(ec)) {
            const fs::directory_entry& e = *it;
            if (e.is_directory(ec))
                dirs.push_back(e);
            else if (e.is_regular_file(ec) && e.path().extension() == ".tour")
                files.push_back(e);
        }
        auto byName = [](const fs::directory_entry& a, const fs::directory_entry& b) {
            return a.path().filename().string() < b.path().filename().string();
        };
        std::sort(dirs.begin(), dirs.end(), byName);
        std::sort(files.begin(), files.end(), byName);
        if (ImGui::Selectable("[..]", false, ImGuiSelectableFlags_AllowDoubleClick)) {
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                fs::path p(m_saveBrowseDir);
                if (p.has_parent_path()) {
                    fs::path up = p.parent_path();
                    if (fs::is_directory(up, ec))
                        m_saveBrowseDir = up.string();
                }
                m_saveBrowseSel.clear();
            }
        }
        char label[512];
        for (auto& d : dirs) {
            const std::string name = d.path().filename().string();
            std::snprintf(label, sizeof(label), "[%s]", name.c_str());
            if (ImGui::Selectable(label, false, ImGuiSelectableFlags_AllowDoubleClick)) {
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    m_saveBrowseDir = d.path().string();
                    m_saveBrowseSel.clear();
                }
            }
        }
        for (auto& f : files) {
            const std::string full = f.path().string();
            const std::string name = f.path().filename().string();
            const bool sel = (m_saveBrowseSel == full);
            if (ImGui::Selectable(name.c_str(), sel, ImGuiSelectableFlags_AllowDoubleClick)) {
                m_saveBrowseSel = full;
                std::snprintf(m_savePathBuf, sizeof(m_savePathBuf), "%s", full.c_str());
            }
            if (sel)
                ImGui::SetItemDefaultFocus();
            if (ImGui::IsItemHovered() && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                if (SaveTourTo(full))
                    Log("Tour saved: " + full);
                closeDlg();
                ImGui::EndChild();
                ImGui::EndPopup();
                return;
            }
        }
    }
    ImGui::EndChild();
    ImGui::TextDisabled(
        "%s", m_saveBrowseSel.empty() ? "type a name or pick a file" : m_saveBrowseSel.c_str());
    if (ImGui::Button("Save")) {
        std::string target = m_saveBrowseSel.empty() ? std::string(m_savePathBuf) : m_saveBrowseSel;
        if (!target.empty()) {
            if (fs::path(target).extension() != ".tour")
                target += ".tour";
            if (SaveTourTo(target))
                Log("Tour saved: " + target);
        }
        closeDlg();
    }
    ImGui::SameLine();
    if (ImGui::Button("Cancel"))
        closeDlg();
    ImGui::EndPopup();
}

#endif
std::string EditorApp::ResolveVfsRoot() const {
    // Prefer the content dir the current scene came from, else ./content.
    // The CANONICAL HOST PATH drives the marker walk (m_gltfHostPath — the
    // file that actually loaded, GUID-resolved on tour opens): the recorded
    // identity (m_gltfPath) can be a project-RELATIVE "content/models/..."
    // on tour-opened scenes, whose relative root then resolved against the
    // editor CWD (the build dir) instead of the project (same defect the
    // cook's contentDir walk had — see CookToPak).
    const std::string identity = !m_gltfHostPath.empty() ? m_gltfHostPath : m_gltfPath;
    std::string posix = identity;
    for (char& c : posix)
        if (c == '\\')
            c = '/';
    if (const size_t at = posix.find("content/"); at != std::string::npos && !identity.empty())
        return posix.substr(0, at + 7); // keep trailing "content/"
    std::error_code ec;
    if (std::filesystem::is_directory("content", ec))
        return "content";
    return ".";
}

} // namespace editor
