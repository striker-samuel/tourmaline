# GPU placement in App

Start with the input you have. An authored cloud supplies the transforms.
A procedural layer supplies a rule for generating them when a tile becomes
resident. Both use shared geometry and GPU visibility buffers.

| Input | What goes into the pak | Registration |
| --- | --- | --- |
| USD PointInstancer | One `<stem>.baked_placement_cooked` blob per geometry family, kind `BakedPlacement` | `LoadBakedPlacementsFromWorld()` creates a runtime per valid cloud |
| Terrain folder with `ecotopes.placement` | `terrain/collections` plus terrain masks | `LoadTerrainPlacement()` builds a layer for the canopy species |
| Terrain folder with `spline.placement` | `terrain/spline` | The same loader binds the spline to a matching mesh URI |
| Custom C++ layer such as Bistro | Terrain, masks and source geometry in the pak. The app supplies the rule | Call `AddGpuPlacementRuntime()` before renderer attachment |

## Follow an asset from disk to a draw

**Authored points.** [Asset export](../tools/source_import/src/asset_export.cpp)
writes the binary `.baked_placement` sidecar. [Cook](../tools/cook/src/main.cpp)
resolves prototype surfaces and groups points into XZ tiles with local
prototype indices. [Pak](../tools/pak_cooker/main.cpp) embeds the cooked sidecar.
Rebuild both stages if the cloud changes.

[PakWorldLoader](../app/src/PakWorldLoader.cpp) calls
[`World::LoadBakedPlacements`](../engine/src/App/world.cpp). Look for
`[World] baked placements:` and `[WorldRenderer] baked placement runtimes:`.
An invalid blob can be skipped during deserialization. If the cloud loads
but a tile is missing, check that its mesh URI resolves in the current world.
The [baked runtime](../engine/include/Engine/Placement/baked_placement_runtime.h)
can defer activation until geometry is resident. It uploads the authored
instances and skips procedural generation and spacing.

**Terrain rules.** Pass the terrain directory to Pak with `--terrain`.
The [terrain packer](../tools/pak_cooker/terrain_cook.cpp) collects habitat
dependencies and validates the optional [spline file](../engine/include/Engine/Placement/spline_placement_asset.h).
Use a logical mesh URI from the scene. The spline path requires a static
mesh with one opaque surface. In [ecotope rules](ecotope_palette.md),
`scatter` requests assets across a habitat. Use `canopy` to register a tree
species and paint the green density channel to admit sites. Check for
`[Placement] canopy species=` or `[Placement] spline` with terrain enabled.

**Custom layers.** Register a project binding with
[`PakAppConfig::prepareWorld`](../app/src/Host.h) after assets have loaded.
Capture its owner by value so it lives through renderer teardown.
The renderer copies the indexed command seeds and borrows the runtime.
Keep its layer, masks and heightfield alive. Supply a material for textured
drawing. The seeds reference the resident prototype's index and vertex
ranges. Bistro hides its source shell at the origin while retaining its mesh.

## What runs each frame

1. [WorldRenderer](../engine/src/Renderer/WorldRenderer.cpp) feeds procedural
   interests through WorldPartition. Baked clouds use their own camera-centered
   XZ windows. Residency determines which tiles are available for drawing.
2. On procedural activation, [`BeginFrame`](../engine/include/Engine/Rendergraph/placement_pass.h)
   prepares terrain samples, masks and field instructions. Compute generates
   candidates and applies optional spacing constraints. Reuse the published
   buffers across frames. After editing the source tiles, call
   `InvalidateGpuPlacementTerrain()` to advance their dependency revision.
3. For each view, the GPU culls instances, computes bin offsets, compacts
   visible indices and builds indexed indirect commands. A resident tile can
   have zero visible instances. Ordinary draws use `DrawIndexedIndirect`.
   Batched canopy packs commands for `DrawIndexedIndirectCount`.

### Canopy residency and visibility

