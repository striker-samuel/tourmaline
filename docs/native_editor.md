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
**Window → Scene tree** selects and frames nodes. Use **Left**, **Right**
or **Float** to position the workspace and drag the inner edge to resize
a docked workspace.

Run `ctest --test-dir out/build/x64-Release -R editor_desktop_tests --output-on-failure`
after building `EditorDesktopTests` on Windows. The test creates a hidden
SDL window and exercises the real Win32 menus, tree and lab controls.
