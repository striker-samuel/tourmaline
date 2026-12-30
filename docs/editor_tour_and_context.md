# Editor `.tour` Format + Editor Context — Technical Spec

Source of truth: `engine/include/Engine/Asset/tour.h`, `engine/src/Asset/tour.cpp`,
`editor/src/editor_app.h`, `editor/src/editor_commands.h`,
`editor/src/editor_app.cpp`, `editor/src/editor_cook.cpp`,
`editor/src/editor_world.cpp`.

A project opens in **Project assets** by default. Choose **Empty scene** for a
scratch document, or supply `--scene` to open a level directly. [Animation
clips and state graphs](editor_animation_preview.md) work without a level.
The Workspace menu switches between these tools and an open scene.
The Outliner supports [prefab overrides and variants](editor_prefab_overrides.md)
on loaded scene references.

Choose **Workspace → Theme** in any workspace. Graphite is the default.
Light, Midnight and Evergreen also apply to floating panels and controls
over the scene. The palette changes on the next frame and the editor
remembers it on exit. This is a local preference. It does not dirty the
project or change the light in the scene.

| Meaning | Visual cue |
| --- | --- |
| Selected tool | Tinted button with an underline in the theme accent |
| Pending change | Orange edge or asterisk beside the edited value |
| Inherited value | Violet text in the override comparison |
| Conflict or error | Red text with a reason |
| Warning | Yellow in dark themes, ochre on Light |

The [editor TCP protocol](editor_tcp.md) exposes the same palette choice
and reports how many SVG icons loaded. Missing icons fall back to drawn
shapes. The background work session cannot change the user interface.

The file version is `kTourVersion = 1`. The loader warns and skips
unknown verbs. Attribute validation depends on the verb. For example,
an unknown `setExportAttr` field fails parsing.

---

## 1. What a `.tour` is

* A text command log describes a scene and edits to its sources.
* Meshes and images stay in external files. Commands can identify nodes
  by UUID, name or page-local ID and refer to materials by pool index.
* The interchange between two consumers that must agree:
  * **Editor** — live edits + undo (`editor/src/editor_commands.*`, `TourToCmd`/`CmdToTour`).
  * **Cook `--tour`** — deterministic replay onto a fresh import
    (`ApplyTourToCluster`), before meshopt/LOD/bake so pool indices match.
* WYSIWYG contract: `deterministic source import + tour replay = cooked pak`.

[`SaveTour`](../engine/src/Asset/tour.cpp) writes these sections in order.

```text
1. //Name: <file> / //Last modified: <stamp>
2. editorSet ...         (optional bake.gicook.guid and bake.cubemap.guid)
3. source -p ...         (optional legacy scene source)
4. reference / source    (scene references and per-node mesh sources)
5. fileInfo ...          (format constants)
6. fileNode ...           (file and image declarations)
7. materialAsset, textureAsset, lightCookieBake, giAsset
8. commands               (including indented -ref children)
9. override ...           (ordered rules)
10. connectAttr ...       (connections)
11. editorSet ...         (remaining settings)
```

Every statement ends with `;`. `//` starts a comment outside quotes.
`create` property lines for `-ref` children are **tab-indented** under their
create (human tabulation only — parse order is file order).

---

## 2. Lexing / syntax

* `Tokenize` splits on whitespace and groups double-quoted text.
  It handles backslash escapes and starts `//` comments outside quotes.
  Explicitly quoted `""` yields one empty token (cook empty strings round-trip).
* Trailing `;` token is stripped; a bare `;` (space before terminator) carries nothing.
* Flags: `-n -m -p -at -t -v -s -pattern -enabled -source -name -ref -uuid -type -root -fingerprint`.
  `-t`/`-s` consume values until the next flag or `;`.
* `-v` word values accept `1/on/true/yes` and `0/off/false/no` (`ParseFlagWord`).
* `ParseU32` uses `from_chars` and `ParseDouble` uses `stod`.
  Malformed IDs and triples can fail parsing.

Minimal grammar (informal):

```
tour      := header? bakeGuid* legacySource? (reference|nodeSource sourceEdit*)*
             fileInfo* fileNode* materialAsset* textureAsset* lightCookieBake*
             giAsset* command* override* connectAttr* editorSet*
header    := "//Name:" TEXT NL "//Last modified:" TEXT NL
command   := verb flags ";" ("//" TEXT)?
flags     := ("-n" UINT | "-m" UINT | "-p" (UINT|QUOTED) | "-at" WORD
             | "-t" VAL* | "-s" VAL* | "-v" VAL | "-ref" UINT
             | "-uuid" HEX | "-name" QUOTED | "-type" WORD
             | "-pattern" QUOTED | "-enabled" BOOL | "-source" QUOTED)*
```

---

## 3. Header blocks

### 3.1 Scene and per-node sources

The deprecated form below names the scene's original source. Per-node
`source -n <parent> -p "<mesh>" -name "<name>"` still places a mesh
asset such as a `.geometry` file.

```
source -p "content/models/Bistro/bistro.gltf" -fingerprint "9f3a...";
```

* Written only when the session has a source/fingerprint.
* `Fingerprint(path)` = `"<size-hex>:<mtime-hex>"`, empty when missing.
* Load: warn on mismatch, apply anyway. May be empty — geometry may come
  entirely from `reference` lines (loader builds empty world, binds refs, replays).

