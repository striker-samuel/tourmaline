# Content-as-Code: The Query, Loading, and GI-Blend API

Game code selects assets with compile-time queries over the generated
catalog. At runtime, `app::AssetManager` loads assets by ID and uses
`app::AssetStore` to share their backing pages. Loading a mesh and spawning
an instance are separate operations. The game also controls GI blending.

`ProjectRuntime::ReadAsset` uses the [pak pager](../engine/include/Engine/Asset/pak_pager.h)
for selective reads when no whole-image backend is available. See the
[SMPA guide](pak_vnext.md) for the remaining mesh-loading work.

**Surface:**
- `engine/include/Engine/Asset/asset_query.h` — the compile-time
  query core (the regex engine + `MatchAssetsImpl`).
- `app/src/AssetStore.h/.cpp` — the shared-resource OWNERSHIP layer
  (the first slice of the consolidated content architecture; see
  its header for the semantic contract table).
- `app/src/AssetManager.h/.cpp` — the loading facade (composes the
  store; `Store()` exposes the cluster-source seam).
- `engine/include/Engine/Renderer/geometry_upload.h` — the shared GPU
  geometry upload service (the extracted carve + copy core; one
  uploader for the cluster deserializer, the (landed) pak-vNext
  pager, and the future shared mesh store — never a duplicate).
- The generated `project.h` — the per-project binding (emitted by
  `Project.exe ids`; never hand-edited).

## 1. The design principle

Application code **selects** assets at compile time, **loads** them
explicitly at runtime, and **controls interpolation** directly. The
engine never prescribes gameplay architecture, ownership of time, or
animation behavior — no engine-side transition durations, no easing
curves, no timers.

## 2. Compile-time queries: `project::MatchAssets`

The generated `project.h` binds a consteval query over its own
catalog. The pattern is a **regex** (regex semantics, not glob),
matched against the asset **symbol names** (the C++ identifiers the
catalog emits — the default) or the content **paths**
(`MatchField::Path`), filtered by the typed key's catalog kind:

```cpp
// Every mesh whose symbol starts with world_
constexpr auto WorldMeshes =
    project::MatchAssets<project::MeshKey, "^world_.*$">();

// Trees or rocks (alternation + groups)
constexpr auto WorldProps =
    project::MatchAssets<project::MeshKey, "^world_(tree|rock).*$">();

// UI textures by path
constexpr auto UITextures =
    project::MatchAssets<project::TextureKey,
        "^content/ui/.*$", ::project_pipeline::query::MatchField::Path>();
```

The result is a `std::array<Key, N>` in catalog order, sorted by ID
within each kind. Zero matches produce an empty array. Regenerating
`project.h` and rebuilding includes new matches automatically. The batch
loader takes numeric IDs, so extract each key's `.id` first.

### The grammar

| Feature | Example | Meaning |
|---|---|---|
| Literals | `world_` | exact text |
| Wildcard | `.` | any character |
| Zero or more | `.*` | any sequence |
| One or more | `[0-9]+` | at least one digit |
| Optional | `(_lod)?` | optional suffix |
| Classes | `[abc]`, `[a-z]`, `[^0-9]` | listed / ranges / negated |
| Alternation | `tree\|rock` | either expression |
| Grouping | `(tree\|rock)` | group alternatives |
| Anchors | `^`, `$` | start / end of the subject |
| Escapes | `\.`, `\\`, `\n` | literal metacharacters |

**Match semantics:** the pattern must match the ENTIRE subject (a
full match — `bells` matches only the symbol `bells`; `^`/`$` are the
idiomatic explicit form). An empty pattern matches NOTHING (use
`.*`). Deliberately unsupported (asset-name matching needs none):
backreferences, lookahead/lookbehind, lazy quantifiers, POSIX
classes, `{m,n}` repetition.

