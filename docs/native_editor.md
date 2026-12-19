# Windows editor

The annotated tag `editor-last-imgui` points at the last editor before the
Windows migration. The branch is `codex/native-windows-editor`. Restore an
older editor in a separate worktree to compare behavior without replacing
the current checkout.

## Particle lab

Open a project, open a sprite or wind procedural graph and enable **Live
GPU preview**. Choose **Window → Particle lab**. The scene is on the left,
and the isolated simulation is on the right. **Graph** toggles the graph
without stopping its evaluation. The command line accepts
`--procedural <project-asset-guid> --particle-lab` alongside the usual
project and scene options.

* Move the scene camera to change the inputs sampled from the world.
  Both views consume the same evaluated emitter rows and wind layers.
* Orbit, zoom and change speed in the lab. Pause and step control the
  isolated GPU simulation. Restart also resets the shared graph clock
  and increments its emitter generation in both views.
* **Stop comparison** restores the workspace. A separately opened prefab
  keeps its document and unsaved edits while the lab uses its render slot.
  Requesting a prefab leaves the lab.

The isolated renderer has no map meshes, surface producers, collision
scene or other weather emitters. It uses sky lighting and its own camera
and simulation state. Expect differences in background, occlusion and
exposure. Use the Lit scene for the final result.

## Window system

The Win32 menu and workspace send commands back to the editor frame.
The window procedure never opens a scene or rebuilds a renderer.
Right-click a Windows tab to dock the tool on the left, right, or bottom,
float it, or close it. **Window → Move panel** also works for a floating
tool. Drag a splitter to resize a dock and double-click to reset its size.
**Window → Reset dock layout** restores all three groups. Sizes, positions
and active tabs are stored in the workspace section of `editor.prefs`.

The outliner uses a Windows tree control with a filter, multi-selection,
drag-to-parent, export profiles and optional non-DAG rows. The console is
a read-only Windows text control with selection and clipboard support.
Use **Left**, **Right** or **Float** on the lab controls to position them.
Reopen hidden controls from **Window → Lab controls → Show**.
The main viewport is composed directly into the Vulkan swapchain.

The scene inspector, material controls, World, Sun and Options pages use
Windows controls. Press Enter or leave a field to commit, or Escape to
cancel. Use Up and Down for numeric steps and hold Shift for larger steps.
Open the material preview to check texture and lighting changes.

## Project tools

Use Ctrl+K to search commands. Type a filter, select a row with Up or Down
and press Enter. Escape or the title-bar close button cancels the command.
Build / Export offers Configure and Text modes for the active profile.
Import, terrain preview and creation, snapping, viewport diagnostics,
intersection preview, GI and cook controls use Windows tool windows.
The task window displays the worker log. Only tasks that support background
work offer **Run in background**. Closing a progress window never cancels a
running worker.

## Browsing and inspecting assets

The Assets tab shows a searchable Windows list. **Browse** changes folders,
creates assets and rescans the project. Double-click to enter a folder or
open a scene. Right-click a file for commands including copying its GUID,
reimporting, editing in a DCC tool, renaming and deleting. Select more than
one file with Ctrl or Shift. Drag a mesh or material onto the viewport to
add a reference or assign the material. The inspector follows selection.
Use the Reference tab for CPU rendering and the Reference editor for
scene links. The Overrides tab shows rule order and affected nodes.

## Graph tools

The six graph editors share a Direct2D canvas and DirectWrite text on
Windows. Each editor owns a resizable tool window with a scrollable
property page. Click **Add** in the procedural editor to choose a pair
or a single node. Click or drag between typed plugs to connect them.
Middle drag pans, the wheel zooms and **Fit** recenters the canvas.
Shift-click to extend the selection. Use **+ Box** to group nodes or
**+ Note** to start a draft. Right-click a title to edit it in the
property page. Apply the draft to store it in the graph.

The Component Spreadsheet sorts and filters all matching nodes. It displays
up to 256 rows at once and edits the selected row through the same undo
commands as the Inspector. The Path editor lists references and imported
images with actions for the selected file.

The World Map uses Direct2D for a zoomable relief map, contours, markers,
environment zones, pins and the ruler. Narrow docks stack the map above
its controls. Select Ecotopes to open a terrain source folder and edit
mask channels, brush presets, palette and resolution. The editor and the
runtime map share terrain sampling, contour extraction and projection.

With focus on the canvas, use Ctrl+S to save in the procedural, audio
and state machine graphs or to save ecotope source data. Ctrl+Z and
Ctrl+Y undo and redo in the state machine, placement and ecotope tools.
Escape cancels an active brush stroke. Text fields keep their editing keys.

## Other live previews

Select a `.tour` in Assets and choose **Edit as prefab world**. In the
single viewport layout the scene stays on the left and the prefab renders
on the right. Right-drag over the prefab to orbit and scroll to zoom.
**Window → Prefab World** opens its controls. Choose **Hide preview** to
reclaim the stage. Source transform edits have their own undo and save
actions. Animation playback is local to the preview.

Use **Open material preview** on the Material tab to overlay a sphere or
cube on the active viewport. Press V to toggle the quad layout. The extra
views are positioning aids. Q opens the Windows selection mode menu.

## Rendering and platform boundaries

The Windows editor runs without an ImGui context or UI render pass.
Win32 owns menus, docks, controls and input focus. The scene and previews
render in Vulkan. Direct2D draws viewport annotations on a transparent
DirectComposition layer backed by D3D11. No scene pixels are copied to the
CPU. Swapchain captures omit this layer and the native windows. Capture
the editor window to include the UI.

Only the main scene publishes the ray tracing acceleration structure.
The isolated renderer disables ray-traced sun shadows and uses sky lighting
for live DDGI, screen probes and automatic GI. Explicit lightmap, probe
and baked modes remain available for prefabs. Fixed GPU stage timers
report the first writer each frame. Use per-pass timings to distinguish
work in the two worlds.

Other platforms keep their existing editor UI. Some shared declarations
still use ImGui value types and constants. The runtime app keeps its own
overlay.

Run `ctest --test-dir out/build/x64-Release -R editor_desktop_tests --output-on-failure`
after building `EditorDesktopTests` on Windows. The test creates a hidden
SDL window and exercises the real Win32 menus, toolbar, dock layout, property forms,
graph gestures and lab controls. `ProceduralGraphEditorTests` also tests
the portable UI and graph serialization.