### 3.2 `reference` — Clarisse-style nested scene refs

```
reference -root -n 0 -source "content/models/base.gltf";
reference -n 0 -source "props/chair.gltf" -name "chair";
reference -n 0 -guid 21bbd909e2ba4477814b69d6e4b84442 -name "shotA" -t 1 0 3 -enabled off;
```

| Flag | Meaning |
|---|---|
| `-root` | The scene's OWN source (ref #0). Inlined under scene root, **no placeholder, no namespace**, so cluster ids match a direct import exactly. Never disabled/removed/replaced. |
| `-n` | Parent cluster id of the placeholder |
| `-source` | Source model or standalone path. |
| `-guid` | Repository ID of a prefab or variant base. Project saves omit the prefab path. A missing ID remains unresolved. Move the `.meta` alongside the prefab. |
| `-name` | Placeholder node name (`REF <name>`) |
| `-t x y z` | Optional placement offset |
| `-enabled off` | Hide the subtree. Its nodes stay bound and addressable. |

Right-click a loaded prefab or one of its children and choose **Import into Scene**
to make that occurrence local. The placement, source edits, variant layers and
scene overrides stay in place. The source prefab and its other occurrences are
unchanged. Undo restores the link. Scene roots, unloaded or disabled references
and shared prototype instances cannot be imported this way.

The scene saves an imported occurrence as a per-node geometry `source`.
The flag `-local 1` preserves an explicit root slot in the imported commands,
while `-local 0` means their local IDs start at the first child. Each following
`sourceEdit` holds one quoted line from the resolved prefab. Nested references
remain linked, and geometry and textures remain shared project assets. An
imported occurrence no longer needs its former prefab or variant files.

Right-click the placeholder or a child in the Outliner and choose **Reference > Unload**.
The editor retains a dimmed placeholder and its transform while releasing the
occurrence and skipping nested imports. **Reference > Load** brings it back.
Use **Reload** to read an updated source. The root source always stays bound.
Right-click a prefab root or descendant and choose **Open prefab** to make its
source the active world. The main viewport, selection, Outliner, Inspector,
gizmos and undo history now target the prefab. The parent document is held
in a temporary snapshot. Use **Return to scene** above the Outliner, or save
or discard pending prefab edits there before returning.

**Open by the side** keeps the scene active. Both cameras fit their half of
the viewport. A single viewport fills its available space. Viewport anti-aliasing
defaults to off. Enable **View > Viewport settings > Anti-aliasing** to use
the authored AA mode for lit and prefab previews. Click geometry or choose a row
in the prefab pane to inspect the source independently. **Prefab overrides**
edits the occurrence in the parent.

For a clean, flat, mesh-only occurrence the first unload can detach its nodes
and draws at a frame boundary. Shared asset memory remains owned by the page
until the next rebind. Other cases, including load, reload and edited
references, rebuild the scene at a frame boundary from the working document
and preserve the camera and authored changes. As with reopening a scene, the
replay rebuilds history and clears redo. Unload state lasts for this session
until the reference list changes or the scene reopens. Saves and cooks still
include the reference and its edits. Use the Visible checkbox for persistent hiding.

Bound at import by `ApplySceneReferences` (recursive, cycle-guarded).
Referenced nodes are ordinary nodes once inlined — overrides apply per occurrence.
`strict=false` replay: a failed command inside a ref is reported + skipped,
never aborts the whole scene.

### 3.3 `fileInfo` — format constants (Maya `fileInfo` block)

```
fileInfo -k "application" -v "tourmaline-tour";
fileInfo -k "product" -v "Tourmaline";
fileInfo -k "version" -v "1";
```

Writer injects missing `application/product/version` defaults, then emits carried pairs.

### 3.4 `fileNode` — Maya file/image declarations (COOKED)

```
fileNode -name "brick" -path "tex/brick.ktx2" -colorspace srgb -wrap repeat -filter linear;
```

* Editor-authored image definitions, promoted to cooked records.
* Cooker consumes for KTX conversion: colorspace picks transfer (sRGB vs linear),
  wrap/filter override the glTF sampler on match.
* Match order: path basename, then stem; unmatched → usage inference
  (baseColor/emissive = sRGB, else linear).
* Words and `0/1` numerics accepted. Lines without `-path` are skipped with warning.

### 3.5 `editorSet` — scene and editor settings

```text
editorSet -k "env.default.sunAzimuth" -v "30";
editorSet -k "render.bloomEnabled" -v "1";
editorSet -k "path.remap.tex/a.ktx2" -v "tex/b.ktx2";
```

`ApplyTourToCluster` reads authored scene settings from
`Doc::editorSettings`. These include the default and per-node environments
(`env.default.*`, `env.n.*`, `env.current`), scene-wide `render.*` settings
and the `camera.default` node reference. Viewport preferences stay in the
editor. See [environment serialization](../editor/src/editor_env.cpp)
and [cook replay](../engine/src/Asset/tour.cpp).

### 3.6 Non-spatial export settings

Select **:ExportSettings** beside **:World** in the Outliner,
or use **Inspect export settings** in Build. A profile has no parent,
transform, visibility flags or gizmo. Its ordinal belongs to the export
table and stays independent of spatial node allocation.

