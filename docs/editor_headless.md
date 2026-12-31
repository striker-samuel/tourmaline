# Batch editing a saved scene

Build the Ninja targets `EditorHeadless` and `Editor` independently. The batch executable is
`editorheadless.exe` on Windows and `editorheadless` elsewhere. It needs the usual engine
libraries. The default commands load the source world on the CPU without creating a
window, graphics context, ImGui session or TCP listener.

## Make a copy with edits

Save the scene in the editor first. Inspect the saved hierarchy to find node UUIDs.
Use project-relative scene paths. Headless resolves prefab IDs from saved
project metadata under `content/`. Keep the `.meta` sidecar with each prefab
when moving it. Missing prefab IDs and ambiguous bindings stop the operation.
Headless does not create sidecars or repair duplicates. It binds references
into one editable hierarchy before applying scene overrides, as in the GUI.

An unsaved viewport change or selection is invisible
to a separate process.

```sh
editorheadless MyProject content/room.tour --inspect
editorheadless MyProject content/room.tour --rename NODE_UUID "Stone arch" --parent NODE_UUID GROUP_UUID --undo --inspect --redo --out content/variant.tour
```

Replace the example IDs with 32 hexadecimal digits each. The commands run left to right.
Undo and redo apply to edits in this invocation. The example inspects the renamed mesh
under its original parent and saves it under the new group. Open the variant in the editor
to compare. The original scene stays intact. A new edit after undo discards the redo branch.

The output directory must already exist inside the project on a filesystem that supports
hard links. The writer stages and reopens the copy before publishing it without replacing
an existing scene. Unresolved references, load warnings and unsupported operations fail.
Each edit replays the saved baseline and active edits. This favors verification over latency
on large scenes. Interactive placement, brush input and selection stay in the GUI.

## Rebake an existing fixture cookie

Create the first cookie in the editor and save the scene. The command below uses the saved
mesh and spotlight UUIDs and the existing generated texture descriptor.

```sh
editorheadless MyProject content/room.tour --gpu --cookie LIGHT_UUID
```

This updates the PNG in place after a successful readback. The texture path and GUID
remain unchanged. Reload the asset to see the new image. The GPU path needs Vulkan and a
display capable of creating a hidden SDL surface. It cannot be combined with batch edits.
A missing opt-in, invalid recipe or unavailable surface returns a failure.

## Verification

Build `EditorHeadless`, `Project`, `Import`, `Cook` and `EditorPersistenceTests`.
Run CTest with `-R "editor_(headless|persistence)_tests"`. The CPU test disables graphics,
checks undo and redo, verifies strict Cook replay, and checks failure preservation.
For an additional Vulkan smoke test with Pillow installed, run
`python tests/test_editor_headless.py PATH_TO_HOST PATH_TO_PROJECT_TOOL PATH_TO_IMPORT PATH_TO_COOK --gpu`.
The GPU check reads a nonuniform 64 by 64 fixture image and verifies the descriptor bytes.