The renderer accepts up to eight procedural layers. Ordinary layers share
128 tile slots. A batched three-LOD canopy defaults to a separate pool of
up to 512 painted tiles across the terrain, including the sampling halo.
If the paint exceeds capacity, the nearest painted tiles win, with stable
ties and a new selection only when the camera crosses a tile or the source
changes. Devices with up to 8 GiB of local memory default to 128
painted tiles. Set `TOURMALINE_CANOPY_FULL=1`
to request the full pool explicitly, or `0` for the 64-slot camera window.
Small grids and devices without counted indirect batching also use the
local path. The volumetric fog pass addresses resident crown stamps through
a local 8 × 8 grid with 16-bit slot entries.

Check for `[CanopyBatch] active=1` and compare `published` with `required`
in `[CanopyCoverage]`. The [Forest Descent run](placement_submission.md)
published 471 of 471 required tiles across a 1,600-tile grid. A published
tile can still be culled. For camera and reflection views,
`TOURMALINE_CANOPY_MIN_PIXELS` defaults to 0.45 projected render pixels
of tree height, independently of `TOURMALINE_GPU_SCENE_MIN_PIXELS`.
Sun cascades have their own caster policy.

With batching active, `TOURMALINE_CANOPY_CPU_CULL=1` (default) tests padded
tile columns for the camera, active sun cascades and applicable planar
reflection. This skips whole groups before per-instance GPU culling.
With `TOURMALINE_PLACEMENT_DIAG=1`, `[CanopyCPU]` reports tiles needing
root updates and selected view groups.
Set `TOURMALINE_CANOPY_CPU_CULL=0` to measure the cost of submitting all
groups. Field selection below controls generation independently.

Each flight retains separate camera and auxiliary index buffers. Only
tile/view pairs that survive the CPU check reserve index ranges, with
room for both records of a fading tree. Capacity grows to the next power
of two, capped by the pool's worst case. It stays at the high-water mark
until the layer is destroyed. View IDs in the packed commands still
identify the original cascades and reflection.

For inland perspectives the renderer checks whether a continuous terrain
ridge hides all possible rays to sea level. It uses existing quarter-block
height minima and a dry region around the eye. A gap, uncertain coverage
or an incomplete test keeps the mirror eligible. Water geometry remains
available, and level lake reflections have their own selection.

### Highlands canopy profile, 29 December 2026

On the RTX 5070 Ti, Highlands published all 471 painted tiles. The flight
started at `-244,1020,-9030` looking along `-0.54,-0.27,1` with
`--bench-move=31 --bench-turn=3`, seed 42, 355 measured frames and
immediate presentation. Rendering was 2880 × 1620 with bilinear scaling
to 3840 × 2160, AA off, live DDGI, hulls, SSR, fog and the shared
Vulkan pipeline cache enabled. Ray-traced sun was off.

| Device-local memory at frame 180 (MiB) | Original | Compact |
| --- | ---: | ---: |
| 64-slot window | 5,548 | 5,429 |
| Full canopy | 8,322 | 6,735 |
| Full canopy indices alone | 1,728 | 180 |

The original index allocation was 512 slots × 192² candidates × two
LOD records × four bytes × six views × two flights. Full residency still
reserves 1,008 MiB of placement instances versus 126 MiB locally. A camera
move that includes more tile/view pairs can grow the index pool.

Over the final 300 profiled frames, combined foliage depth averaged
2.32 ms versus 3.15 ms. The inland ridge hid the sea throughout this
flight, avoiding 1.15 ms of reflected tree draws per frame. The main
pass averaged 2.06 ms versus 2.28 ms. Across three separate timing runs,
loop p95 was 16.16, 16.09 and 16.09 ms compared with 18.54 ms before
the change. The high view at `0,7200,-11500` still rendered the mirror.

### Camera depth and material coverage