```text
createNode -at exportSettings -name "ExportSettings";
setExportAttr -ref 0 -at lodError -v 0.125;
```

The first profile in document order drives the cook. The editor seeds one
when absent. The settings stay out of runtime content. See
`ExportSettingsFromDoc` and `ApplyExportAttr` in [tour.h](../engine/include/Engine/Asset/tour.h).

---

## 4. Id spaces and addressing

### 4.1 Page-local and world IDs

* File IDs index nodes in a source page. Live `EditCmd.node` values
  index nodes in the merged world.
* [`CmdToTour` and `TourToCmd`](../editor/src/editor_commands.cpp) translate
  node IDs with `WorldToCluster` and `PageToWorld`. For material indices
  they use `WorldMatToCluster` and `PageMatToWorld`.
* Generic node verbs resolve an exact UUID, then a unique name or DAG path
  suffix. A numeric ID can disambiguate a match. If a supplied key cannot
  resolve, strict replay fails and reference replay warns and skips the
  command. Commands without keys use the numeric ID directly.
* Typed attribute commands targeting a page-local node can use `-uuid`.
  Their `-name` argument carries attribute data.

### 4.2 Created-node `-ref` addressing

Nodes created by the tour own no cluster id until replayed. Later verbs address
them by creation-order file index within their family:

| Base | Family | Addressing verb |
|---|---|---|
| `0x80000000` `kCreateLightRefBase` | light-family (`createLight`, `createNode pointLight/spotLight`) | `setLightAttr -ref k` |
| `0x40000000` `kCreateTerrainRefBase` | terrain-family (`createTerrain`, `createNode terrain`) | `terrainPaint -ref k` + generic verbs (`Rename/SetTranslate/.../Parent`) |
| `0x20000000` `kCreateGiVolumeRefBase` | givolume-family (`createGiVolume`, `createNode -at givolume`) | `setGiVolumeAttr -ref k` |
| `0x10000000` `kCreateCubemapRefBase` | cubemap-family (`createCubemap`, `createNode cubemap`) | `setCubemapAttr -ref k` |

Bases are disjoint; a node carries at most one. Families span both legacy and
unified `createNode` spellings in one file-order index each.
Editor mirrors with `m_tourCreatedNodes` / `m_tourCreatedGiVolumeNodes` /
`m_tourCreatedCubemapNodes` / `m_tourCreatedTerrainNodes` (rebuilt every replay).

### 4.3 Symbolic parents (`-p` quoted form)

```
parent -n 45 -p "Shop_Wall";
createLight -p "a1b2...32hex" -name "Spot_1" ...;
```

* Bare number = legacy numeric id; quoted string = symbolic (`parentRef`).
* Resolution (`ResolveParentTarget`): 32-hex uuid → name → DAG path suffix.
  Unresolved = structural error (strict) / warn-skip (ref replay).
* Exists so parents survive numeric id shifts.

### 4.4 Delete addressing + Maya identity layers

```
uuid -n 45 -v a1b2c3...;
delete -uuid a1b2c3... -n 45 -name "Shop_Wall";
```

`ResolveDeleteTarget` tries an exact UUID, a unique full name, then a DAG
path suffix such as `grp/mesh`. The numeric ID can disambiguate a match
or identify a node on its own for a keyless command. An unresolved
delete fails strict replay. Reference replay warns and skips it.

Maya parity (see `ResolveDeleteTarget`/`SetNodeUuid` in `tour.cpp`):

| Maya | Here |
|---|---|
| `MUuid` (persistent) | `GetNodeUuid` reads the UUID. `SetNodeUuid` rejects a UUID held by another live node. |
| `MObject` (runtime) | numeric node id (live scene only, never file identity) |
| `MDagPath` (location) | `DagFullPath` / `DagShortestUniquePath` / `ResolveDagPath` |
| name+namespace (human) | `getNodeName` (namespaced for refs) |

* `TourReparent` preserves indices, guards against cycles, refuses root
  moves and `MAX_NODE_LEVEL` overflow, appends the node as the last child
  and updates subtree levels.
* Delete removes mesh, material, light, GI volume, cubemap and export
  associations. Node indices and pool resources remain in place.

---

## 5. Command verbs

[tour.h](../engine/include/Engine/Asset/tour.h) declares `Verb` and
`Command`. [tour.cpp](../engine/src/Asset/tour.cpp) implements `SaveTour`,
`LoadTour`, `ApplyTourToCluster` and `Describe`.

### 5.1 Node updates

