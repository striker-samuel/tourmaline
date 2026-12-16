# Level-first transactional authoring

**Status:** proposed architecture; draft implementation slice, not an editor cutover.
**Base:** master at 0b4dc24175f08eed8a6a7119c00b9a764a8d83ea.
**Decision requested:** approve the ownership model, page contract, working-copy
semantics and deliberately shallow prefab model before migrating production code.

## 1. Decision

Level is the editor's scene document and the project's playable/spatial artifact.
Open Level, edit Level, save Level, cook Level. Do not introduce a second Map
authoring document in addition to Level. A local reusable Scene remains a
project asset for a prefab/assembly, not another world-wide editor document.
It may be edited in a local-content session using the same transactional
services. No separate prefab file type or recursive scene instantiation system.

The authoritative checked-in source is a directory of deterministic ASCII
**state records**, not instructions. The editor's writable SQLite working copy
is the authoritative state of the current editing session. A save publishes
a snapshot of that state to the directory. Runtime consumes compiled binary
Level/WorldTile payloads from SMPA (the SMP8 page layout), not SQLite or ASCII. A verb is an API
operation, never a persistent command to replay.

This supersedes the authoring split proposed in
[map_scene_world_architecture.md](map_scene_world_architecture.md) and the
command-stack-as-document model in [editor_tour_and_context.md](editor_tour_and_context.md)
when the migration lands; it does not claim either current implementation
has already been replaced. Preserve the engine's active World and runtime
streaming contracts.

## 2. Current source evidence and integration seams

- `editor_commands.h/.cpp`: EditCmd, ExecCmd, Do, PushDone, CmdToTour,
  TourToCmd, SaveTourTo and ReplayTourDoc conflate live mutation, file replay,
  undo and identity translation. Keep the semantic verbs and replace the
  ownership/persistence mechanism.
- `engine/include/Engine/Asset/tour.h`, `engine/src/Asset/tour.cpp`:
  Doc/Command + ApplyTourToCluster. The ASCII parser becomes a one-shot
  migration reader, not the new snapshot format.
- `tools/source_import/src/tour_world.cpp`: BuildWorldFromDoc is the shared
  offline bootstrap; replace with a committed snapshot compiler.
- `Engine/Asset/level.h`: existing PakAssetKind::Level and LVL1 inline
  sub-blob container already establish a Level concept. **Do not invent a
  duplicate asset kind.** LVL1's shared entry fate is unsuitable for a giant
  tiled world; migrate to a small Level manifest pointing to independently
  seekable tile/byproduct pages. Use a single canonical cooked epoch, recook.
- `Engine/WorldPartition/WorldMap.h`, map_text, map_tile_codec and
  map_tile_pak: reuse stable placement IDs, canonical root-cell ownership,
  deterministic ordering, WorldId scoping and independent tile pages.
  Retire Map as a separate user-facing authoring asset after Level integration.
- `Engine/WorldPartition/WorldPartition.h`, WorldTilePath: signed 64-bit XZ
  root cells, root size 256 m, subdivided paths, WorldTileKey = world/cell/path.
- `tools/artifact_cache/include/artifact_cache/assetdb.h`: SourceAssetDB
  resolves project .meta/manifest GUIDs; persistent content-ID registry in
  assets.db maps GUID to project-local ID and symbol with tombstones.
  It is not a Level-owned registry.
- `editor/src/ui/editor_actions.h`, editor_context.h, editor_world_session.h:
  use the existing action/session seams. SceneTables, TransformHierarchy
  and their GPU mutation journals remain live projections.
- `tools/project_pipeline`: recipe resolver, catalog, build executor and
  project.h generation must recognize the Level source unit and dependency
  closure. Audit actual kind/range allocation before adding a LevelKey;
  do not renumber any existing IDs or assume PakAssetKind implies a catalog kind.

## 3. Artifact and identity ownership

A project owns asset identity, discovery, import versions, content IDs and
publication. A Level uses those identities. No Level may mint an asset GUID,
allocate a content ID, copy the asset registry, or assign a new ID when an
asset is missing. Creating a Level or reusable Scene first goes through the
project's asset adoption workflow. Its sidecar travels with the directory.
A directory is a single logical source asset, not a bag of independently
adopted page assets. Proposed directory-aware scanning must stop descent at
the Level boundary and register the root, never its page files.