Camera culling also orders the survivors of each batched tree draw
from near to far, so nearer cutouts can reject more distant fragments.
Each workgroup counts 32 distance buckets per prototype in shared
memory and converts them to offsets within the existing visible range.
Both stages use the same source pivot, before render-only root correction.
A fading tree contributes to each of its two draws. Order inside one
bucket is unspecified. The number of indirect commands, their instance
counts and the packed fade values stay the same. Shadow, reflection and
ordinary opaque placement draws skip this ordering.

On an RTX 5070 Ti at 3840 × 2160 from 2880 × 1620 with linear scaling,
the same Highlands routes used hardware sun shadows, DDGI, SSR and fog.
Each run had ten warmup frames and 356 measured frames. The table shows
loop p95 in milliseconds, with one first launch per build and the median
of four further launches using the shared cache. Both builds used
task/mesh for solid trees and indexed impostors.

| Camera | First, original | First, near first | Repeat, original | Repeat, near first |
|---|---:|---:|---:|---:|
| Flight | 16.31 | 16.33 | 16.23 | 16.25 |
| Forest walk | 18.59 | 18.55 | 18.71 | 18.57 |
| Snow | 17.78 | 17.97 | 17.90 | 17.60 |

The clearest GPU improvement was on foot, where median GPU time fell
from 15.22 to 15.01 ms. Flight loop p95 was essentially unchanged.
Three matched frames per route differed by at most 5/255 in any RGB
channel. Only two pixels across the nine pairs exceeded 4/255, one
each on walking frames 191 and 344.

In a separate editor replay, Lit loop p95 at 1147 × 860 changed from
9.44 to 9.35 ms and GPU p95 from 7.24 to 7.17 ms. Unlit loop p95
with detail at 75% scale changed from 5.79 to 5.65 ms. These are
medians of two repeats per build, after one initial launch each.

Full canopy uses a separate coverage pass by default at internal pixel
counts of 1920 × 1080 or more. Set `TOURMALINE_CANOPY_DEPTH_PREPASS=1`
to request this at any resolution, or `0` for one pass. This applies to
both indexed and task/mesh draws. On terrain with G-buffer receivers,
textured batched trees then use
`PlacementMaskZ` to resolve cutout coverage and depth. `PlacementDepth`
then writes both receiver attachments at equal depth without changing
depth. Main also tests for equal depth when it loads that prepass. All
three draws use the same commands, wind, LOD fade and alpha mask.
The mask still runs at equal depth to handle coincident cutouts.

When profiling, **sum the two GPU times per frame** before computing
percentiles. Counting only `PlacementDepth` understates the cost. The
extra raster work paid off above the forest in the Highlands test and
cost more at walking height. Views without G-buffer receivers and
unbatched placements retain one depth pass.

At 1920 × 1080 on an RTX 4060 (driver 621.47), the Forest Descent
island High view took 1.82 ms for single-pass placement and 1.41 ms
for coverage plus receiver replay. These are means over the final 180
retired frames of two 240-frame Release runs per mode with a warm
pipeline cache. Frame 130 matched pixel for pixel in a separate capture
at the same camera. Recheck both modes for sparse or close-up views.

In the 1147 × 860 Highlands editor view on an RTX 5070 Ti, first-run
GPU p95 was 7.25 ms with one pass and 7.54 ms with two. The median
of two repeats was 7.19 versus 7.70 ms. Loop p95 moved from 9.90 to
10.20 ms on repeat. A separate trace at frames 120, 180, 240, 300 and
360 showed median combined placement depth time rising from 1.11 to
1.60 ms. These six timing runs used the shared cache and task/mesh
for both solid trees and terrain scatter.

### Terrain scatter on task and mesh shaders

Grass, folded ground cards and small surface meshes default to task and
mesh shaders when supported, independently of the tree path. Set
`TOURMALINE_TERRAIN_SCATTER_MESH=0` to force the vertex fallback.
Both paths use the same site IDs, placement tests,
root deformation, wind, material, fade and triangle order. The terrain
patches and water keep their existing draws.