| File verb | `Verb` | Payload |
|---|---|---|
| `rename -n 45 "Shop_Wall"` | `Rename` | `text` = new name |
| `setAttr -n 45 -at translate -type "double3" -t 1.2 3.4 5.6` | `SetTranslate` | `vec` triple |
| `setAttr -n 45 -at rotate -type "double3" -t 0 90 0` | `SetRotate` | `vec` degrees XYZ (inspector convention) |
| `setAttr -n 45 -at scale -type "double3" -t 1 1 1` | `SetScale` | `vec` triple |
| `assignMaterial -n 46 -m 12` | `AssignMaterial` | `material` = cluster pool index |
| `parent -n 45 -p 12` | `Parent` | `node2` or `parentRef` |
| `setNoLightmap -n 45 -type "bool" -v 1` | `SetNoLightmap` | `flag` → `scene.noLightmap` |
| `setDitherCloseup -n 45 -type "bool" -v 1` | `SetDitherCloseup` | `flag` → `scene.ditherCloseup` |
| `setVisibility -n 45 -type "bool" -v 1` | `SetVisibility` | `flag` = hidden self (`scene.hidden`, hierarchical effect). Legacy alias `setHidden` parses identically. |
| `uuid -n 45 -v <hex>` | `SetUuid` | `uuid` recorded for later deletes |
| `delete -uuid <hex> -n 45 -name "..."` | `Delete` | `uuid` primary, `name` secondary, `node` fallback (`UINT32_MAX` when absent) |

* Unknown `setAttr -at` warns-and-skips. Non-scalar values carry explicit `-type`
  (`double3/float4/string/bool/enum`); scalars stay bare.
* Transform replay is a **second pass**: per-node TRS triples collected
  (tour order = last channel wins), then local matrices rebuilt
  (`Rz*Ry*Rx`, degrees) over decomposed current locals.

### 5.2 Material updates

```
setMatAttr -m 12 -at baseColor -type "float4" -t 1 0.5 0.2 1;
setMatAttr -m 12 -at roughness -v 0.8;
setMatAttr -m 12 -at alphaMode -t mask;
```

`text` = attr. `vec4` for `baseColor/emissive/layers`; enum word for `alphaMode`
(`opaque|mask|blend`), `number` otherwise. `ApplyMatAttr` maps
diffuse/emissive(+strength on `w`)/metallic/roughness/
alphaCutoff/emissiveStrength/normalScale/occlusionStrength/doubleSided/
castsShadows/`layers` (cluster-local pool ids, `w` = active count)/
texture slots (`baseColorTex/metallicRoughTex/normalTex/occlusionTex/emissiveTex`,
`-1` clears)/`alphaMode` (drives `shadingModel` + pipeline rebuild).

### 5.3 Creates + their property verbs

Tabulated under their create in new files (`-ref k` of the k-th family create).

**Lights** — `typeFloat 1=point, 2=spot`; angles DEGREES; `flag` = static
bake-only; `node2` = shadow request:

```
createLight -p 0 -name "Spot_1" -at spot -t 1 2 3 1500 25 20 35 0 1;
	setLightAttr -ref 0 -at intensity -v 1500;
```

`setLightAttr` attrs: `color/intensity/range/inner/outer/static/shadow/name/position/rotation`.
Triples ride `-t double3`; `name` rides `-v string`; `static/shadow` ride bool;
scalars ride `-v`. `position/rotation` rebuild local TRS with one channel replaced.

**Terrain** — `vec` = group-origin corner; `vec4` = `(size[m], res, height[m], freq[1/m])`;
`number` = seed; `material` = cluster pool idx; `node2` = `tilesX | (tilesZ<<16)`:

```
createTerrain -p 0 -name "Terrain" -at terrain -t 0 0 0 64 64 8 0.02 1 1 1 -m 0;
	terrainPaint -ref 0 -at raise -t <worldX> <worldZ> <radius> <flattenTarget> -v <strength>;
```

`-t` packs `x y z size res height freq seed tilesX tilesZ` (validation ranges in
parser). Replay builds group + `tilesX*tilesZ` tile children, applies all stamps
to the global grid, then uploads tiles (dirty-set only when painted). Missing
material mints deterministic `editor://default`.

`terrainPaint` ops: `raise|lower|flatten|smooth`. `-t` = worldX worldZ radius
flattenTarget; `-v` = strength.

**GI volumes** — `vec` = box center; `svec` = full-extents size (m);
`vec4` = `(priority, spacing[m], insideFade[m], outsideFade[m])`, axis-aligned,
rotation ignored by design:

```
createGiVolume -p 0 -name "GIVol_1" -t 0 1 0 0 0.5 0.1 0.1 -s 8 4 8;
	setGiVolumeAttr -ref 0 -at spacing -v 0.5;
```

Attrs: `priority/spacing/inside/outside/position/rotation/size/name`.

**Cubemap captures** — `vec` = pinned probe; `number` = influence radius (m, `>0`):

```
createCubemap -p 0 -name "Cube_1" -t 0 1.5 0 -v 1.5;
	setCubemapAttr -ref 0 -at radius -v 2.0;
```

Attrs: `position/radius/name`. Cook `--cubemap` stage harvests as `pin` rows.

**Plain transforms** (Maya group locators; reference-displacement placeholders):

```
createTransform -p 0 -name "grp" -t 1 2 3 0 0 0 -s 1 1 1;
```

`-t` = `x y z rx ry rz` (degrees), `-s` = `sx sy sz`.

### 5.4 Unified `createNode` (new files write ONLY this)

```
createNode -at transform -p 0 -name "grp" -t 1 2 3 0 0 0 -s 1 1 1;
createNode -at spotLight -p 0 -name "Spot_1" -t 1 2 3 1500 25 20 35 0 1;
createNode -at terrain -p 0 -name "Terrain" -t 0 0 0 64 64 8 0.02 1 1 1 -m 0;
createNode -at givolume -p 0 -name "GIVol_1" -t 0 1 0 0 0.5 0.1 0.1 -s 8 4 8;
createNode -at cubemap -p 0 -name "Cube_1" -t 0 1.5 0 -v 1.5;
```