| Domain | Identifier | Owner |
|---|---|---|
| Level, Scene, mesh, material, texture, sound | existing project asset GUID | project registry / .meta |
| Cooked asset | existing project content ID (typed where available) | project registry |
| Level node/placement | durable Level-local 128-bit ID | Level |
| Authoring page | Level GUID + signed page XZ | Level |
| World tile | existing WorldTileKey (WorldId, root cell, path) | runtime content |
| Runtime instance/node | existing generational handle | World |
| Derived artifact version | artifact GUID/hash as appropriate | artifact service |

GUIDs are serialized as 32 lowercase hex digits (existing convention).
Use project GUIDs in authoring state; cook resolves them to stable numeric
content IDs and validates kinds. A content ID must not be derived by
truncating a GUID, hashing a path, or allocating locally. WorldId should be
the project's stable Level content ID once that allocation is supported;
preserve existing Map WorldIds through an explicit project-owned migration
mapping if necessary. Local node IDs never enter the asset registry.
Moving a Level folder, a referenced asset, or a placement across pages must
not change identity. Forking a Level adopts a new project asset identity
and preserves local IDs only where Level-qualified references remain safe.

## 4. Authoring pages: 1024 root WorldTiles

Use a fixed 32 x 32 grid of **root** WorldTiles per LevelPage (1024 address
slots, sparse occupancy). Root cells are currently 256 m x 256 m, making
a page 8192 m x 8192 m. Subdivision paths within a root cell inherit its
page, not an additional slot. This is a proposed v1 format constant;
changing it is a deliberate source-format migration, never a user slider.

For signed root-cell coordinates c:
page = floor(c / 32), local = floor_mod(c, 32).
Local slot = localZ * 32 + localX (0..1023). A page at (-1,-1) contains
root cells [-32,-1] on each axis. A page at (0,0) contains [0,31].
Use integer quotient/remainder adjustment, not floating point or signed
truncation, including INT64_MIN/MAX. LevelPageKey includes world identity
when used in shared caches; the directory's manifest scopes page filenames.

A LevelPage is a source/VCS and region editing unit. It is not a WorldPage,
a runtime residency tile, a GPU allocation or a pak. Never require all 1024
tiles resident together. A page may be absent/empty. The working DB indexes
rows by owner page and tile; selection may span pages. Cross-page moves
are one database transaction, dirty both old/new page, retain the node ID,
and export both together. Page membership is derived from the canonical
owner root tile, not an independent editable opinion.

World-space root/placement anchor selects owner tile. Local children belong
to the same owning root; crossing page boundaries with a child does not
split a hierarchy. Reparenting/moving a root recomputes owner for its entire
subtree atomically. Cross-page parent links are disallowed in v1, except a
virtual Level root that owns no spatial transform. Large overlapping geometry
has one authored owner; conservative bounds / overlap indexes refer back to
it rather than duplicate rows. Global/persistent objects have an explicit
nonspatial scope; do not use page (0,0) as a sentinel. Terrain seam edits
mark every changed owner page. World fields, GI and navigation use their
own physical tiling, aligned through existing WorldPartition rules.

## 5. The source artifact

Proposed layout (names are reviewable; not the old .tour grammar):

    content/levels/Forest.level.meta   # project-owned Level GUID
    content/levels/Forest.level/
      level.json                      # format epoch, world settings, scope
      global.jsonl                    # nonspatial authored records
      pages/
        -1_-1.jsonl
        -1_0.jsonl
        0_0.jsonl
        1_0.jsonl

The folder is the editor scene file. A file picker selects the artifact root;
the project scanner sees one Level. No working DB, WAL, SHM, user selection,
undo history, timestamps or machine paths in this directory. The manifest
does not maintain a changing list of pages or revision counter (avoid a
global merge hotspot); discover strict canonical page filenames. Missing
page means empty, not missing Level. Unknown files/invalid names are
diagnostics; temporary staging belongs outside the source directory.
Large authored terrain/paint data may use separately versioned lossless
chunks referred to by hash; ASCII holds their identity and ownership,
never generated mesh buffers or historical brush stamps.

Use ASCII JSON Lines, one typed state record per line, canonical field
order and deterministic sorting by table/type then stable primary key.
UTF-8 names are escaped to ASCII on export, with lossless Unicode roundtrip.
No command verbs, references by name, implicit default from an earlier
record, or order-dependent execution. Import parses all records, checks
schema/unique keys/ownership, then inserts typed rows in a transaction.
Unknown schema epochs, duplicate IDs, wrong owner page, unsupported record
types, nonfinite floats, invalid GUIDs and dangling local references fail
closed with file/line diagnostics. Missing external assets are retained as
unresolved references in the editor; strict cooking rejects them.
Use locale-independent round-trip doubles, normalize negative zero where
semantically irrelevant, LF and no BOM, no timestamps or unstable sort.
A no-op save is byte-identical. Sorting by stable ID makes line diffs local.
Merge is semantic: disjoint IDs/pages combine; same property changes,
delete-vs-edit, cross-page duplicate IDs and dependency conflicts are
reported, never guessed. A merged tree is validated as a whole before use.

