# Authored Map and tile streaming — integrator quickstart

This is the end-to-end **Map packaging + transitional runtime bridge** path,
NOT the final cluster-free/GPU-driven implementation. The new Map describes a
world-wide spatial distribution; one Map is active inside one `tour::World`.

## Authored .map

```text
map 1 101
# node stableId parentStableId sceneContentId persistent tx ty tz
node 1 0 0 0 0 0 0
node 2 1 9001 0 0 0 0
node 3 1 9002 0 256 0 0
node 4 1 9003 1 0 0 0
```

The parent ID is an authored ID, not an array index. A scene ID of 0 is
an organizational node. Persistent placements load outside tile demand.
For rotations/scales, use a `matrix` row with 16 finite column-major doubles
instead of the final XYZ translation.

The stable Map ID (101 above) is independent of its filename/pak. Cooked
tile identity is `WorldTileKey{WorldId, WorldCellKey}`.

## Standalone packaging

```sh
pak <content-root> --map <authored-file.map> --out-pak <output.pak>
```

No local Scene or Vulkan device is needed. The packer emits a MapManifest page,
a persistent placement page when needed, and independently readable MapTile
pages. `--verify on` reopens the output file with PakReader::OpenFile
and verifies every tile page through the same runtime decoder.

Map pages may also be added to a pak with local .tour Scene content.

## Project Build

