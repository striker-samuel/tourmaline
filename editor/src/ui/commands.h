// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <algorithm>
#include <iterator>
#include <string>
#include <string_view>
#include <vector>

namespace editor::ui {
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
    ViewLit,
    ViewUnlit,
    ViewMatCap,
    Brush,
    ToggleTerrainBrush,
    ToggleScatterBrush,
    ToggleScatterErase,
    TerrainRaise,
    TerrainLower,
    TerrainFlatten,
    TerrainSmooth,
    TerrainRake,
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
    PaintWorldChannels,
    ShowOutliner,
    ShowAssets,
    ShowMaterial,
    ShowReferences,
    ShowOverrides,
    ShowConsole,
    OpenOptions,
    BakeGi,
    ExportProject,
    ShowTools,
    OpenCook,
    OpenState,
    OpenPaths,
    OpenPrefab,
    OpenReferenceEditor,
    Spreadsheet,
    PreviewMaterial,
    ShowGi,
    ViewportLayout,
    ToggleGrid,
    ToggleWire,
    ClearSelection,
    Transpose,
    NewVolume,
    NewProbe,
    Count
};

struct PaletteCommand {
    PaletteAction action;
    const char* category;
    const char* name;
    const char* detail;
    const char* shortcut;
    const char* keywords;
};

