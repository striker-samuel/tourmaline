# Extending the Tourmaline Editor UI

The editor uses C++20 with Clay for layout and Dear ImGui for controls, docking and drawing. The main UI entry point is
`editor/src/editor_ui.cpp`. Feature-specific implementations live in
`editor/src/ui/panels/`, individual inspector implementations in
`editor/src/ui/inspector/`, and dialogs in `editor/src/ui/dialogs/`.

## Using the workspace

On a new layout, the Outliner and Assets share the left column. The
Inspector and Tool Settings share the right. The World Map uses a tab
beside the Viewport, and the Console shares the Assets dock. **Window →
Reset dock layout** applies this arrangement to an existing installation.
The editor otherwise keeps the saved layout. Resize a splitter to change
panel widths. Drag a tab to undock it. Use **I** to hide or restore panels,
**V** for quad view and **C** for the map. **1** selects Layout and **2**
selects Lighting. Geometry actions live under **Edit → Geometry**.

Use **Find command**, **Ctrl+K** or **Ctrl+Shift+P** to open the command
palette. Search by name, shortcut, alias or abbreviated spelling. Multiple
words can appear in any order. For example, try `material show`, `pivot`,
`wrlmp` or `Ctrl+Shift+C`. Up and Down skip unavailable commands. Enter
runs the selection and Escape cancels. An empty search lists up to six recent actions
first. Panel commands select their tabs and reopen hidden
panels. Focused text fields and modal tasks keep their keyboard input.

The toolbar moves extra actions into **...** on small windows. The Assets
search filters the current directory or collection. Commas separate
alternatives and a leading minus excludes a term. Tool Settings adjusts
gizmo space, pivot and size. Hold Shift while dragging to snap. The move
increment also sets the grid spacing.

## Terrain and viewport tools

Open the project, then double-click the scene in Assets. The editor resolves
the scene's terrain GUID through the project asset database. To attach a
terrain to a scene, double-click a `.terrain` asset or use **Attach terrain
to scene** on its context menu. Store the descriptor next to `terrain.meta`
and its height and mask PNGs. Move the whole directory with its GUID sidecar.
A descriptor starts with `terrain 1`. The two optional lines are
`water <height>` and `view <target-x> <target-z> <distance> <yaw> <pitch>`.
Angles are in degrees. The editor samples target Y from the heightfield.
The scene stores the grid width and sparse height edits in row-major order.
This is source editing. Runtime terrain packages still use the terrain cooker.

Click the landscape to set the orbit center and navigation distance.
Choose **Brush** and select Raise, Lower, Flatten, Smooth, Scatter or
Erase scatter in Tool Settings. Sculpting updates the live renderer on
release. A new scatter graph binds to the selected terrain group or the
scene heightfield. An existing graph keeps its domain. While Scatter is
active, undo and redo act on the placement graph.

Select a node and choose **Trans**. Drag away from the three handles to
draw a new line. Drag the base to move the line, Ctrl-drag the tip to
resize it or drag the middle to transform the node. **W**, **E** and **R**
choose move, rotate and scale. **Esc** cancels a drag or leaves the tool.

## Painting world channels

Open **Window → World Channels** and choose **Paint in viewport**. The
command palette action **Paint world channels** opens the panel and arms
the brush. You can also select **World channels** from the Brush operation
list. The editor opens the registered terrain source. The World Map and
the viewport share one document, brush, preset library and undo history.

The local preview follows the pointer. Choose **Ecotope weights**,
**Placement density** or **Terrain coverage** under **Paint only** to
edit just that channel. Set **Target** to a biome or numeric value.
For a brush with several nonzero weights, **Preview weighted mix** switches
the displayed channel while keeping all brush weights intact.
While the brush is active, **3D overlay** shows the selected values on
the terrain. Switch it off to inspect the material under scene lighting.
**Pick** samples the next click. Open **World channel weights and targets**
to set the influence and target for each channel. Zero weight protects a
channel. Coverage below 0.5 cuts holes. Paint full coverage to fill them.
Shift smooths. Ctrl restores the original values. Esc cancels an active
stroke. The 3D view updates as you drag. A ray jumping across an occluding
ridge starts a separate segment so the brush skips hidden ground. Undo
and redo restore complete gestures, including strokes across tile seams.

Each frame publishes only changed source masks. Affected blocks and their
shared borders receive fresh samples in the current fenced flight. The
terrain worker keeps reading immutable source data. Its results supply
height and refinement metrics, while edited blocks use the current masks
even if an older detail upload finishes later. Other terrain resources,
including the height atlas, stay resident. Height sculpting still rebuilds
the terrain on release.

**Save source** or **Ctrl+S** with the channel brush active writes the
modified mask PNGs, ecotope table and terrain settings as one edit. The
editor verifies staged files, checks for external edits and keeps each
original until the last replacement succeeds. If a replacement fails,
the editor rolls back earlier replacements and keeps the edits dirty for
retry. This does not guarantee recovery from power loss. If rollback
itself fails, inspect the remaining `.painting.bak` originals before
retrying. A previous `.painting` file also blocks replacement of that file.

All scenes referencing the terrain share these changes. Recook the terrain
to publish them to the game. Height sculpting stores its edits in the scene.

## Adding commands