* `CreateNodeTypes` lists the DAG types `transform`, `pointLight`,
  `spotLight`, `terrain`, `givolume`, `cubemap`, `camera`, `audioSource`,
  and `audioRoom`. The parser translates them to corresponding creation verbs.
* The `exportSettings` system type keeps `Verb::CreateNode` and stores its
  properties in subsequent `setExportAttr` commands.
* The system types `material`, `file` and `image` keep `Verb::CreateNode`.
  Cook replay skips these editor-managed nodes.
* Legacy aliases `point/spot` accepted for `pointLight/spotLight`.
* **Every node is named**: all `createNode` types (DAG and system),
  every non-root `reference` / per-node `source`, and `fileNode`
  require a non-empty `-name`. No implicit exportSettings name. A
  `rename` or typed `name` edit cannot assign an empty name. Missing
  or whitespace-only names and '/' in a local name are hard errors at
  parse, save and replay, not compatibility warnings.
* Maya-style propagation: names are unique within a sibling set (numeric
  suffix on collisions); each node has a default name from allocation,
  including the root and generated mesh primitives. Descendant DAG
  paths are computed from current hierarchy and update automatically
  on ancestor rename or reparent. UUIDs remain stable.
* Unknown `-at` is a hard error.

### 5.5 Wide overrides (Clarisse-style)

```
override -pattern "Building_.*" -at visibility -v 1 -enabled on;
override -pattern "Tree.*" -at material -m 3 -enabled on;
```

* `OverrideAttr`: `visibility/material/noLightmap/ditherCloseup`
  (aliases: `hidden/hide`, `no_light_map`, `dither/dither_closeup`).
* ECMAScript regex over node names (`regex_search`); bad regex warns-and-skips
  (validated at parse AND replay).
* Precedence: **source < wide rules (file order, later wins) < per-node local edits**.
  Rules skip nodes carrying a local command for the same attr.
* Evaluated AFTER direct commands at replay/cook. `-enabled off` skips.
* Editor: rules are NOT history entries; delete/disable restores captured
  before-values only where the scene still holds the rule's value (later locals
  never clobbered). `ReapplyAllOverrides` = unapply(reverse) + apply(order).

---

## 6. Replay semantics (cook vs editor)

### Cook (`ApplyTourToCluster`)

1. Direct commands in file order (transforms deferred to second pass).
2. Terrain tile upload pass (heights final after all stamps).
3. Transform TRS second pass + `recalculateGlobalTransforms`.
4. Wide-override pass (locals win, later rules win).
5. Resolve authored scene settings from `editorSettings` (§3.5).
   The texture stage consumes `fileNodes` separately.

`strict=true` aborts with `*err`; `strict=false` (reference replay) warns + skips.

### Editor (`ReplayTourDoc`, `TourToCmd`, `ExecCmd`)

* `ReplayTourDoc` rebuilds `m_history` by converting commands with
  `TourToCmd` and executing them with live IDs.
* The editor can retain unresolved commands in `m_orphanTourCmds`.
  Saving drops orphan commands whose creation-family references are
  out of range and logs the reason.
* `SaveTourTo` uses `CoalescedSaveIndices` and `CmdToTour` to write the
  active edits in page-local space. Export settings are node commands.

---

## 7. Editor context — overall design

[`EditorApp`](../editor/src/editor_app.h) derives from
[`tour::App`](../engine/include/Engine/App/app.h). The editor passes
a snapshot of the tour log to the cooking and baking tools.

### 7.1 Context layers (what "editor context" owns)

```
tour::App (window, smvk::ResourceManager via m_context, swapchain, frame loop)
└─ EditorApp
   ├─ RHI residency: m_context (device/queues/VMA), AllocateStaticVertexFmt heap,
   │  TextureStreamer (+TexMode Streaming/Coarse/Full), bindless remap
   ├─ Scene definition: m_gltfPath/HostPath, m_world (GPU World; CPU picks
   │  read the clusters' retained uploads through the world's asset registry),
   │  m_importImages (importer data records), m_clusterBase (world<->cluster
   │  translation), m_deletedNodes, m_disabledRefRoots
   ├─ Document: m_history/m_historyCursor (cap 300), m_orphanTourCmds, m_tourPath/Dirty,
   │  autosave (%APPDATA%/tourmalineEditor/autosave/<path-key>/<stem>.tour) + recovery dialog
   ├─ View: m_editorCams (Persp/Top/Side), m_viewports[4] (cam+ViewMode+rect+frame slice),
   │  SecondView inset, per-(flight,viewport) frame ring
   ├─ Interaction: EditorMode LAYOUT/LIGHTING/TEST/PROFILE (modal_bindings.h registry),
   │  selection (multi + Mesh/Face/Vertex highlight + World/NonDag pseudo-selection),
   │  gizmo drag state, override rules, references, env, placement, images, path remaps
   └─ Outputs: CookToPak (temporary tour snapshot and cook stages), LM PNG export
```