For opt-in Level workspaces, [export a published revision](world_pages_cli.md#export-published-placements-for-a-recipe)
and use the returned content-addressed filename in place of `main.map`.
The runtime loader is the same for authored and exported maps.

A recipe may contain a map-only package beside the usual entry Scene package.

```text
recipe 1
entry content/scenes/entry.tour
[pak entry]
output entry.pak
scene content/scenes/entry.tour
[pak map]
output map.pak
map content/maps/main.map
depends entry
```

The resolver passes the Map to the shared Project Build Pak stage, which
publishes it through the existing staging and manifest pipeline. The local
Scene assets named by numeric ID must still be cataloged in project content.

## Host runtime: direct World-scene streaming

`app/src/MapSceneStreaming.h` now exposes the **Cluster-free** adapter
`app::MapSceneStreaming` (an alias of
`tour::worldpartition::DirectMapSceneStreaming`). Its constructor takes
a `tour::World&` and a `ResolveScene` callback, NOT `ProjectScenes`.
The callback resolves a scene content ID into
`DirectScenePayload{scene, assets, resources}`: a retained immutable
`Scene`, independent `AssetLease` objects and explicit World resource
index remappings. The source must be fully validated and GPU-ready where
needed before the callback returns. No fallback to Cluster loading occurs.

The host binds a Map from an SMPA `PakReader` with `BindMap(reader, mapId)`,
registers `&stream.Provider()` with
`WorldRenderer::StreamingPartition()`, and sets the renderer's active
Map interest to `mapId`. The streaming adapter sets the **World's**
active Map identity itself; do not overwrite it independently.
`UnbindMap()` retires tile and persistent direct instance IDs and clears
World Map identity. Unregister the borrowed provider and wait for GPU
retirement before destroying the streaming adapter or releasing its assets.

This direct path calls `World::InstantiateSceneHierarchy` and
`World::RetireSceneHierarchy`, never `ProjectScenes::InstantiatePrefab`,
`World::LoadPageFromPak`, or `ResolveAndFixup_pages`. It rejects
missing bindings and scene components for which the incremental publisher
is not implemented; it does not silently discard them. Failed rollback
handles remain tracked for explicit cleanup, not silently orphaned.

### Migration / compatibility

The old adapter is now named `app::LegacyMapSceneStreaming` in
`app/src/LegacyMapSceneStreaming.h`. It must be included explicitly;
`MapSceneStreaming.h` no longer selects it. Existing hosts using the
old `ProjectScenes, World, ResourceManager, TextureStreamer`
constructor must supply the new resolver or explicitly opt into the
compatibility adapter.

**Runtime data path.** Discovery validates each canonical spatial path once and
carries the SMPA slot plus one in the manifest descriptor. Keep the reader
and its manifest together. Submit a `MapTileBatchRequest` with that descriptor
span and a placement limit, a reusable array of placements and one
`MapTileUploadRange` per request. The returned prefix is complete. Resume at
the first unconsumed descriptor if storage was too small. Invalid ranges
mark failed pages independently. Each valid range indexes the staging vector
in whole placements until that vector is reused. These are CPU records for
scene resolution, with no GPU layout or lifetime implied.

On a matching little-endian host MTL2 records copy directly into aligned
storage after validating the page length. IDs, ordering and finite transforms
are still checked before exposure. File-backed reads use uncached verified
payloads. Image-backed reads borrow the verified page. The worker takes up to
eight available requests in priority order without waiting for more. A
`PakReader::UncachedBatch` joins adjacent file pages in one read up to
256 KiB including alignment padding. Larger pages are read individually.
Gaps, reversed order and foreign entries end the run. Each requested page
still gets its own CRC and optional LZ4 decode. Only the complete prefix
of a short file read is usable. Read spans expire on the next batch
access, so the adapter copies validated placements into caller storage
before advancing. Unused lookahead never enters the persistent page cache.

`WorldMapTests --bench` compares resident single lookups with manifest batches.
`WorldMapTests --bench-file` compares individual slot reads with groups of
up to eight on the same generated archives, both raw and LZ4. Timings
are microseconds per full scan with the OS cache warm. They include
verification and placement decoding. They exclude scene resolution and GPU work.
No workspace data, authoring ledger, Protobuf, or registry subscription is
needed to load a tile.

**Async execution model.** Tile page IO (`ReadMapTileBatch`) and
per-placement `ResolveScene` run OFF the render thread on a dedicated
worker. The worker never mutates `World`; it only produces resolved,
resource-backed payloads. The render thread publishes at a safe point —
the provider's pre-dispatch frame hook folds completed tiles into
`World::InstantiateSceneHierarchy`. Each tile keeps its own activation
ticket and rollback list. The frame shares one World scene transaction
across the ready batch. The outermost commit preserves the sorted prefix,
sorts any out-of-order suffix, then merges it stably. A failed tile rolls
back only its own instances before the derived caches are rebuilt.
An empty batch leaves the topology revision alone. Generation-tagged requests make a
stale result from an aborted/unbound stream a no-op. `ResolveScene` must
therefore be World-free and thread-safe (it already was by contract).
Budget accounting now distinguishes `Loading → Ready → Retiring → Freed`:
a retired tile keeps its GPU bytes reserved until the host's
`CompleteRetirement` (the GPU fence) physically frees them.

### Publication benchmark

Run `WorldSceneInstanceTests --bench` on a Release build. This CPU fixture
publishes one scene instance with 32 mesh nodes per page into a synthetic
list of either zero or 100,000 already sorted draw records. It times the
partition update after worker completion. File I/O, resource resolution,
removal and GPU rendering are outside this interval. The test checks the
active tile count, draw and flag counts and LOD table after each update.
It completes retirement immediately because it submits no GPU commands.

On a Ryzen 9 7900X with MSVC on 29 December 2026, the median of four
launches per variant gave these p50 / p95 times in milliseconds with
100,000 resident records. Each launch measured 24 cycles after one
warmup. Launch order was A B C C B A A B C C B A.

| Ready pages | A · Per-tile flush | B · Shared flush | C · Shared flush and sorted prefix |
| ---: | ---: | ---: | ---: |
| 1 | 1.353 / 1.501 | 1.333 / 1.431 | 0.195 / 0.202 |
| 4 | 5.413 / 5.728 | 1.384 / 1.511 | 0.224 / 0.234 |
| 12 | 16.228 / 16.692 | 1.485 / 1.601 | 0.320 / 0.366 |

For 12 pages and an empty starting list, A took 0.152 / 0.200 ms and
C took 0.137 / 0.190 ms. This fixture appends already ordered rows.
An overlapping material range also incurs a merge. The default tests
exercise equal-key ordering, a nested transaction and a failed placement
between healthy tiles.

**Not a complete production asset-pipeline cutover yet:** the repository
still needs a concrete cooked-Scene decoder and stable GPU resource
publisher implementing `ResolveScene` for all shipped component kinds,
dependency-aware prefetch, and production performance validation. The new
adapter is functional for source Scenes/resources that satisfy its
contract and refuses those that do not. Do not delete the legacy
implementation until full content coverage is demonstrated.

## Integrator gates

1. Compile all build targets, including pak, project pipeline, apphost,
   WorldRenderer and CTests. Header-only MapSceneStreaming is parsed in
   ProjectScenes.cpp to catch compile failures.
2. Run `ctest -N` then `ctest --output-on-failure` on the build tree.
   In particular, run `world_map_tests`, `scene_tile_provider_tests`,
   `project_pipeline_tests`, `pak_host_tests`, `world_entity_tests`,
   `world_partition_tests`, and `content_registry_tests` where present.
3. Pack the example Map and check its MapManifest, two independent tile
   pages and persistent placement with file-backed PakReader.
4. Test two authored WorldIds with overlapping (0,0) cells, zero tiles,
   missing/corrupt page, negative coordinates, and stale async ticket.
5. Run Project Build with a map-only pak and verify the published pak's
   MapManifest/MapTile pages through the content-addressed release.
6. With the direct World adapter, load adjacent cells, rotate quickly, unload,
   change active Map, and verify no scene handle accidentally survives or
   causes resurrection. Watch for synchronous hitches.
7. Do NOT treat passing this subset as completing Epochs 4–7. The final
   cutover requires independent asset lifetimes, incremental world identity,
   cook-time static BVHs, GPU instance streams, fence-safe retirement, and
   measured reduction of the reported 320 ms/frame floor.

No tests have been executed by this author.