Add an action and its label, description, shortcut and keywords in
`ui/commands.h`. Implement the action in `RunCommandPaletteAction` and any
prerequisites in `CommandUnavailable`. Toolbar buttons use the same
dispatch and availability checks. Shortcut text is descriptive. Register
the actual binding with the editor input system. Run `EditorLayoutTests`
and `python tests/test_editor_ui_structure.py` after changing the catalog.

## Declaring a layout

`ui/layout.h` provides synchronous components. Rows and columns take a size,
a gap in pixels and children. Each dimension defaults to `ui::Fill`. Use
`ui::Fit` for groups sized to their children or a pixel value for a fixed track.
Bounds use the same coordinates as their input, including negative desktop
origins on secondary monitors.

```cpp
const auto pos = ImGui::GetCursorScreenPos();
const auto size = ImGui::GetContentRegionAvail();
ui::Render({pos.x, pos.y, size.x, size.y}, ui::Row({}, 6,
    ui::Widget({80, ui::Fill}, [](ui::Rect r) {
        ImGui::SetCursorScreenPos({r.x, r.y});
        ImGui::TextUnformatted("Name");
    }),
    ui::Widget({}, [&](ui::Rect r) {
        ImGui::SetCursorScreenPos({r.x, r.y});
        ImGui::SetNextItemWidth(r.w);
        ImGui::InputText("##name", name, sizeof(name));
    })));
```

Clay resolves the entire tree before any callback runs. Callbacks run once,
in declaration order, and can render nested layouts. A `ui::Slot` writes
a rectangle for code that must draw later (such as the dock host).
The tree is transient. Keep persistent identity in ImGui IDs and state in
the editor. Widgets own clipping and input. Large lists should use one
slot with a scrolling or virtualized body. The layout context and reusable
arena belong to the editor UI thread. Only `ui/layout.cpp` includes Clay.

The workspace, tool groups, status lanes, panel headers and bodies,
outliner header, console and shared property columns use this API. Existing
specialized drawing code, including the viewport, graphs, dialogs and asset
tiles, remains inside ImGui.

## Architecture

- `EditorApp` owns application lifecycle, the renderer, scene and existing
  editable state. During migration, feature .cpp files still implement
  `EditorApp::Draw*()` methods, which is intentional for compatibility.
- `PanelRegistry` owns window Begin/End and panel visibility. New dockable
  windows register a title, visibility bool and callback in `DrawUI`.
- `EditorContext` is a deliberately small view for callbacks. Grow it with
  explicit, narrow services rather than a raw `EditorApp&`.
- `EditorActions` wraps the existing `Do`, `TrackDrag`, and `FinishDrag`
  entry points. It is NOT a new history implementation.
- Property widgets build on `editor_attr_ui.h` and retain its scoped IDs,
  label sizing and tooltip behavior.

## Add a dockable panel

1. Create `editor/src/ui/panels/my_panel.cpp` for the panel contents.
2. During the incremental migration, implement a declared
   `EditorApp::DrawMyPanel()` member and add its visibility state.
3. Register it in `EditorApp::DrawUI()`:

   ```cpp
   // Add an entry to the PanelRegistry::DrawAll initializer list.
   {"My Panel", m_showMyPanel, [this](EditorContext&) { DrawMyPanel(); }},
   ```

4. Add the panel to View menu and optional default docking layout.
5. Keep the window title stable: ImGui saves dock identities in
   `editor.imgui.ini`. Do not call `ImGui::Begin/End` inside registered
   panel bodies. Existing floating windows with custom flags are separate.

## Add an inspector section

1. Implement `DrawYourComponentSection(uint32_t node)` in a dedicated
   `ui/inspector/your_component_section.cpp`.
2. Declare it in `editor_app.h` and register it with
   `InspectorSectionRegistry` in the node branch of `DrawInspector()`.
3. Reuse `editor::attr` controls and stable `attr::ScopedID` keys.
4. Convert changes to `EditCmd` and execute through the command pipeline.
   Preserve drag coalescing; don't mutate the scene directly in a widget.
5. Verify undo/redo, multi-selection, save/reload and keyboard focus.

## Why a staged migration?

The present editor has a substantial `EditorApp` state surface. Moving all
fields into new owners while simultaneously splitting UI functions changes
ownership/lifetimes and risks regressions in the Vulkan live viewport,
asset browser and undo stack. This extraction first creates independent
compilation units and a panel/context seam, then individual features can
adopt narrower state models without a second massive rewrite.

## Rules

- Draw methods render; system services load/save/edit.
- Preserve existing dock window titles, shortcuts and ImGui IDs.
- The viewport renders through the primary Vulkan swapchain; do not swap
  it for an ImGui offscreen texture as a side effect of UI refactoring.
- Keep `Do/Undo/Redo` and `TrackDrag/FinishDrag` behavior intact.
- `editor/CMakeLists.txt` uses `GLOB_RECURSE CONFIGURE_DEPENDS` for
  `src/*.cpp`, so added feature implementation files are auto-included.

## Validation

Build and run `EditorLayoutTests` for CPU-only geometry and callback checks.
Run `python3 tests/test_editor_ui_structure.py` for fast structural checks.
This does not replace a C++ build or interactive Vulkan tests.


Configure/build `Editor` on a supported environment, run existing editor
regressions, and manually check dock restoration, selection, inspector
editing/undo, asset drag-and-drop, material preview, modals, and the
live-view hover/capture lifecycle. See `tests/editor_imgui_id_regressions.md`.
