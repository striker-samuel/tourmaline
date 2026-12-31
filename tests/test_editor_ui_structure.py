#!/usr/bin/env python3
"""Dependency-free structure checks for the extracted editor UI.

Run: python3 tests/test_editor_ui_structure.py
Compilation and interactive Vulkan testing must be performed separately.
"""
from pathlib import Path
import re
from xml.etree import ElementTree as ET

root = Path(__file__).resolve().parents[1]
src = root / "editor" / "src"
sources = list(src.rglob("*.cpp"))
assert sources, "Editor sources not found"

# Count method *definitions*, not calls. Methods have a qualified name
# followed by a parameter list and an opening brace (possibly on next line).
pattern = re.compile(r"\bEditorApp::(\w+)\s*\(([^;{}]*?)\)\s*(const\b)?\s*\{", re.S)
definitions = {}
for file in sources:
    code = file.read_text(encoding="utf-8")
    for match in pattern.finditer(code):
        # CurrentEnv has both mutable and const overloads.
        signature = (match[1], " ".join(match[2].split()), bool(match[3]))
        definitions.setdefault(signature, []).append(file.relative_to(root))
for name, owners in definitions.items():
    assert len(owners) == 1, f"Duplicate {name}: {owners}"

main = (src / "editor_ui.cpp").read_text(encoding="utf-8")
# Viewport overlays must respect panel stacking, including floating tools.
viewports = (src / "editor_viewports.cpp").read_text(encoding="utf-8")
for name in ("GiVolumePreview", "CaptureBall", "BakeDensity", "OctreePreview", "Placement"):
    assert f"Draw{name}Overlay(dl);" in viewports
for file in ("editor_density.cpp", "editor_placement_ui.cpp", "editor_viewports.cpp"):
    assert "GetForegroundDrawList(" not in (src / file).read_text(encoding="utf-8")
panel_call = re.search(r'PanelRegistry::DrawAll\(\s*uiContext,\s*\{', main)
assert panel_call, "Missing workspace panel registry"
registry = main[panel_call.end():].split("DrawStatusBar(workspace.status)", 1)[0]
registered = re.findall(r'\{"([^"]+)",\s*m_show\w+Panel,', registry)
assert "ui::ArrangeWorkspace(" in main
toolbar = main.split("void EditorApp::DrawToolTabs(", 1)[1].split("void EditorApp::DrawSaveDialog(", 1)[0]
assert "ModalGizmoCycle();" in toolbar and "Local::Transform" in toolbar
assert "ui::ToolbarSlots(" in toolbar and "RunCommandPaletteAction(" in toolbar
# Only one set of brush controls, shared with the full-width 2D map.
map_panel = main.split("void EditorApp::DrawWorldMapPanel()", 1)[1].split("canvas.finish(", 1)[0]
channels = (src / "editor_ecotope_panel.cpp").read_text(encoding="utf-8")
assert 'BeginChild("Brush settings"' not in channels
assert "DrawBrushPresetControls" not in map_panel and 'Combo("Brush"' not in map_panel
assert "DrawBrushSettings()" in registry and "DrawInspector()" in registry
assert "m_console." not in main.split("void EditorApp::DrawStatusBar(", 1)[1].split("void EditorApp::DrawImportWindow()", 1)[0]
for duplicate in ('Button("Undo")', 'Button("Redo")', 'Button("Save source")'):
    assert duplicate not in channels
workspace = (src / "ui" / "workspace.h").read_text(encoding="utf-8")
assert "Render(" in workspace.split("inline Toolbar ToolbarSlots(", 1)[1].split("return t;", 1)[0]
commands = (src / "ui" / "commands.h").read_text(encoding="utf-8")
catalog = re.findall(r'\{PaletteAction::(\w+),', commands)
dispatch = main.split("void EditorApp::RunCommandPaletteAction(", 1)[1].split("void EditorApp::DrawVerbToast(", 1)[0]
actions = re.findall(r'case PaletteAction::(\w+):', dispatch)
assert sorted(catalog + ["Count"]) == sorted(actions), "Palette must dispatch every command exactly once"
modal = (src / "editor_modal.cpp").read_text(encoding="utf-8")
assert "m_commandPaletteOpen" in modal
assert modal.count("&EditorApp::ModalCommandPalette,") == 2
assert "m_input.isKeyPressed(ModalChord(b))" in modal
for panel in ("Outliner", "Reference", "Assets", "Console",
              "Overrides", "Inspector", "Material", "Tool Settings"):
    assert registered.count(panel) == 1, panel