* **RHI context** (`m_context`, from `tour::App`): device, upload/flush, buffer/texture/
  shader creation. Most editor views use the editor's own forward passes (`editor_render.cpp`)
  for unlit, UV, meshlet and authoring overlays. **One selected viewport at a time**
  instead composites the full `WorldRenderer` live render graph: ordinary Lit on
  viewport 0 by default, or F8 baked irradiance in a selected viewport.
  The editor-only passes remain active for all other viewports.
* **World**: `m_world` GPU world + primary-cluster texture/material/light pools.
  Structural edits preserve indices (no Resolve); `RefreshNodeDrawState` mirrors
  `ResolveAndFixup_pages` flag rules per node.
* **Cameras/viewports**: `EditorCam` orbit frames (target/yaw/pitch/dist + persp/ortho);
  layout Single or Quad 2×2; hovered viewport is ACTIVE (input/gizmo/shadows/framing).
  `ViewMode` is per-viewport (F-keys act on active). The shared live-preview policy
  prioritizes the active F8 viewport, then another F8 viewport, then viewport 0
  in Lit, Unlit, MatCap or LODs. F5 colors the selected terrain patches and mesh
  detail levels. The full renderer uses perspective cameras. Orthographic views
  remain on editor-native rendering. Central rect = window minus the docks/tool tabs.

### 7.2 Scene loading flows

* `OpenAnySceneFile` routes `.tour` files to `OpenTourFile` and glTF sources
  (`.gltf` or `.glb`) through the editor import path. The editor refuses
  cooked pak opens. Use **Run in App** to view cooked scenes.
* `LoadGltfIntoWorld(path, tourOverride)`: import → definition build from tour doc
  (root ref + `<stem>.tour` or override) → `ReplayTourDoc` → overrides/env/refs/placement
  restore → autosave check. `m_tourPath = TourPath()` (`<stem>.tour` next to source).
* `OpenTourFile(path)` loads the source if needed, replays the document
  into a fresh history and sets the save target.
* `CloseScene`: reset world + history + refs/env/placement, save prefs
  (`Documents/tourmalineEditor/editor.prefs`).

### 7.3 Document = undo stack

* [`EditCmd`](../editor/src/editor_commands.h) records each edit and its inverse
  (`Rename/Translate/Rotate/Scale/AssignMaterial/SetMatAttr/SetNoLightmap/
  SetDitherCloseup/SetVisibility/Parent/CreateLight/CreateTerrain/TerrainPaint/
  SetLightAttr/Delete/CreateTransform/CreateGiVolume/SetGiVolumeAttr/CreateCubemap/
  SetCubemapAttr`). Before-state rides `before*` (+ `terrainBefore` patch,
  `delNodeMaps/delDrawItems` for deletes).
* `Do` (execute+push+autosave), `PushDone` (already-executed live drags),
  `Undo/Redo`, `CoalesceHistory` (keep last per collapsible class; creates/paints kept),
  `ClearHistory`. Inspector/gizmo drags coalesce via `PendingCmd` (`TrackDrag/FinishDrag`).
* `SaveTour[To|Incremental]` (explicit save / `<stem>.NNNN.tour`), `LoadTour`
  (replay into stack, undoable). The window, save prompts and TCP
  `tour_dirty` use the same saved history position. Undoing or redoing
  to that position clears the unsaved indicator and retires the recovery
  file written by this document. Branching across the saved position or
  editing outside the history invalidates it until the next save or load.
* `CheckAutosaveOffer` and `DrawRecoverDialog` offer the newer recovery copy on
  direct source and .tour opens. The slot is keyed by the normalized absolute
  save target, including the project directory. Pre-existing unkeyed files
  directly under `autosave/` stay untouched. Check these manually before
  moving a scene or restoring an older session.
* Recovery files group 2 to 128 consecutive sculpt overrides per
  `terrainHeight -n FIRST -run COUNT HEX ;` line. Each R16 sample uses
  four hexadecimal digits, most significant first. Isolated overrides
  and all explicit scene saves keep the decimal `-v` form. Both forms
  require strictly increasing indices. Older builds cannot read runs.
* **Recover autosave** rebuilds the scene from that document at the next
  frame boundary. It retains the recovery file and marks the original target
  dirty. Save commits the restored edits to the project. **Keep tour file**
  and closing the dialog keep the current scene and recovery file. Closing
  an unchanged scene leaves both alone. A later edit replaces the recovery
  file, and saving the scene clears it. A private profile uses
  `TOURMALINE_EDITOR_PREFS_DIR/autosave` with the same layout.
* `CmdToTour` drops editor-created deletes via creates' live-state emission;
  cluster-backed deletes persist as `Verb::Delete` (+ preceding `uuid` lines).

### 7.4 Subsystems hanging off the context