inline constexpr PaletteCommand kPaletteCommands[] = {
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
    {PaletteAction::Brush,
     "Tools",
     "Brush",
     "Use the last sculpt or scatter operation",
     "",
     "paint"},
    {PaletteAction::ToggleTerrainBrush,
     "Brushes",
     "Terrain sculpt brush",
     "Raise, lower, flatten, or smooth selected terrain",
     "",
     "sculpt paint heightfield"},
    {PaletteAction::ToggleScatterBrush,
     "Brushes",
     "Point scatter brush",
     "Paint placement density on a surface",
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
    {PaletteAction::TerrainRake,
     "Brushes",
     "Terrain operation: rake",
     "Carve parallel grooves along the stroke",
     "",
     "sculpt teeth furrow"},
    {PaletteAction::OpenPlacementGraph,
     "Content",
     "Open placement graph",
     "Inspect and edit procedural scatter content",
     "",
     "scatter graph instancer"},
    {PaletteAction::OpenParticleSources,
     "Content",
     "Open Particle Lab",
     "Inspect typed particle sources, filters, and emitters",
     "",
     "effects graph points emitter particles sources filter"},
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
    {PaletteAction::ViewLit,
     "Viewport",
     "View: fully lit",
     "Show the scene with its active lighting",
     "F1",
     "shading render"},
    {PaletteAction::ViewUnlit,
     "Viewport",
     "View: unlit",
     "Show base color without lighting",
     "F2",
     "shading render"},
    {PaletteAction::ViewMatCap,
     "Viewport",
     "View: terrain MatCap",
     "Inspect sculpted relief with a camera-relative clay or metal finish",
     "Shift+F2",
     "terrain height sculpt shading clay silver"},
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
    {PaletteAction::PaintWorldChannels,
     "Brushes",
     "Paint world channels",
     "Paint ecotope weights, placement density and terrain coverage in the viewport",
     "",
     "panel biome mask"},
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
     "Show reference panel",
     "Inspect the CPU reference render",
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
    {PaletteAction::ExportProject,
     "Build",
     "Export project",
     "Configure and build a release",
     "Ctrl+Shift+C",
     "pak package publish"},
    {PaletteAction::ShowTools,
     "Panels",
     "Show tool settings",
     "Adjust the transform space, pivot and snap increments",
     "",
     "move rotate scale grid gizmo"},
    {PaletteAction::OpenCook,
     "Build",
     "Open cook and bake",
     "Cook scene data and manage lighting bakes",
     "",
     "pak assets"},
    {PaletteAction::OpenState,
     "Graphs",
     "Open state machine",
     "Inspect states and transitions",
     "",
     "graph logic"},
    {PaletteAction::OpenPaths,
     "Tools",
     "Open path editor",
     "Inspect source images and reference paths",
     "",
     "files missing"},
    {PaletteAction::OpenPrefab,
     "Tools",
     "Show prefab world",
     "Inspect the isolated prefab and its transforms",
     "",
     "preview"},
    {PaletteAction::OpenReferenceEditor,
     "Tools",
     "Open reference editor",
     "Manage references to other scenes",
     "",
     "links"},
    {PaletteAction::Spreadsheet,
     "Tools",
     "Open component spreadsheet",
     "Inspect scene components as a table",
     "",
     "attributes"},
    {PaletteAction::PreviewMaterial,
     "Tools",
     "Preview material",
     "Open the material sphere, cube or plane",
     "",
     "shader ball"},
    {PaletteAction::ShowGi,
     "Lighting",
     "Show GI diagnostics",
     "Inspect irradiance and probe coverage",
     "",
     "ddgi visualization debug"},
    {PaletteAction::ViewportLayout,
     "Viewport",
     "Toggle quad view",
     "Switch between one and four viewports",
     "V",
     "single split cameras"},
    {PaletteAction::ToggleGrid,
     "Viewport",
     "Toggle ground grid",
     "Show or hide grid lines",
     "",
     "floor"},
    {PaletteAction::ToggleWire,
     "Viewport",
     "Toggle selection wire",
     "Show or hide the mesh outline",
     "",
     "overlay"},
    {PaletteAction::ClearSelection,
     "Scene",
     "Clear selection",
     "Deselect all scene objects",
     "",
     "none"},
    {PaletteAction::Transpose,
     "Viewport",
     "Toggle transpose line",
     "Manipulate the selected object with an action line",
     "",
     "transform"},
    {PaletteAction::NewVolume,
     "Lighting",
     "Create GI volume",
     "Add a convex irradiance volume",
     "",
     "lights"},
    {PaletteAction::NewProbe,
     "Lighting",
     "Create cubemap capture",
     "Add a pinned reflection probe",
     "",
     "reflections lighting"},
};

static_assert(std::size(kPaletteCommands) == size_t(PaletteAction::Count));

struct CommandMatch {
    const PaletteCommand* command;
    int score;
    const char* unavailable;
};

inline std::string LowerAscii(std::string_view value) {
    std::string out(value);
    for (char& c : out)
        if (c >= 'A' && c <= 'Z')
            c = char(c - 'A' + 'a');
    return out;
}

// Index once. Prefer exact names, shortcuts and word starts over aliases, help
// text and abbreviated spellings. Multiword queries may arrive in any order.
struct CommandIndex {
    std::string name, category, detail, keys, shortcut;
    explicit CommandIndex(const PaletteCommand& c)
        : name(LowerAscii(c.name)), category(LowerAscii(c.category)), detail(LowerAscii(c.detail)),
          keys(LowerAscii(c.keywords)), shortcut(LowerAscii(c.shortcut)) {}
    int Score(std::string_view token) const {
        if (token == shortcut || token == name)
            return 160;
        const auto pos = name.find(token);
        if (pos != name.npos)
            return pos == 0 ? 110 : name[pos - 1] == ' ' ? 95 : 75;
        if (keys.find(token) != keys.npos || category.find(token) != category.npos)
            return 50;
        if (detail.find(token) != detail.npos || shortcut.find(token) != shortcut.npos)
            return 25;
        if (token.size() < 3)
            return -1;
        size_t next = 0;
        for (char ch : token) {
            next = name.find(ch, next);
            if (next == name.npos)
                return -1;
            ++next;
        }
        return 12;
    }
};

inline std::vector<CommandMatch> SearchCommands(std::string_view text,
                                                const std::vector<PaletteAction>& recent) {
    static const auto index = [] {
        std::vector<CommandIndex> entries;
        for (const auto& c : kPaletteCommands)
            entries.emplace_back(c);
        return entries;
    }();
    const auto query = LowerAscii(text);
    std::vector<std::string_view> tokens;
    const std::string_view input = query;
    constexpr auto space = " \t\r\n";
    for (size_t i = input.find_first_not_of(space); i != input.npos;) {
        const auto end = input.find_first_of(space, i);
        tokens.push_back(input.substr(i, end - i));
        i = input.find_first_not_of(space, end);
    }
    std::vector<CommandMatch> results;
    results.reserve(index.size());
    for (size_t i = 0; i < index.size(); ++i) {
        const auto& cmd = kPaletteCommands[i];
        const auto it = std::find(recent.begin(), recent.end(), cmd.action);
        int score = it == recent.end() ? 0 : int(recent.end() - it);
        for (const auto token : tokens) {
            const int weight = index[i].Score(token);
            if (weight < 0) {
                score = -1;
                break;
            }
            score += weight;
        }
        if (score >= 0)
            results.push_back({&cmd, score, nullptr});
    }
    std::stable_sort(results.begin(), results.end(), [](const auto& a, const auto& b) {
        return a.score > b.score;
    });
    return results;
}

inline int StepCommand(const std::vector<CommandMatch>& list, int from, int direction) {
    const int count = int(list.size());
    for (int i = 0; i < count; ++i) {
        from = (from + direction + count) % count;
        if (!list[from].unavailable)
            return from;
    }
    return -1;
}
} // namespace editor::ui