Example page records (illustrative, not final full component schema):

    {"type":"placement","id":"11111111111111111111111111111111","tile":[0,0],"scene":"22222222222222222222222222222222","position":[12,0,8]}
    {"type":"placement","id":"33333333333333333333333333333333","tile":[1,0],"scene":"22222222222222222222222222222222","position":[300,0,8]}

These two instances share the same project asset GUID but are separately
editable. The implementation slice is an addressing contract, not a
claim that the full schema/parser exists.

## 6. Working database / transaction model

Local path (illustrative):
.tourmaline/workspaces/<checkout-id>/<level-guid>/working.sqlite.
A checkout/worktree has an isolated workspace; opening the same Level
twice shares one document/writer within that workspace. SQLite is local
only, not synced or checked into Git. Use foreign_keys=ON, bounded busy
timeout, explicit BEGIN IMMEDIATE/COMMIT and chosen durability policy;
WAL on local disk; consistent backup API for snapshots. Never copy a live
DB file without its WAL or use WAL across machines.

Proposed typed relations:
- document metadata: Level GUID (assert project identity), source format,
  base source tree digest, working revision and saved checkpoint.
- nodes: local GUID, parent, local frame, name, owning root, scope.
- placement/mesh/material/light/camera/audio/physics/trigger/etc.: typed
  associations keyed by local GUID; external assets by project GUID.
- owner index: local ID -> root cell -> page, maintained transactionally.
- global settings: one Level environment/terrain/export configuration.
- terrain chunks, explicit placement overrides, dependency and bake bindings.
- history, dirty pages, publication journal, external source conflicts.
Keep the registry outside the Level DB; a cached dependency resolution
is disposable, never an identity table. Typed columns for core data;
explicitly versioned blocks for dense numerical arrays and schema-defined
components. No generic command BLOB required to open a Level.

A verb receives a WriteTransaction, validates IDs, ownership and values,
mutates typed rows and records old/new rows. Commit state, change set,
revision and dirty pages together, then publish immutable change set to
projections. On failure roll back all four. Undo/redo apply inverse/forward
row changes in a new transaction, never re-execute the verb. Both sides
of a cross-page move are dirty. History may be discarded without changing
authored state. A new edit after undo clears the redo branch.
Investigate SQLite Session Extension or explicit typed change tracking
(including cascades and child tables); not a mandate to use either untested.
A gesture is speculative memory until release; no open write transaction
while dragging; cancel discards, commit validates baseline, one undo step.
A multi-page brush stroke or batch import is atomic within one Level.
Asset adoption, source publication and multi-document edits are not one
SQLite transaction; use explicit staged protocols, never fake atomicity.

### Open, Save, Revert, external checkout, crash

- Open: resolve Level GUID through project, validate source tree, hash
  canonical source bytes; hydrate/reuse local DB only if its saved base
  agrees. Existing dirty work with changed Git base is a conflict, not a
  reason to overwrite the database or source files.
- Edit: commits are durable working-copy changes; the tracked tree stays
  byte-identical until explicit Save/Publish. Autosave means DB durability,
  not source export. Editor shows dirty and conflict state.
- Save: take one read snapshot at revision R; check source base digest
  and acquire exclusive workspace publication lock; generate only dirty
  changed page/global files plus deletions, stage and fsync; journal old/new
  digests and durable backups outside source root; atomically replace each
  file; verify whole tree and then mark R as saved. If edits continue, later
  revisions remain dirty. Save must refuse if external changes occurred.
  Multi-file rename is **not** atomic as a filesystem transaction. Readers
  of source use the publication lock/recovery protocol; Git operations
  must not be run mid-publication. Recovery uses the journal to finish or
  restore the complete old tree before accepting an open/cook. Never mark
  saved merely because some files were replaced. External tools ignoring
  locks are outside this guarantee; detect changed hashes and preserve work.
- Revert: restore last successful saved source snapshot (after checking
  external edits), as a clearly labeled working-copy operation. Never
  overwrite unrelated new Git content; provide explicit reload/discard.
- Git checkout/pull: clean working DB can be rebuilt from source; dirty
  one requires explicit rebase/merge or discard. No automatic lost work.