A malformed pattern is a **compile-time error** (consteval
`static_assert` names the diagnostic; `PatternErrorText` lists the
grammar's error vocabulary). The engine compiles the pattern into a
bounded AST and matches via position-SET evaluation (the
Thompson/Pike NFA discipline) — linear in subject length, no
backtracking, no exponential paths.

### The emitted metadata

The generator emits, per project: the `AssetSymbols` table (the
symbol names in row order — compile-time query metadata, deliberately
OUTSIDE the runtime catalog ABI: `AssetDesc`, `CompiledAssetDesc`,
and the fingerprint folds are untouched), the `AssetCatalog` carrier
+ the `MatchAssets` binding, and the `AssetTraits<Key>`
specializations (the kind filter). `CatalogFingerprint` is UNCHANGED
by the query block — a compiled game and its deployed `.tapp` never
skew over it.

## 3. The AssetManager facade

The packaged host installs a single asset service for `world.LoadMesh`
and `world.LoadLut`. A standalone manager only serves its own callers.
Custom hosts can attach it explicitly. Replacement or detachment ends
the old handles' lifetime and removes mesh bindings from game nodes.

```cpp
world.OwnGameAssets(std::make_unique<app::AssetManager>(runtime, world, resources, &renderer));
// ... use world.LoadMesh and world.LoadLut ...
world.OwnGameAssets(nullptr);
```

The examples use a live runtime, world and renderer. `resources` is a
`smvk::ResourceManager*`. Substitute keys from your project's catalog
for the illustrative mesh and GI names below.

```cpp
app::AssetManager assets(runtime, world, resources, &renderer);
std::string err;
constexpr auto meshes = project::MatchAssets<project::MeshKey, "^world_.*$">();
std::array<std::uint64_t, meshes.size()> ids{};
for (std::size_t i = 0; i < meshes.size(); ++i)
    ids[i] = meshes[i].id;

auto batch = assets.LoadMeshes(ids.data(), ids.size(), err);
for (std::size_t i = 0; i < batch.count; ++i) {
    if (!batch[i]) continue; // Failed to load ids[i]. Check err for the last failure.
    // Use batch[i] or copy the handle before the next batch load.
}
```

- `LoadMesh(key, err, options)` and `LoadMeshes(ids, count, err, options)`
  accept optional load settings. The batch borrows the input only during
  the call. A null pointer is valid for a zero count. Duplicate keys share
  a handle. The manager reuses the result storage on the next batch load.
- **Resource handles stay separate from world entity handles**
  (loading never spawns entities). `MeshWorldIndex(handle)` resolves
  the handle's CURRENT world mesh row FRESH against the live
  `meshLocations` every call (a cached index is stale the moment any
  scene changes; a shared mesh can be carried by several scene
  instances, and a PARKED carrier has no row at all — UINT32_MAX is
  the honest no-current-mapping answer, never an error).
- **The typed-key spawn lane** (the gameplay surface, pinned by
  `meshent.rowspawn-*` + `am.mesh-spawn-*`):
  ```cpp
  auto tree = assets.LoadMesh(project::meshes::Tree, err);
  if (!tree) return;
  auto entity = assets.SpawnMesh(tree, spawnFrame, UINT32_MAX);
  if (!entity) return;
  // ... world.DestroyMesh(entity) when it dies.
  ```
  The manager resolves the handle's CURRENT row and calls the
  engine's row-driven `World::SpawnMesh(worldMeshIndex, frame,
  parent, worldMaterialIndex)` (the shared spawn core behind
  `SpawnMeshFromNode` — cross-cluster (owner, handle) binding, the
  resolve-tail re-mirror, the attached-animator cleanup all
  identical). A handle whose carrier is PARKED (its scene removed
  while the asset stays live) refuses with an empty handle — never a
  stale-row instance; the ASSET stays valid (the resource vs
  instance split).
- v1 mesh loading ACQUIRES the mesh's OWNING SCENE CLUSTER through
  **AssetStore** (the pak-format boundary: meshes ship inside their
  scene's cluster; materials + textures resolve exactly as
  scene loading). The family -> member join is the pak's COOKED MESH
  PLAN (SMPA, preserving the SMP8 page layout; the Plan blob at `"#meshplan"` — see docs/pak_vnext.md):
  the cook resolved the ambiguity, the runtime NEVER string-scans the
  TOC; a missing plan/family is a version skew (loud failure,
  recook). A multi-scene pak whose scenes split one family refuses
  loudly (the documented v1 boundary).
- **Shared asset lifetime**. The store holds references through
  `WorldPage::assetRefs` and `World::RetainPage`. When a scene leaves,
  `World::UnloadCluster` detaches its nodes from the merged hierarchy.
  A page with outstanding asset references stays parked until its last
  reference is released. The default `keepResident` option retains a
  session reference until `UnloadAllMeshes` or teardown.
- Tests can supply a page through `AssetStore::clusterSource` (type
  `AssetStore::PageSource`) or `ProjectScenes::clusterLoader` (type
  `ProjectScenes::PageLoader`). The default loaders require a GPU context.
- **Project-defined node schemas** (the custom-node-schema lane,
  `Engine/Scene/node_schema.h`): the EDITOR defines DATA — typed
  attribute sets (f32/i32/u32/bool/vec2/vec3/vec4/str/ref + fixed
  arrays) attached to regular scene transform nodes via authored
  `.nodeschema` files (`schema <name> <stable id>` + `attr` lines).
  "Compile types; cook values": the engine stores the cooked value
  BYTES (the v19 scene-blob section: `(node, schemaId, valueBytes)`
  rows — NO runtime reflection by design), the schema LAYOUTS ride
  the per-pak `"#schemas"` registry blob (PakAssetKind::Schema,
  written when the cooker's `--schema` files are passed), and the
  GENERATED `project::types::*` PODs own the type-safe decode (the
  generator guarantees the C++ layout equals the cooked layout).
  The world merges each page's rows into
  `world.m_hierarchy.tables.schemaAssocs`, remapping node IDs and
  preserving the cooked bytes. See the `schema.*`, `schemafold.*` and
  `schemagen.*` tests for storage, merging and generated types.
- The carve + bulk-copy core behind the cluster's upload entry lives
  in the SHARED GEOMETRY UPLOAD SERVICE
  (`Engine/Renderer/geometry_upload.h`) — caller-owned arena tokens,
  pool-independent mesh values; the cluster's
  `UploadStaticMeshesDirect` is its cluster-bookkeeping side.
  See [SMPA paging](pak_vnext.md) for selective asset reads.
  The permanent model (page-resident mesh rows owned by the store,
  never by scene clusters) and the subset/pak-grouped fast path remain
  the documented follow-ups. **Format policy stands: when container
  changes land, the pak magic BUMPS — no version negotiation, no
  compat reader; stale paks fail loud at open and content recooks
  from zero** (the initial SMP7→SMP8 break recooked cleanly without a
  reader; current SMP9-or-older packages likewise require SMPA recooking).

## 4. GI as a first-class catalog asset

`GiKey` (the 0x6xxx range) names a **GI bake set** — a
`.givolumemanifest` (a baked lighting set naming its `.givolume`
payload rows). The resolver classifies `.givolumemanifest` as the GI
asset kind; the payloads + `.cubemanifest` stay bake plumbing. The
runtime reads the manifest through `ProjectRuntime::ReadAsset`.
`LoadGI` parses the paths on the CPU. Publishing a set or blend requires
a renderer. This example continues with `assets` and `err` from §3.

```cpp
auto day = assets.LoadGI(project::gi::Day, err);
if (!day) return;
auto night = assets.LoadGI(project::gi::Night, err);
if (!night) return;
if (!assets.SetGI(day)) return;
if (!assets.SetGIBlend(day, night, game.GetDayNightBlend())) return;
```

Multiple sets stay resident simultaneously; `LoadGI` of the same key
returns the same handle (generational — stale handles fail).

## 5. Caller-controlled blending: `SetGIBlend(from, to, alpha)`

- `alpha` is clamped to `[0, 1]`: 0 = fully `from`, 1 = fully `to`,
  0.5 = the equal blend.
- The shaders **evaluate each set independently** — its own probe
  grids, volume layouts, vis layers, mean textures — then
  interpolate the RESULTING lighting (the diffuse indirect composite
  and the volumetric fog GI both).
- Both sets stay RESIDENT while blended: repeated `SetGIBlend` calls
  with the same handles only move the SCALAR (no rebuild, no
  re-upload, no re-upload per frame). Old GPU resources retire
  behind the in-flight frames through the deferred-destroy queue.
- The B set carries no tile masks (the cull hoist walks set A; the
  B walk's per-pixel AABB + plane weights own correctness) and no
  probe spheres (the debug overlay stays a set-A feature).

**Explicitly excluded** (the game owns these): transition durations,
engine-owned animation curves, automatic easing, timers, any required
animation or state-machine framework. The engine only applies the
supplied blend amount.

## 6. The renderer seam (the implementation notes)

- `WorldRenderer::BuildGiVolumeSetFromPaths(lines, ...)` — the
  transactional build core over an explicit `.givolume` path list
  (`BuildGiVolumeSet`'s per-volume load/upload/pack verbatim).
- `AdoptGiVolumeSet(paths)` / `AdoptGiVolumeBlend(from, to, alpha)` /
  `SetGiBlendAlpha(alpha)` / `ClearGiBlend()` — the publish entries
  (the hot-swap pattern; the old generation retires deferred). A
  scene load resets any external set (the scene's own bindings own
  the state at the scene boundary).
- `FrameUniforms` carries the B-set tables in an APPEND-ONLY tail
  (`giVolumesB`, `giVolumeCountB`, `giBlendEnabled`, `giBlendAlpha`,
  the `*B` layer/mean/vis tables at pinned offsets; the HLSL mirror
  in `common.hlsli` matches byte-for-byte, pinned by
  `static_assert`s). `sg_gi_volume.hlsli` carries the B-set twins
  (`SgGiVolumeSampleB`, `SgGiVolumeCompositeSetB`,
  `SgGiVolumeSampleMeanB`, `SgGiVolumeRayPrepB`,
  `SgGiVolumeRayCompositeB`) — the A-set hot paths pay zero cost
  when blending is off (a uniform `giBlendEnabled` branch).

## 7. Verification

- **Compile-time:** `tests/test_asset_query.cpp` (the regex engine's
  full grammar matrix + diagnostics, over a synthetic generated
  catalog — 47 checks + the static_assert pins) and the sample's
  `static_assert`s (the query against a REAL generated catalog).
- **Emitter:** `catalog.header-query-block`, `catalog.header-symbol-
  table`, `catalog.gi-*` (the namespace, the Assets row, the
  fingerprint fold, the 0x6xxx id range) in
  `tests/test_project_pipeline.cpp`.
- **Facade:** `am.*` in `tests/test_pak_host.cpp` (the GI manifest
  parse + dedup + kind refusals + the generational handle registry +
  the null-pointer batch convention; CPU-only).
- **GPU:** the renderer blend legs verify through the sample +
  headless pins (the GI hot-swap discipline); the dedicated
  two-bake-set GPU rendering regression is the documented follow-up.
