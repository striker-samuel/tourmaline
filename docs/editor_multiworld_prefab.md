# Multi-world prefab authoring — live .tour source editing

This feature adds a **second editable `tour::World`** to the existing editor without adding a `.prefab` asset kind, a new serializer, a prefab ECS, or a second RHI device. The source definition supports transform editing and vertex painting with independent history. Parent instances can follow source transform changes while retaining their overrides.

## Open a prefab

Open a parent `.tour` scene, then choose any of these routes:

- **Reference editor** → a `.tour` row → **Edit prefab**
- **Outliner** → select a reference placeholder → Inspector → **Open prefab world**
- **Assets** → select a `.tour` source → **Edit as prefab world...**

The second window initially docks **beside** the parent world's central stage (when there is enough room and the editor is in the single viewport layout). Use **Float pane** to detach it; **Dock pane** to return. The parent and prefab viewports are independent and both remain visible. Small windows and quad view use a floating prefab window.

The prefab window has its **own** scene hierarchy, selected node, orbit camera, editable local TRS, undo/redo, Save and Revert controls. The parent editor's outliner, selection, scene undo stack, camera and source document are untouched. Only nodes owned by the opened source page are editable in this pane; nested reference content is read-only here and can be opened as its own prefab.

## Ownership and renderer lifecycle

```text
EditorApp
├── shared RHI device, asset-db/cache, and editor rendergraph
├── parent World + parent .tour document/history + existing WorldRenderer
└── PrefabWorldSession
    ├── separate World (own WorldPage, hierarchy, geometry, materials)
    ├── separate tour::Doc + saved baseline + undo/redo
    ├── selection + orbit camera + root/child local transforms
    └── second WorldRenderer (borrows that World)
        └── inline target → panel image → brush cursor and controls
```

Both renderers run in the existing **WorldLayer** boundary/record rhythm; loading and destruction happen **before** the graphics acquire, never halfway through an ImGui draw or Vulkan pass. Changes to inline-target extent use the same 16-pixel resize deadband / after-present quiesce guard as the primary live renderer.

The [prefab session](../editor/src/editor_prefab_multiworld.cpp) loads a
separate `tour::WorldPage` from the authored source with
`ApplySceneReferences` and `ApplyTourToCluster`. The second
`WorldRenderer` borrows that world through `SetBorrowedWorld`.
The editor owns both worlds.

## Paint a layered wall

1. Open a prefab that owns a unique static mesh. Use a subdivided wall with
   enough vertices to describe the smallest patch. A quad only has four
   weights to interpolate. For plaster with a patch of exposed brick, use a
   red vertex colour (1, 0, 0, 0) as the starting surface.
2. Assign two to four material layers in the source material inspector.
   For example, use plaster as the base, followed by brick, moss and slate.
   Save the material setup and open the asset in **Prefab World**.
3. Enable **Paint layers**. Choose **G 2** for brick, **B 3** for moss
   or **A 4** for slate. Radius is measured in world metres. Strength
   controls how much of the remaining mix is replaced. Left-drag to
   paint, right-drag to orbit. Choose **R Base** to paint plaster back.
4. Check the result in the lit preview. Each drag adds one prefab undo
   step. **Revert unsaved** restores the last saved document. **Save
   prefab** writes the source. Reload existing parent instances to pick
   up the changed geometry. The live parent link below applies to TRS.

A `setVertexColors` command stores the ordered mesh fingerprint and
eight hexadecimal digits per vertex. The hash covers positions, UVs,
normals and indices. Replay rejects a changed mesh instead of applying
the previous order to new vertices. Meshoptimizer raster LODs inherit
weights by matching surviving vertices. A missing raster sibling or
an unmatched vertex blocks the update. Shadow-only proxies are excluded.
The cooker writes ordinary packed RGBA8 colours to the shading stream.
The editor publishes changed shading streams before the next draw.

The brush operates on the root page. Open nested sources directly and
make shared geometry unique first. Animated meshes and active animation
previews are excluded. The footprint uses geometric triangles, vertex
orientation and distance, so it does not follow UV cutouts or surface
geodesics. Very large meshes cost more to pick, update and undo because
the mask is dense.

## Live transform synchronization

When a local TRS changes in the prefab world:

1. The source World updates **immediately**, without saving the .tour.
2. Each parent **reference occurrence** to the same canonical .tour source is discovered.
3. The corresponding source node is resolved by the existing reference namespace and node name, **inside that occurrence's subtree**.
4. The change is applied only if the current instance-local transform still equals the saved source transform and the parent has no local TRS override.
5. The parent scene marks the node dirty and recalculates global transforms; the parent WorldRenderer sees the update on its next tick.
6. Both parents and prefab rendering happen with distinct World and camera data; neither changes the other's selection or history.

The in-memory preview is explicitly **not** a parent `.tour` command, so saving the parent scene cannot accidentally commit unsaved source edits. Unsaved prefab changes are undone by **Undo** or **Revert unsaved**. Closing a dirty prefab window requires Save or Revert first; the editor's full application shutdown autosaves a dirty prefab source, matching its existing parent-scene shutdown policy.

For safety, each touched parent node records an original pose and the exact last preview pose. If the parent edits that node independently, the preview stops claiming it and never rolls it back later. If there are explicit instance TRS overrides, those win. The headless policy lives in `editor/src/editor_prefab_sync.h` and has CPU regression coverage.

**Definition Save** writes the *prefab source* `.tour` only, via a same-directory staging file and atomic replacement. It compares a byte fingerprint from load against the current source both before staging and immediately before replacement; a concurrent external edit blocks the save instead of being overwritten. On success the displayed pose is the new saved baseline. A subsequent Revert restores that saved state; Save does not write a parent instance override.

## UI and authoring

- In the prefab pane, select a source node from its own hierarchy.
- Edit **Translate**, **Rotate (XYZ degrees)** or **Scale** with ImGui drag controls. Edits synchronize live during dragging, not only when Save is clicked.
- When dragging ends, record `tour::Verb::SetTranslate`, `SetRotate` or `SetScale` in the prefab's source document using the source page's node index and stable name.
- Undo/Redo capture isolated source document + source local transform snapshots, then reapply or revert live changes across matching parent occurrences.
- Revert restores the saved source and every previewed parent node still at the pose this editor had written. Closing a clean prefab releases its GPU World. A successful Save preserves the new source pose in all affected parent occurrences.

## Deliberate limitations (draft PR)

This is the **first vertical slice** of full multi-world editing, not a complete migration of the monolithic editor session:

- Only **local TRS** edits are available in the prefab pane today. Renaming, hierarchy restructuring, deletion, geometry/material authoring, and custom per-node attributes need more extracted session-aware editing services; they are **not** silently reflected across worlds.
- Exactly **one secondary prefab world** can be open alongside the main world. A general N-world tab manager can follow once editor-wide selection/history/gizmo ownership is extracted fully from `EditorApp`.
- The first sync mapping is **namespace + node-name** based. If source nodes are ambiguous or renamed during a session, structural UUID-based remapping and subtree rebuilds are future work; source rename editing is intentionally disabled.
- Unchanged source nodes are not pushed over local overrides. Full general-purpose merged-override semantics need a dedicated per-property rebase/inheritance model. Transform overrides are explicitly respected by this slice.
- The second renderer uses separately loaded cluster resources, not an optimized shared instance template/cache. GPU memory and frame cost scale with a second WorldRenderer.
- Parent-world transform updates are lightweight; **structural changes** would require full reference subtree rebinding and source-child ID recovery. No structural mutations are exposed in this initial UI.
- Prefab selection is via its outliner, not GPU picking within the second viewport. Orbit/zoom work independently. Material editors, create/duplicate, normal gizmo tools, scene Bake/Cook, and the general scene command stack remain parent-scoped.
- The inline image occupies the panel’s own draw order so menus, brush feedback and floating panels can cover the preview.
- Verify two-renderer lifetime on a GPU when changing the inline target or descriptor handling.

## Verification

Run the CPU checks from the repository root with a configured Ninja
Release build.

```sh
cmake --build out/build/x64-Release --target PrefabLiveSyncTests TourTests PakHostTests
ctest --test-dir out/build/x64-Release --output-on-failure -R '^(prefab_live_sync_tests|tour_tests|pak_host_tests)$'
```

Then open a parent `.tour` with two references to the same child `.tour`, open **Edit prefab**, change source node translation, verify both unoverridden instances move, undo/revert and verify both return, override one instance in the parent and verify it no longer follows source transform changes, save prefab and reload both source and parent, close pane and reopen, and repeat after resizing/undocking.

The long-term goal is to extract editor session state (selection, history, world, camera, tools, node targeting, asset edit permissions) into a general `EditorWorldSession` manager supporting multiple simultaneously editable `.tour` documents. This PR provides an **independent second World and authoring document today**, with an intentionally narrow set of safe live-edit operations.