assert "Render Settings" not in registered
outliner = (src / "ui" / "panels" / "outliner_panel.cpp").read_text(encoding="utf-8")
panel_header = (src / "ui" / "panel_registry.h").read_text(encoding="utf-8")
assert '"Hierarchy"' not in panel_header and "InputTextWithHint" in registry
assert "%zu nodes" not in outliner and " [locator]" not in outliner
assert ":World" in outliner
# Every registered image must ship on case-sensitive installations as well.
icons = (src / "svg_icons.cpp").read_text(encoding="utf-8")
registered_icons = re.findall(r'\{IconType::\w+, "([\w-]+\.svg)"\}', icons)
icon_files = {p.name: p for p in (src.parent / "icons").glob("*.svg")}
assert registered_icons and len(registered_icons) == len(set(registered_icons))
assert set(registered_icons) <= icon_files.keys(), set(registered_icons) - icon_files.keys()
for name in registered_icons:
    svg = ET.parse(icon_files[name]).getroot()
    assert svg.tag == "{http://www.w3.org/2000/svg}svg" and len(svg), name
assert "I::BrushInactive" in main and "I::TransposeInactive" in main
assert "IconType::Spot" in outliner and "IconType::Prefab" in outliner
assert "DrawThemeMenu()" in main and "m_palettePending" in main
assert "ImGuiListClipper" in outliner and "IncludeItemByIndex" in outliner
# Mesh selection must never decode a whole source image or immediately
# free a descriptor referenced by in-flight preview draw data.
thumbs = (src / "ui" / "panels" / "material_panel.cpp").read_text(encoding="utf-8")
inspector = (src / "ui" / "inspector" / "inspector_shared.cpp").read_text(encoding="utf-8")
assert "ktxTexture2_CreateFromMemory" not in thumbs + inspector
assert "RetireUserTexture" in thumbs and "ImGui_ImplVulkan_RemoveTexture(" not in thumbs
assert "maxMaterialThumbs" in thumbs and "GetTextureVkImageView" in thumbs
options = main.split('ImGui::Begin("Options"', 1)[1].split('ImGui::EndTabBar()', 1)[0]
assert 'BeginTabItem("Rendering")' in options and 'DrawRenderSettingsPanel()' in options

view_menu = main.split('ImGui::BeginMenu("View")', 1)[1].split('ImGui::BeginMenu("Options")', 1)[0]
assert 'BeginMenu("Diagnostic views")' in view_menu and 'BeginMenu("Overlays")' in view_menu
assert "m_gizmoMode" not in view_menu and "m_selMode" not in view_menu
for size in ("m_gridSize", "m_gridExtent"):
    assert size in options and size not in view_menu

sections = (src / "ui" / "panels" / "inspector_panel.cpp").read_text(encoding="utf-8")
assert "sections.DrawAll(node)" in sections
for section in ("gi_volume", "physics", "trigger", "audio_room",
                "export_settings", "cubemap", "camera", "audio"):
    assert (src / "ui" / "inspector" / f"{section}_section.cpp").exists(), section

assert (src / "ui" / "panels" / "asset_inspection.cpp").exists()
assert (src / "ui" / "panels" / "asset_dcc.cpp").exists()
assert "GLOB_RECURSE EDITOR_SOURCES CONFIGURE_DEPENDS" in (
    root / "editor" / "CMakeLists.txt").read_text(encoding="utf-8")
# WYSIWYG scene composition uses ImGui's desktop-space rectangle, but
# Vulkan's swapchain offsets must be local to the primary native window.
render = (src / "editor_render.cpp").read_text(encoding="utf-8")
compose = render.split("void EditorApp::RecordLiveViewComposePass(", 1)[1]
assert "const ImVec2 origin = mainViewport->Pos;" in compose
for edge, axis in (("x0", "x"), ("x1", "x"), ("y0", "y"), ("y1", "y")):
    assert re.search(
        rf"const float {edge} = std::clamp\(m_wysiwygLiveRect(?:Min|Max)\.{axis} - origin\.{axis},",
        compose,
    ), f"{edge} must be converted to main-window-relative coordinates"