| Area | File | Notes |
|---|---|---|
| Modal keys | `editor_modal.cpp`, `modal_bindings.h` | One registry `kModalBindings`; exact key+mods match, file order = priority; `1-4` switch modes anywhere; `ValidateModalBindings` debug-checks overlaps |
| Picking/gizmo | `editor_pick.cpp`, `editor_gizmo.cpp` | CPU brute-force ray (no accel); face/vertex are highlight-only; shift = snap; one upload/one line pass per visible viewport |
| Overrides | `editor_overrides.cpp` | Regex expand + guarded restore; `HasLocalOverride` history scan; inspector badges (local vs inherited/wide) |
| References | `editor_references.cpp` | `m_references` master list + `m_refPlaceholders`; add/remove/replace/reload/enable; `QueueReference` and `ProcessReferenceRequest` (in-memory working document); `DisplaceCreatedUnderRef` placeholder dance (`REFPH_*`) |
| Environment | `editor_env.cpp` | `EditorEnv` aliases `tour::SceneEnv`. The default and per-node environments persist through `editorSet` and cook into the scene. |
| Placement | `editor_placement*.cpp` | Scatter graphs and live CPU preview. Cook can process baked placement assets. |
| Images/file nodes | `editor_app.h` | `ImageDef` stores the path, wrapping, color space and filter. The texture cook uses `fileNode` declarations. |
| Paths | `editor_paths.cpp` | Unified source/tour/ref/URI/cook/atlas view; live relink = undoable slot reassign + `path.remap.*`; copy-fix is cook-safe |
| Cook/Run | `editor_cook.cpp` | `CookToPak` snapshots the coalesced tour for the cook worker. `CookFeed` displays progress. Run the cooked output with App using `--pak` or `--project`. |
| LM inspect/export | `editor_lmexport.cpp` | `.sglm` atlas inspection and offscreen unwrapped PNG export; F8 now uses the full renderer's baked-GI debug rather than the retired lightmap-only shader |
| Live preview | `editor_render.cpp`, `editor_live_preview_policy.h` | One inline `WorldRenderer` serves the selected F8 baked view or the primary Lit, Unlit, MatCap or LOD view and draws selection bounds |
| Asset browser | `editor_ui.cpp`, `editor_asset_inspect.h`, `editor_asset_browser_nav.h` | Typed inspectors for recognized asset formats; fallback file/directory metadata and bounded, read-only UTF-8 preview for other entries; hide internal cubemap/GI-cook artifacts from browser tiles and collections (not from disk or cooking) |
| Branding/prefs/dialogs | `editor_branding.cpp`, `editor_native_dialog.cpp` | Tourmaline gem + generated logo (chrome only); native open/save; prefs auto-save on shutdown/close |

### 7.5 Current view and asset-browser behavior

- **Baked irradiance (F8)** is not gated on an old `.sglm` lightmap atlas. It isolates baked GI via the full renderer's regular/convex probes and cooked lightmaps. **Magenta means no baked source covers the pixel**, even under the renderer's otherwise GI-disabled variant. Bake GI and enable the relevant volume source before interpreting the view. Single and quad layouts use the same viewport-selection policy. The selected node/subtree outline is drawn by `WorldRenderer` in its own pass so it remains visible in the composited view.
- **Asset selection** routes `.material`, `.geometry` / legacy `.mesh`, `.texture`, `.gicook`, `.lmcook`, `.cubemap`, `.givolume`, and supported image sources to specialized pages. A directory or otherwise unrecognized file shows name, path, type, and size, plus a **read-only first-64-KiB UTF-8** preview if it is valid text; binary or invalid UTF-8 is metadata-only. This is a preview, not an arbitrary-file editor.
- **Internal artifacts** (`.cubemap`, `.cubemanifest`, `.gicook` and matching asset kinds) are hidden from asset-browser tiles, collection results, and expanded listings. They still exist in the asset database and are used by cook/bake operations; hiding a tile is not deletion. Other kinds (including lightmap-cook and regular authored assets) are not hidden by this rule.

### 7.6 UI layout (docks)

The [docking guide](editor_docking.md) describes the default workspace.
The Outliner opens with search and the settings gear on one row. Use
**Show Non-DAG** in the gear menu for images, materials and editor cameras.

The Outliner displays bare node names in the `:` namespace, such as
`:node0`. It keeps existing names such as `Island:Forest` intact.
`:World` opens global render settings. These labels only affect display
and search. They do not rename nodes in the project or change replay targets.
An icon appears when the node type has one. Hidden nodes appear dimmed.

Click an arrow to expand a branch. Click a name to select it, Ctrl-click
to toggle and Shift-click to select a range in either direction, including
rows beyond the screen. A viewport pick expands the ancestors and scrolls
to the selected row. Search includes collapsed branches and works on the
displayed name. Large results arrive progressively as the editor scans.

For a mesh pick the editor rejects objects outside the cursor ray and uses
the mesh’s existing meshlet bounds to skip groups of triangles. It tests
the remaining triangles against the retained geometry. Meshes without a
usable meshlet partition use the full triangle walk. If the editor has no
CPU geometry for an object, it picks the world bounding box. Face and
vertex picks always require retained geometry.

The Inspector previews the currently resident diffuse texture over a checkerboard
with the material tint applied. A streamed texture can sharpen as its finer mips
arrive. Hover the preview to see its resident dimensions. A color swatch appears
when there is no usable texture binding.

---

## 8. Worked example