Each task group evaluates 32 sites. A stable prefix sum retains accepted
sites and a mesh group emits up to 60 vertices from the triangle list.
A large rock can span groups, but no triangle straddles a group boundary.
The task shader checks the exact tail count even for streams of fewer
than 32 sites. No per-frame instance list is read back or allocated.

Look for `[terrain] scatter=task/mesh` when the shader pair loads.
Missing device support or an incomplete shader pair leaves vertex drawing
available. If a stream exceeds the device's task dispatch limits, all
layers in both camera passes fall back together. The main pass tests
equal depth for the ground and scatter when the same geometry has already
populated the loaded single-sample depth buffer. This also helps the
vertex fallback. Water and views without matching depth are excluded.

For a GPU breakdown, set `TOURMALINE_PLACEMENT_DIAG=1`. Look for
`[TerrainProfile]` in stderr during the benchmark. The four fields give
milliseconds for ground and scatter in TerrainDepth and Main. These
intervals exclude the mirror. They are part of the corresponding pass
times. Adding them to the pass times would double-count the work.
The diagnostic also enables placement logging, so disable it for
frame-time comparisons. See the [meadow profile](terrain_card_performance.md#meadow-turn).

#### Highlands ground routes, 29 December 2026

Ninja Release, RTX 5070 Ti, shared Vulkan cache, hidden immediate
presentation, 3840 × 2160 output from 2880 × 1620 with linear scaling.
DLSS and AA were off. Both routes used the same dense grass cook, seed
42, live DDGI, ray-traced sun, SSR, volumetric fog and task/mesh for solid
trees. The optional canopy mask pass was off. Each path ran five times
in a balanced order for the first four pairs, then vertex first. The loop includes presentation
and counts all measured frames. GPU metrics use up to the last 300 retired
frames. The table separates the first measured run from the median of
the remaining four runs, in milliseconds.

| Route | Scatter | First loop p50 / p95 | First GPU p50 / p95 | Repeat loop p50 / p95 / p99 | Repeat GPU p50 / p95 | Repeat TerrainDepth + Main |
| --- | --- | --- | --- | --- | --- | ---: |
| Meadow | Vertex | 18.43 / 19.43 | 15.75 / 16.19 | 18.43 / 19.43 / 19.82 | 15.73 / 16.13 | 5.01 |
| Meadow | Task/mesh | 18.42 / 19.46 | 15.70 / 16.15 | 18.42 / 19.42 / 19.96 | 15.74 / 16.10 | 4.96 |
| Coast | Vertex | 18.99 / 20.72 | 16.29 / 16.81 | 18.88 / 20.35 / 21.12 | 16.16 / 16.87 | 7.01 |
| Coast | Task/mesh | 18.48 / 20.09 | 15.76 / 16.42 | 18.36 / 19.61 / 20.32 | 15.68 / 16.21 | 6.54 |

The last column sums the two whole passes per frame before taking medians.
Both include other geometry. At the coast the two passes together saved
0.46 ms. In the meadow, the gain in Main largely offset the cost of the
task stage in TerrainDepth. In a separate two-pair meadow comparison,
reusing depth on the vertex path brought median GPU time from
18.27–18.38 ms down to 15.68–15.74 ms. Neither route meets the 8 ms goal.

At frames 32, 191 and 344 in the meadow and 33, 131 and 249 on the coast,
vertex and task/mesh captures differed by at most one 8-bit value in any
RGB channel. Vulkan validation covered both the task/mesh path and forced
vertex fallback. These checks cover six views on one GPU.

Reproduce with `--bench-move=2.45 --bench-turn=0.3` after ten warmup
frames. The meadow starts at `1757,573.4,-9628` facing
`0.9135,-0.05,0.4067` for 356 frames. The coast starts at
`11254.88,33.55,-4487.30` facing `-0.9781,-0.085,-0.2079` for
265 frames. The local Highlands assets are not distributed with the engine.

### Live procedural raster controls

Open **Tab → Procedurals → GPU placement**. **Task/mesh shaders**
switches solid canopy draws and enables the options for **Fitted canopy
cards** and **Opaque mesh layers**. **Terrain scatter task/mesh** controls
grass, ground cards and small terrain meshes independently. Actual path
counts reflect the last prepared frame. Turning a switch off reuses
indexed or vertex draws without unloading the map.

Use **F3** and select the palette under **Debug**. Cooked placements use
the same cluster IDs, cone cutoffs and raster classes as GPU Scene. Scatter
uses emitted triangle groups for the random palette and stays neutral in
cone mode because it has no baked cones. Indexed placements and vertex
scatter stay gray. The shaders keep the original alpha and fade tests.

### Task and mesh shaders for procedural trees

The two solid canopy LODs default to task/mesh when counted mesh draws
and the complete prototype data are available. Look for
`[PlacementMesh] solid=task/mesh cards=indexed`. The same selection applies
to the camera depth and color passes, the sun cascades and the mirror.
Octahedral cards default to indexed. See the separate controls for ground
scatter and opaque batches.
The solid fragment pipelines specialize away the alternate atlas lookups.
See the [coverage measurements](rt_placement_hulls.md#solid-tree-coverage-29-december-2026).

For a separate card experiment, set `TOURMALINE_PLACEMENT_CARD_MESH=1`
and check for `[PlacementMesh] solid=task/mesh cards=task/mesh`. It
requires counted solid draws and one complete meshlet per card prototype.
If any card fails the check, the entire card group stays indexed while
solids can still use mesh shaders. A capable batch reserves the task
command range for live switching. Reimport older canopy sources with
meshlets enabled before testing this option in a loose project. The importer bakes even the
smallest tagged canopy prototypes. The floor for generating LODs and
for baking ordinary meshes stays at 64 triangles. The pack shader
retains the indexed commands and writes a parallel
task stream with the same compact count and ordering. One task group
gathers up to 32 grounded trees of the same species. A mesh group repeats
the cooked strip, bounded by 64 vertices and 128 triangles, including
the final partial group. Both paths use the same fitted vertices,
seasonal coverage, atlas selection, material and transition.

The pack dispatch writes one 32-byte task command for each counted solid
draw. Each task group shares one grounded transform across at most 32
meshlets. Permanent meshlets have padding for wind and the maximum downward
bend of the trunk near the root. This also applies to the validated
permanent prefix in a [snowy forest](rt_placement_hulls.md#snowy-forest-29-december-2026). See the [walk and flight
comparison](rt_placement_hulls.md#tree-root-culling-29-december-2026).
The main camera reuses the current depth pyramid when available. It
declares that read on the task stage. Cascades instead test the receiver
volume swept toward the sun. This keeps off-camera casters. The last
cascade can serve receivers beyond its nominal camera split. In PCF
mode both surface shading and fog reject receivers outside the light
tile's depth range. The sweep uses the outgoing light depth plane,
expanded before projection for normal bias. It keeps the unbounded
fallback when the tile is missing, invalid or in a different origin.
Cards, seasonal attachments and ground contacts retain the larger
whole-tree bound during instance culling.

Cook with meshlets enabled. Partitioned canopy geometry gets separate
meshlet ranges for the permanent, sheltered, winter and litter parts.
The original index buffer and surface ranges do not change. Mixed
meshlets keep the full range and filter by vertex in the mesh shader.
`TOURMALINE_PLACEMENT_DIAG=1` checks the retired counted streams.
`meshletsFull` counts all solid meshlets in visible draws.
`meshletsScheduled` counts those left after seasonal selection, before
the task shader's spatial tests. For solid mesh draws, `taskTriangles`
counts triangles at the same point, including hidden parts of mixed
meshlets. `triangles` is the equivalent indexed count including cards.

On devices with mesh primitive queries, standalone Main samples a
nonempty mesh layer every 60 frames, rotating between eligible layers.
Match `[PlacementMesh] mainGeneratedTriangles` to `[CanopyBatch] camera=0`
by `retired` frame and `layer`. The difference from `taskTriangles`
measures triangles rejected in the task shader. Both counts exclude
cards on either path, depth replay, shadows and reflection draws. Generated
triangles can still be clipped or fail pixel coverage. A missing query
means no measurement.

The same standalone diagnostic uses a separate mesh query for sun
shadows. It samples cascades 0, 1, 2 and 3 on frames 60, 120, 180 and
240 respectively, then advances to the next eligible casting layer.
Join `shadowGeneratedTriangles` and `taskTriangles` by `retired`, `layer`
and `cascade=N` / `aux=N`. Only the final batch of a cascade draws the
procedural stream. Mirrors and all cards are excluded. Compare
individual samples against the same frame on a repeat run. Adding up
these four counts would combine four different view positions. Disable
diagnostics and validation for timing.

Procedural solids and GPU Scene share one registration of the cooked
meshlets and vertex heaps. Either can request the registration. For example,
`TOURMALINE_GPU_SCENE_TASK_MESH=0` keeps scene surfaces on the indexed
path while eligible procedural trees still use task/mesh. Eligible layers
keep the registration while drawing indexed so a live switch can reuse it.
Missing or incomplete registration for any solid prototype, oversized
dispatches, unavailable mesh programs or missing device features select
`indexed-fallback`. The device must support task and mesh shaders,
shader draw parameters and counted multi-draw. Use
`TOURMALINE_PLACEMENT_MESH=0` for the indexed comparison so the GPU
Scene backend stays fixed. The global `TOURMALINE_MESH=0` switch also
disables this path. When counted mesh draws are unavailable, the
renderer skips the extra per-view task command allocation entirely.
The [terrain scatter switch](#terrain-scatter-on-task-and-mesh-shaders)
is independent and defaults to task/mesh on supported devices.

#### Fitted card measurements, 29 December 2026

The [Highlands routes](rt_placement_hulls.md#production-defaults-across-three-routes-29-december-2026)
used a single Release build and the same eight species. Six cards had four
vertices and two had six. Only `TOURMALINE_PLACEMENT_CARD_MESH` changed.
The RTX 5070 Ti rendered 2880 × 1620 with linear scaling to 3840 × 2160,
DLSS and AA off, live DDGI, RT sun, SSR, fog and immediate presentation.
The shared pipeline cache stayed enabled. Each route ran in the order
I M M I I M M I I M, where I means indexed cards and M means mesh cards.
The first launch for each mode is separate. Repeat columns are medians
of four runs per mode, each with ten warmup frames, 356 measured frames
and 354 retired GPU measurements. No pass tracing or diagnostics ran
during timing.

| Route | Cards | First p95 (ms) | Repeat p50 / p95 / p99 (ms) | Repeat GPU p50 / p95 (ms) |
| --- | --- | ---: | ---: | ---: |
| Flight | Indexed | 16.25 | 15.51 / 16.42 / 16.87 | 13.12 / 13.78 |
| Flight | Mesh | 16.35 | 15.56 / 16.41 / 16.76 | 13.15 / 13.79 |
| Walk | Indexed | 18.39 | 17.38 / 18.48 / 18.95 | 14.99 / 15.54 |
| Walk | Mesh | 18.58 | 17.45 / 18.53 / 19.14 | 15.07 / 15.57 |
| Snow | Indexed | 17.86 | 16.79 / 17.77 / 18.16 | 14.39 / 15.12 |
| Snow | Mesh | 17.99 | 16.88 / 17.84 / 18.32 | 14.48 / 15.26 |

Mesh cards did not improve median GPU time on any route. Indexed cards
remain the default. Solid trees still benefit from task culling. In a
separate validation walk, frame 60 submitted 8,217,368 solid triangles
to camera task groups and emitted 1,411,815. The nearest shadow cascade
submitted 7,514,031 and emitted 4,716,186.

Nine independent 4K capture pairs compared the default and opt-in
paths. The peak absolute RGB difference on the walk (frames 32, 191
and 344) and snow route (75, 210 and 340) was 1/255. The flight
(75, 210 and 340) peaked at 5/255. In every pair the 99.9th percentile
was at most 1/255. Temporal stability between samples remains unmeasured.

### Opaque procedural meshes

Set `TOURMALINE_PLACEMENT_OPAQUE_MESH=1` to try task/mesh on opaque
spline placements and the Bistro terrain scatter layer. The default is
off. Leave `TOURMALINE_PLACEMENT_MESH` enabled. The global mesh switch
and device capability checks still apply. Benchmark export records these
placement choices independently of GPU Scene and terrain grass.

Each layer shares one material and may have up to 16 static, single-surface
prototypes. Set `runtime.meshSources[i]` with
`PlacementMeshSource::FromMesh(worldMeshId, mesh)` in the same order as
the indexed seeds. Keep the seeds even on mesh-capable hardware. If a
prototype lacks a complete meshlet stream, or the device cannot issue
enough counted draws for every slot and bin, the whole layer stays on
ordinary per-tile indexed draws. After admission the packed indexed commands
remain available if streaming changes a registration.

The camera, sun cascades and reflection share the existing visibility
and compaction code. A static layer allocates one visible index per source
per slice and one solid group. It has no card draw, wind padding or seasonal
prefix. Trees keep their two-entry LOD transitions. Look for
`[PlacementMesh] solid=task/mesh cards=none` in the log. With
`TOURMALINE_PLACEMENT_DIAG=1`, match `[PlacementBatch]` counts to primitive
samples by layer, retired frame and view. A valid empty slice reports zero
commands. The diagnostic reads back buffers and affects performance.

### Reimporting trees for the live editor

Version 2 of the seasonal meshlet partition keeps each verified canopy
tier in its spatial clusters. The two-sided placement task shader culls
wind-expanded spheres. Splitting opposing leaves by facing and then
regrouping them across a crown increases those spheres and adds mesh work.
The importer still repairs sphere bounds and keeps a conservative cone
when directions conflict. Ordinary geometry, including permanent-only
meshes, retains its facing repair. An older package remains renderable.

The next source freshness check treats previous meshlet builds as stale.
The fingerprint is shared by all sources using those import settings,
so non-tree models with meshlets enabled also get a one-time rebuild.
Imports with meshlets off keep the previous fingerprint. Opening an
already derived scene by reference does not itself run a source import.
Select the tree glTF and use Reimport, or run the Import tool with
`--meshlets on`. Rebuild the package separately for the game.

In an isolated Highlands project the reimport changed only the tree
geometry and its manifest. At editor frame 60 the same 5,274 instances
scheduled 211,715 meshlets instead of 334,808. Triangle input to the
task stage fell from 13,717,101 to 7,317,693. No tree, material or
scene IDs changed.

On 29 December 2026 a hidden Release editor ran the same static forest
view on the RTX 5070 Ti with immediate presentation, no cap and the
shared Vulkan cache. The editor window was 1920 × 1080 with a
1147 × 860 viewport. Unlit editing used 75% scale. These measurements
are separate from the 4K renderer routes. Each configuration ran three
times, changing preview modes with the mouse. Each interval below
contains 299 settled frames. Times are milliseconds. Repeats show the
median of the two remaining runs. Ground scatter used task/mesh throughout.

| Tree geometry | View | First loop p50 / p95 | Repeat loop p50 / p95 | Repeat GPU p50 / p95 |
| --- | --- | --- | --- | --- |
| Indexed, rebuilt | Lit | 15.47 / 16.46 | 15.55 / 16.58 | 9.77 / 10.31 |
| Task/mesh, mixed | Lit | 13.79 / 14.70 | 13.75 / 14.69 | 8.01 / 8.63 |
| Task/mesh, rebuilt | Lit | 13.12 / 14.19 | 12.92 / 13.94 | 7.19 / 7.85 |
| Indexed, rebuilt | Unlit with detail | 5.83 / 6.73 | 5.69 / 6.52 | 3.96 / 4.37 |
| Task/mesh, mixed | Unlit with detail | 5.89 / 6.76 | 5.85 / 6.78 | 4.15 / 4.54 |
| Task/mesh, rebuilt | Unlit with detail | 5.45 / 6.31 | 5.55 / 6.47 | 3.79 / 4.11 |

Unlit editing with detail met the 8 ms target in this view. In Lit,
the rebuilt meshlets met that target for GPU p95 alone. The total
frame still included significant CPU recording and presentation time.

## Run and verify

For a standalone baseline without a pak, follow [05_grass](../samples/05_grass/README.md).
It drives the runtime directly. To exercise the renderer's field override
with the [Bistro terrain pak](bistro_terrain.md), set `$islandHost` to the
[external sample host](map_nodes.md#which-host-to-use) and run from the
repository root in PowerShell.

```powershell
$env:TOURMALINE_TERRAIN = "1"
$env:TOURMALINE_BISTRO_TERRAIN = "1"
$env:TOURMALINE_PLACEMENT_DIAG = "1"
Push-Location out/build/x64-Release
try {
    foreach ($mode in "baseline", "schedule", "direct", "combined") {
        $env:TOURMALINE_PLACEMENT_FIELDS = $mode
        & $islandHost --pak ../../perf/BistroTerrain40/BistroTerrain40.pak
    }
} finally {
    Pop-Location
}
```

Close each viewer to launch the next mode. Use a fresh shell for other
scenes. For an authored cloud, launch `App.exe --pak <scene.pak>` without
the Bistro switches. Field modes only affect procedural heightfield generation.

| `TOURMALINE_PLACEMENT_FIELDS` | Eligible work |
| --- | --- |
| `baseline` | Default reference shader |
| `schedule` | Defer height or normal reads when the acceptance rule does not need them |
| `direct` | Read a single mask directly for a one-instruction, one-prototype layer |
| `combined` | Apply eligible ordinary optimizations together, or select the specialized canopy shader |

Spline layers stay on baseline. Extra water or wetland instructions can
disqualify Bistro from direct sampling. Canopy specialization requires a
single density plane, one mask instruction on plane zero, a 192 × 192
lattice, one to eight species, sufficient capacity and zero spacing.

For any non-baseline mode, check the `[PlacementFields]` summary at exit.
It counts tile activations that used a field optimization (`dispatched`)
or took the reference path (`fallback`). A layer with no activations
does not print a summary.

For a canopy scene, request `combined` and let several frames finish before
closing App. Check both kinds of evidence in the log.

- A positive `[PlacementFields] canopy GPU retired=` count confirms that
  the specialized scatter shader ran on the GPU. The timestamp pool can
  fill before every tile is timed. Use `[CanopyCoverage]` for residency.
- For complete specialization, the canopy summary should show a positive
  `dispatched` count, `fallback=0` and `flags=0xe0 canopy=1`. The flags
  combine all activations, and `canopy=1` identifies the loaded variant.
  Check the fallback count even when the expected flags appear.

For example, the [terrain and card profile](terrain_card_performance.md)
recorded the following in a diagnostic run with extra timestamps.

```text
[CanopyCoverage] published=471 required=471
[PlacementFields] canopy GPU retired=471
[PlacementFields] dispatched=471 fallback=0 flags=0xe0 canopy=1
```

## Check correctness before comparing performance

[PlacementFieldPlan](../engine/include/Engine/Placement/placement_field_plan.h)
walks dependencies from the acceptance output and reuses scalar slots.
[CPU replay](proposals/compiled_placement_fields.md) compares reference and
scheduled evaluation on the same in-memory snapshot. Its canonical output
bytes are a comparison format, separate from the cooked asset.
For GPU parity use the strict replay command in the linked guide.
See the [ordinary field](placement_field_qualification.md) and
[canopy](placement_canopy_qualification.md) qualification reports. Measure
tile activation separately from steady-state drawing, since a faster scatter
pass may have little impact once tiles are resident.