# Inspector layout regression: never clip names from the LEFT, and
# keep the add-component picker after node flags/material sections.
attrs = (src / "editor_attr_ui.h").read_text(encoding="utf-8")
assert "const bool stacked = available < colW + 112.0f;" in attrs
assert "ImGui::TextWrapped(\"%s\", shown)" in attrs
assert "ImGui::PushClipRect(" not in attrs.split("inline void LabelCell(", 1)[1].split("// Component header", 1)[0]
material = sections.index('attr::ComponentHeader(bound && bound->values.layerMaterials.w > 0')
assert '"Layered material" : "Material"' in " ".join(sections[material:material + 250].split())
picker = sections.index('Button("Add component...")')
assert sections.index('SeparatorText("Node flags")') < material < picker
assert 'DrawMaterialBody(curMat)' in sections[material:picker]
material_ui = (src / "ui" / "panels" / "material_panel.cpp").read_text(encoding="utf-8")
assert re.search(r'attr::Color\(\s*"Base color"', material_ui.split('SeparatorText("Texture slots")')[0])
assert 'SeparatorText("Texture slots")' in material_ui
assert 'SeparatorText("Material flags")' in material_ui
assert 'New layered material...' in material_ui
assert 'attr::Check("Layered material"' not in material_ui
assert 'attr::LabelCell(s.label, nullptr)' in material_ui
remove = sections[material:picker].split('} else {', 1)[0]
assert 'EditVerb::AssignMaterial' in remove and 'c.material = UINT32_MAX;' in remove
assert 'if (!FindMaterial(scene, node)' in sections[picker:]
assert 'PickAsset("Material", picker::Type::Material' in sections[picker:]
assert 'EditVerb::AssignMaterial' in sections[picker:]
assert 'picker::Type::Texture' in sections and 'picker::Type::Texture' in material_ui
assert 'picker::Type::Layer' in material_ui
placement_ui = (src / "editor_placement_ui.cpp").read_text(encoding="utf-8")
audio_ui = (src / "ui" / "inspector" / "audio_section.cpp").read_text(encoding="utf-8")
for ui in (placement_ui, audio_ui):
    assert ui.count("picker::Type::Sound") == 2
    assert "content/audio/" not in ui
assert 'InputText("path"' not in audio_ui
assert 'InputText("##lightcookie"' not in sections

# Live gizmos use the renderer debug primitive source; legacy previews
# retain their own pass for non-live viewport modes.
gizmo = (src / "editor_gizmo.cpp").read_text(encoding="utf-8")
assert 'debugOutput->Line(' in gizmo
assert re.search(r'SetDebugDrawSource\(\s*\[this\]', render)

# Ctrl+G is one centrally-registered shortcut; it creates a group and
# parents selection roots through the undoable editor commands.
modal = (src / "editor_modal.cpp").read_text(encoding="utf-8")
assert re.search(r'TOUR_KEY_G,\s*kModalCtrl,\s*kScopeGlobal,\s*&EditorApp::ModalGroupSelection', modal)
group = modal.split('bool EditorApp::ChangeHierarchy(', 1)[1].split(
    'void EditorApp::ModalFrameSel()', 1)[0]
assert 'EditVerb::CreateTransform' in group and 'EditVerb::Parent' in group
assert 'gesture.prepare(' in group and group.count('PushDone(') == 1
assert 'ChangeHierarchy(m_selection, UINT32_MAX)' in group
assert 'ChangeHierarchy(m_selection, m_selected)' in group
assert 'ChangeHierarchy(m_selection, 0)' in group
assert 'ChangeHierarchy({src}, node)' in (src / "ui/panels/outliner_panel.cpp").read_text(encoding="utf-8")

# Secondary panels must use the same selection, identity and initialization
# paths as the Outliner, Reference editor and File menu.
sheet = (src / "editor_component_table.cpp").read_text(encoding="utf-8")
assert "SetSelection(node)" in sheet and "m_selection.push_back(node)" not in sheet
paths = (src / "editor_paths.cpp").read_text(encoding="utf-8")
assert "RefSourceResolves(r.source, r.guid)" in paths
panel_open = main.split("void EditorApp::SetPanelOpen(", 1)[1].split(
    "void EditorApp::SetPanelSeparate(", 1)[0]
assert panel_open.index("OpenProjectExportWindow()") < panel_open.index("panel.open = open")
browser = (src / "ui/panels/assets_panel.cpp").read_text(encoding="utf-8")
assert 'AdoptProjectAsset(target.generic_string(), "shape")' in browser