```
 //Name: bistro.tour
 //Last modified: Fri, Sep 26, 2026 09:12:04 AM
 reference -root -n 0 -source "content/models/Bistro/bistro.gltf";
 fileInfo -k "application" -v "tourmaline-tour";
 fileInfo -k "product" -v "Tourmaline";
 fileInfo -k "version" -v "1";
 rename -n 45 "Shop_Wall"; // Shop_Wall
 setAttr -n 45 -at translate -type "double3" -t 1.2 3.4 5.6; // Shop_Wall
 assignMaterial -n 46 -m 12;
 setMatAttr -m 12 -at baseColor -type "float4" -t 1 0.5 0.2 1;
 setNoLightmap -n 45 -type "bool" -v 1;
 setVisibility -n 45 -type "bool" -v 1;
 parent -n 45 -p 12;
 uuid -n 45 -v 9f3a4b1c2d3e4f5a6b7c8d9e0f1a2b3c;
 delete -uuid 9f3a4b1c2d3e4f5a6b7c8d9e0f1a2b3c -n 45 -name "Shop_Wall";
 createNode -at spotLight -p 0 -name "Spot_1" -t 1 2 3 1500 25 20 35 0 1;
 	setLightAttr -ref 0 -at intensity -v 1500;
 override -pattern "Building_.*" -at visibility -v 1 -enabled on;
 editorSet -k "env.default.sunAzimuth" -v "30";
```

---

## 9. Conformance checklist (for future edits)

* [ ] Writer keeps section order §1; `;` terminates; strings quoted (`Quote`).
* [ ] Test unknown verbs and invalid attributes separately. Check strict and reference replay.
* [ ] New `createNode -at`: register in `kCreateNodeTypes` + family mapping + replay case.
* [ ] Ids in-file are cluster-space; names/uuid are resolution keys; parents prefer symbolic `-p`.
* [ ] Deletes carry uuid+name+id; replay drops links only.
* [ ] Overrides: locals win, later rules win, evaluated last.
* [ ] Check that cook applies authored scene settings and leaves viewport preferences in the editor.
* [ ] Cook flows through temp coalesced tour; canonical `.tour` untouched until explicit save.

## Live viewport settings

Use **View > Viewport settings** or the viewport toolbar to select **Full lit**
or **Lit without RT GI**. Both reset the pass checkboxes. The latter disables
live DDGI while leaving baked lighting available and ray-traced sun shadows
independently configurable. Clear **Motion blur** to keep temporal motion
vectors without the blur pass. The checkboxes are session controls. They
allow the authored effect where available and never change the scene file.
The same controls appear in **Options > Rendering**.

## Spline roads on terrain

Place a `roads.placement` file beside `terrain.meta` and the road spline
assets. Each line references a spline in that directory. For example, a
5 m road using ecotope row 10 with 1.65 m shoulders and 2% placement density
uses this rule.

```text
roads 1
road "RidgeAccess.shape" 10 5 1.65 1 0.02
```

| Field in order | Meaning |
| --- | --- |
| Spline | Local `.shape` filename. Author control points in world metres. The road follows the terrain under the XZ curve and leaves elevations alone. |
| Row | Zero-based row in the terrain ecotope palette. |
| Width | Full width of the core in metres, up to 128 m. |
| Feather | Additional blend distance on each side in metres, up to 128 m. |
| Tracks | Wheel-track intensity from 0 to 1. |
| Density | Target placement density in the core from 0 to 1. |

Use positive widths and feather distances. At intersections the strongest
ecotope weight wins, with file order breaking ties. Up to 256 rules are
allowed. The road material requires a soil surface set. Ecotope and density
changes also work without that set.

In **Assets**, select the spline, edit the points and save. Save pending
world channel edits, then use **Rebuild roads** in the spline Inspector.
Rebuilding reads the base masks again, so moving a spline reveals the paint
underneath its old route. The editor and cooker apply the same rules.
Recook the package to update a running game's content on its next load.

## Project asset gallery

Open **Window > Asset gallery** to replace the live view inside the current
workspace. The scene and its camera stay in memory. Toggle **Catalog** for
folder, name and type search. Use **Register prefabs** to assign repository
IDs to scene files created outside the editor. **Load page** loads up to nine
models or prefabs. Other asset types appear when the spatial filter is off.

Click a model to select it. Press **F** to frame the selection or **Shift+F**
to fit every populated bay. Double-click frames one model. Orbit with RMB or
Alt+LMB, track with Alt+MMB, and zoom with the wheel or Ctrl/Alt+RMB. The
camera compass also changes projection. The overlapping squares beside
close detach the view. Press **Esc** over the gallery to return to the scene.

The neutral floor and display scaling are local to the preview. **Place at
pivot** uses the original scale, writes the scene reference, and reloads the
scene. Save pending scene edits first. Project-local auxiliary pages and
layouts under `.tourmaline/galleries/` can be regenerated from the registry.
A deterministic GUID hash and retained assignments stabilize bay positions.
A filter has its own layout.

## Navigation

**Window > Navigation** stores agent profiles and collections in the scene's
`.tour.navigation` sidecar. Terrain participates by default. Opt out for a
mesh-only collection, add selected surfaces and blockers, then set the
working center and page radius. Use bridges for walkable decks and portals
for explicit transitions. The grid retains the highest floor per sample.
It does not represent stacked walkable floors in the same column.

Build a preview, place two route endpoints, and inspect the path before
publishing. Each agent and collection has independent 64 m pages under
`.tour.navigation.pages/`. A generation pointer changes only after the
recipe, manifest and page files are ready. A streaming window loads nearby
pages and stitches boundaries. A failed page read leaves the last window
available.
