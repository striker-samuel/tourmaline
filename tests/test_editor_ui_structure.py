#!/usr/bin/env python3
"""Dependency-free structure checks for the extracted editor UI.

Run: python3 tests/test_editor_ui_structure.py
Compilation and interactive Vulkan testing must be performed separately.
"""
from pathlib import Path
import re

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
assert "panels.DrawAll(uiContext)" in main
registered = re.findall(r'panels\.Register\(\s*"([^"]+)"', main)
for panel in ("Outliner", "Reference", "Assets", "Console",
              "Overrides", "Inspector", "Material"):
    assert registered.count(panel) == 1, panel
assert "Render Settings" not in registered
options = main.split('ImGui::Begin("Options"', 1)[1].split('ImGui::EndTabBar()', 1)[0]
assert 'BeginTabItem("Rendering")' in options and 'DrawRenderSettingsPanel()' in options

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
material = sections.index('attr::ComponentHeader("Material")')
picker = sections.index('attr::Section("Add component...")')
assert sections.index('SeparatorText("Node flags")') < material < picker
assert 'DrawMaterialBody(curMat)' in sections[material:picker]
material_ui = (src / "ui" / "panels" / "material_panel.cpp").read_text(encoding="utf-8")
assert re.search(r'attr::Color\(\s*"Base color"', material_ui.split('SeparatorText("Texture slots")')[0])
assert 'SeparatorText("Texture slots")' in material_ui
assert 'SeparatorText("Material flags")' in material_ui
assert 'attr::LabelCell(s.label, nullptr)' in material_ui
remove = sections[material:picker].split('} else {', 1)[0]
assert 'EditVerb::AssignMaterial' in remove and 'c.material = UINT32_MAX;' in remove
assert 'if (!FindMaterial(scene, node)' in sections[picker:]
assert 'attr::Section("Material")' in sections[picker:]
assert 'form->Choice("Material"' in sections[material:picker]
assert "m_workspace.Arrange(" in main
assert "UpdateNativeTools(" in main

# Live gizmos use the renderer debug primitive source; legacy previews
# retain their own pass for non-live viewport modes.
gizmo = (src / "editor_gizmo.cpp").read_text(encoding="utf-8")
assert 'debugOutput->Line(' in gizmo
assert re.search(r'SetDebugDrawSource\(\s*\[this\]', render)

# Ctrl+G is one centrally-registered shortcut; it creates a group and
# parents selection roots through the undoable editor commands.
modal = (src / "editor_modal.cpp").read_text(encoding="utf-8")
assert re.search(r'TOUR_KEY_G,\s*kModalCtrl,\s*kScopeGlobal,\s*&EditorApp::ModalGroupSelection', modal)
group = modal.split('void EditorApp::ModalGroupSelection()', 1)[1].split(
    'void EditorApp::ModalParentSelection()', 1)[0]
assert 'EditVerb::CreateTransform' in group
assert 'EditVerb::Parent' in group
assert 'hasSelectedAncestor' in group
assert 'm_selection = {group}' in group

# Esc is editor-owned; dirty scenes get Save/Discard/Cancel, and
# Discard must not be re-saved automatically during Shutdown.
app_h = (src / "editor_app.h").read_text(encoding="utf-8")
app_cpp = (src / "editor_app.cpp").read_text(encoding="utf-8")
assert re.search(r'AllowEscQuit\(\) const override\s*\{\s*return false;\s*\}', app_h)
assert re.search(r'TOUR_KEY_ESCAPE,\s*0,\s*kScopeGlobal,\s*&EditorApp::ModalEscape', modal)
dirty = 'm_tourDirty || m_ecotopes.dirty() || m_proceduralGraph.Dirty() || m_stateGraph.Dirty() || m_audioGraph.Dirty() || m_projectExportDirty'
for source in (modal, main):
    assert f'if ({dirty}) m_showExitPrompt = true;' in ' '.join(source.split())
for guard, save in (('m_projectExportDirty', 'SaveProjectExportRecipe(recipePath)'),
                    ('m_proceduralGraph.Dirty()', 'm_proceduralGraph.Save()'),
                    ('m_stateGraph.Dirty()', 'm_stateGraph.Save()'),
                    ('m_audioGraph.Dirty()', 'm_audioGraph.Save({m_assetDb, m_projectRoot})'),
                    ('m_ecotopes.dirty()', 'm_ecotopes.save()'),
                    ('m_tourDirty', 'SaveTour()')):
    assert f'(!{guard} || {save})' in ' '.join(main.split())
assert 'if (m_ecotopes.cancel())' in modal
for choice in ('Save and exit', 'Discard', 'Cancel'):
    assert choice in main
assert '!m_discardOnExit && m_world' in app_cpp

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