- Crash: SQLite recovers completed edits; unfinished gesture lost;
  publication journal recovers incomplete export. Clean clone requires
  no DB to open or cook.
- Cook defaults to the saved source snapshot (CI parity). Explicit
  Preview Cook may compile a frozen working snapshot, clearly marked
  unpublishable; never mix pages from different revisions.

## 7. Prefabs and references — deliberately shallow

A reusable Scene is a local hierarchy definition asset (interior, building,
prop assembly). A Level can place it repeatedly using one project Scene GUID,
local placement ID, transform, optional name, enabled state and limited
per-occurrence overrides. The Level does not own the referenced hierarchy,
duplicate its IDs, or store full nested instance paths. Treat a placement
as an atomic local bundle with root transform; expand local hierarchy only
in editor/runtime projection. Local hierarchy nodes are stable Scene-local
IDs, not nested Level IDs. A direct instance override, if needed, uses
(placement ID, source-local node ID, typed field) with explicit provenance.
Prefer placement-level overrides initially; no general structural instance
editing or arbitrary hierarchy override graph.

Keep two explicit verbs: ReferenceScene creates a live asset dependency;
IncludeScene materializes a snapshot of the local Scene into owned Level
nodes with new local IDs and provenance (an explicit copy, not a live
reference). Source edits affect referenced instances through dependency
revision invalidation, not included copies. Edit Source opens the Scene
asset in a separate local-content session; commit/save belongs to source.
Do not recursively instantiate arbitrary referenced Levels or Scene ->
Scene -> Scene instance trees in v1. A Scene can contain its own ordinary
local hierarchy and references to geometry/material/etc. To reuse an
existing assembly within a source Scene, explicitly include/flatten it at
authoring time. Reject recursive/nested scene dependency edges at validation,
not by silently dropping content. Existing legacy nested references must
be explicitly flattened or blocked during conversion, with parity report.

Reference identity is project GUID, never file path, name or import pool
index. Resolve versions through project policy. For reproducible builds
capture a frozen transitive dependency manifest (GUID, resolved content ID,
content hash, kind). Missing source retains reference and diagnostics in
editor; cooker fails. No dependency imports are implicitly run on open
just to reconstruct authored placement state.

## 8. Editor and runtime boundaries

EditorApp owns shared device, asset registry, job services. LevelSession
owns one document, selection by local ID, region selection, camera/tool
state and WorldProjection. A page manager queries active region, loads
needed records and dependencies, pins touched/selected pages; unloading
a page discards projections, never authoritative DB state. UI outliner,
inspector, search and table views are read projections. Existing EditorActions
is the only mutation entry point. Replace direct world editing with typed
verbs: CreateNode, SetTransform, Reparent, Delete, AttachComponent,
ReferenceScene, IncludeScene, MoveRegion, ReplaceAsset, PaintTerrain.
Multi-selection and brush tools commit one logical transaction.
Cross-page drag previews update view only; on release validate destination
and apply one transaction, including all subtree ownership changes.

WorldProjection maps local IDs to runtime generation-checked handles;
applies change sets at the existing safe update boundary; preserves CPU/GPU
dirty journal, topology revision and resource retirement. Full rebuild
must equal incremental projection. DB commit does not imply GPU upload;
failed projection is reported and retried/rebuilt, not rolled back with SQL.
Runtime World remains single active simulation host; no SQLite in game
hot path. WorldPartition continues to schedule individual WorldTiles
with existing tickets, budgets and retirement. Region authoring pages are
never runtime residency units. See world_tile_streaming_epochs.md.

## 9. Level cook and artifact publication

Project recipe proposes a first-class Level source directive (final grammar
subject to project pipeline audit); entry Level resolves via project registry.
Level manifest carries WorldId, grid contract, global settings, persistent
placements, tile directory and references to GI/terrain/etc. Compile each
owner tile independently from typed rows and resolved asset IDs; preserve
existing MapTile transport semantics where useful, rename internal kinds
only as a coordinated cooked-format epoch. Use SMPA positional pages
and content-addressed artifacts. Do not put an entire Level into one LVL1
compressed payload. Physical pak grouping (one, regional, shared) remains
recipe policy, not source ownership.