# Esc is editor-owned; dirty scenes get Save/Discard/Cancel, and
# Discard must not be re-saved automatically during Shutdown.
app_h = (src / "editor_app.h").read_text(encoding="utf-8")
app_cpp = (src / "editor_app.cpp").read_text(encoding="utf-8")
assert re.search(r'AllowEscQuit\(\) const override\s*\{\s*return false;\s*\}', app_h)
assert re.search(r'TOUR_KEY_ESCAPE,\s*0,\s*kScopeGlobal,\s*&EditorApp::ModalEscape', modal)
assert 'bool EditorApp::AllowWindowClose()' in modal
assert '!TourDirty() && !m_ecotopes.dirty() && !m_stateGraph.Dirty() && !m_effect.dirty && m_cueEdits.empty() && !m_prefab.dirty' in ' '.join(modal.split())
assert '(!m_effect.dirty || !EffectAction(particles::FileOp::Save))' in main
assert re.search(r'if \(AllowWindowClose\(\)\)\s*RequestClose\(\);', modal)
assert 'SaveAllCueChanges()' in main
assert 'm_pendingHullFile.empty()' in modal
assert 'm_pendingHullFile.empty() || !HullAction(tcp::Action::RayOp::Save)' in main
assert main.count('HullAction(tcp::Action::RayOp::Save)') >= 2
assert app_cpp.count('if (!AllowHullReplacement())') >= 2
assert '(!m_prefab.dirty || SavePrefab())' in main
assert '(!m_stateGraph.Dirty() || m_stateGraph.Save())' in main
assert '(!m_ecotopes.dirty() || m_ecotopes.save()) && (!TourDirty() || SaveTour())' in main
assert 'if (m_ecotopes.cancel())' in modal
for choice in ('Save and exit', 'Discard', 'Cancel'):
    assert choice in main
assert '!m_discardOnExit && m_world' in app_cpp
assert '!m_discardOnExit && m_prefab.world' in app_cpp
assert 'AllocateStaticVertexFmt' not in app_cpp.split('bool EditorApp::Initialize()')[1].split('void EditorApp::OpenScratchScene')[0]
assert 'AllocateStaticVertexFmt' in app_cpp.split('bool EditorApp::LoadGltfIntoWorld')[1].split('m_world->LoadPage')[0]
assert 'AllocateStaticVertexFmt' in (src / 'editor_prefab_multiworld.cpp').read_text(encoding="utf-8").split('newWorld->LoadPage')[0]

# The same stable typed paths are used in the editor, tour and
# engine-level plug registry (not the display labels).
plug_header = (root / "engine" / "include" / "Engine" / "Scene" /
               "node_plugs.h").read_text(encoding="utf-8")
assert 'struct Connection {' in plug_header
assert 'class Graph {' in plug_header
assert 'bool Evaluate(::tour::TransformHierarchy& scene) const' in plug_header
assert 'test_node_plugs.cpp' in (
    root / "tests" / "CMakeLists.txt").read_text(encoding="utf-8")

# All blocking editor dialogs must request an independent decorated OS
# platform viewport (not merely an ImGui child popup on the editor).
system_modal = (root / "editor" / "src" / "ui" / "dialogs" /
    "system_modal.h").read_text(encoding="utf-8")
assert 'ImGuiViewportFlags_NoAutoMerge' in system_modal
assert 'ImGuiViewportFlags_NoDecoration' in system_modal
assert 'ImGui::SetNextWindowClass(&modalClass)' in system_modal
assert 'ImGuiWindowFlags_NoDocking' in system_modal
assert 'ImGuiWindowFlags_NoTitleBar' in system_modal, "avoid double native/ImGui captions"
assert 'PlatformRequestClose' in system_modal, "native close must be handled explicitly"
for file, titles in (
    ("editor_ui.cpp", ("Save scene changes?", "Save tour as")),
    ("editor_taskwindow.cpp", ("m_taskWindow.popupId",)),
    ("ui/panels/tool_panels.cpp", ("Recover autosave", "Create Terrain")),
    ("ui/panels/assets_panel.cpp", ("Rename asset##browser",)),
    ("ui/dialogs/editor_dialogs.cpp", ("DialogBegin(",)),
):
    content = (src / file).read_text(encoding="utf-8")
    assert 'ui::PrepareSystemModal(' in content, file
    assert 'ui::kSystemModalFlags' in content, file
    assert 'ui::SystemModalCloseRequested()' in content, (
        file, "native OS close must behave like Cancel/Close")
    for title in titles:
        assert title in content, (file, title)

print(f"Editor UI structural checks passed ({len(definitions)} EditorApp definitions).")