Local reusable Scene can still compile as existing Scene asset, shared
by many placement records. Standalone Scene use remains valid. Cook
hashes canonical logical inputs, dependency versions, relevant settings
and tool epoch, not SQLite page layout or transaction history. Unchanged
tiles should not recook because unrelated pages changed. Changes affecting
bounds, GI neighbors, terrain seams, global settings or shared asset versions
invalidate the actual dependency closure, not just the edited owner.
Bake jobs capture input digest, publish immutable artifact, then bind with
a compare-and-set transaction only if input hash is still current.
Runtime reads Level manifest then individual WorldTile pages; independent
shared meshes/materials keep project IDs and existing AssetStore lifetime.

## 10. Implementation sequence and deletion gates

0. Land ownership decision and page addressing helpers/tests. No production
   switch. Measure current baseline and pin fixture Level/Scene/Map content.
1. Add headless native authoring target (SQLiteCpp already used in project
   tooling). Implement typed schema, transaction journal, GUID-only
   dependency interface, page indexing, deterministic export/import. No RHI.
2. Implement source snapshot publication/recovery, directory-aware asset
   adoption and clean checkout rebuild; integration tests on Windows/Linux.
3. Vertical editor slice: open Level, place project Scene, move across page,
   undo/redo, save/reopen, load/unload region. Integrate EditorActions and
   existing World mutations; verify CPU/GPU parity.
4. Cook Level manifest + independent tiles through recipe/build pipeline;
   preserve stable project IDs; test source-vs-editor-vs-runtime parity.
5. Expand typed components, terrain, GI, environment, links, local-content
   Scene sessions, explicit include and limited direct overrides.
6. One-shot conversion: legacy .tour/.map + source/asset registry -> Level
   directory and reusable Scene definitions. Preserve local IDs/provenance
   where available, convert pool indices to project GUIDs, materialize paint,
   report nested references and unresolved data. Do not overwrite originals.
7. Switch editor and Project Build to canonical Level; remove old Map
   authoring surface, command replay and save-time conversions only after
   parity gates. Old readers isolated in migration utility; no perpetual
   dual source writers. Runtime cooked epoch may break/recook per repo policy.

## 11. Validation matrix / merge criteria

| Gate | Required result |
|---|---|
| Page math | signed boundaries -33,-32,-1,0,31,32; INT64 extrema; all 1024 slots unique; world separation; descendant paths same page |
| Sparse paging | absent/empty page valid; page load does not imply 1024 resident tiles |
| Identity | move/rename project asset preserves reference; same asset reused; missing GUID not minted; no page registered as asset |
| Transaction | failure midway leaves rows, revision, history and dirty set unchanged |
| Cross-page move | both pages dirty, one stable node ID, one undo/redo restores exact state |
| Save | no-op byte-identical; only touched page files differ; old empty page removed |
| Crash recovery | injected failures at each save step recover old or new whole tree; dirty DB retained |
| Git | clean clone rebuilds DB; disjoint page edits merge; duplicate/moved ID conflict rejected |
| References | repeated independent placements; source update vs included snapshot; nested/self Level refs rejected |
| Import | Unicode/precise doubles roundtrip; invalid/duplicate/misowned rows fail closed |
| Projection | incremental == full rebuild; failed upload does not corrupt DB; stale handles rejected |
| Cook | same saved state deterministic; dirty working copy excluded; only dependency closure recooked |
| Streaming | individual tiles activate/retire; world switches reject stale tickets; cross-cell bounds no duplicate ownership |
| Performance | benchmark 1/100/1000 occupied tiles, page load/dirty export, transaction and undo latency, peak memory, bytes read/recooked; record baseline and agree thresholds before cutover |
| Migration | representative existing Level/Map/.tour fixtures preserve resolved state, asset identity and bake associations or fail with report |

Validation commands for future integration include the existing WorldMapTests,
WorldPartitionTests, LevelTests, TourTests, SceneTables tests, Project Build
and PrefabLiveSyncTests, plus a new headless LevelAuthoringTests suite.
Run native builds on Windows/Linux and existing GPU/editor smoke tests;
capture reproducible renderer snapshots via toursnapshot before deleting
legacy paths. No full build or GPU run is claimed by this design PR.

## 12. Non-goals and open review decisions

No new ECS, global mutable asset registry inside Level, arbitrary nested
instance graphs, per-frame SQL, custom database engine, forced single-pak
level, distributed collaboration, or full production rewrite in this PR.
Review: exact directory suffix/manifest grammar, project catalog LevelKey
allocation/migration, local Scene authoring format (reuse typed snapshot
model without spatial pages), explicit global/persistent record policy,
source publication locks across tool processes, and initial scope of
direct prefab overrides. The 32x32 root-tile page, ASCII JSONL, one local
working DB per Level and explicit Save are the recommended starting
contracts, not claims of existing behavior.
