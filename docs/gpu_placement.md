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

**Custom layers.** [PakApp](../app/src/PakApp.cpp) owns the
[Bistro binding](../app/src/BistroTerrain.h) through renderer teardown.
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
128 tile slots, including up to 64 for a normal canopy. One full canopy
can use a separate 512-row allocation with `TOURMALINE_CANOPY_FULL=1`.
It requires LOD batching and a device counted-indirect limit of at least
16 times the slot budget. Startup fails if full mode cannot batch.
Check `[CanopyBatch] active=` for the actual selection.

With batching active, `TOURMALINE_CANOPY_CPU_CULL=1` (default) tests padded
tile columns for the camera, active sun cascades and applicable planar
reflection. This skips whole groups before per-instance GPU culling.
`[CanopyCPU]` reports tiles needing root updates and selected view groups.
Set the switch to 0 to isolate this optimization. Field selection below
controls generation independently.

## Run and verify

For a standalone baseline without a pak, follow [05_grass](../samples/05_grass/README.md).
It drives the runtime directly. Use App to exercise the renderer's field
override. For example, after [building the Bistro terrain pak](bistro_terrain.md),
run from the repository root in PowerShell.

```powershell
$env:TOURMALINE_TERRAIN = "1"
$env:TOURMALINE_BISTRO_TERRAIN = "1"
$env:TOURMALINE_PLACEMENT_DIAG = "1"
Push-Location out/build/x64-Release
try {
    foreach ($mode in "baseline", "schedule", "direct", "combined") {
        $env:TOURMALINE_PLACEMENT_FIELDS = $mode
        .\App.exe --pak ../../perf/BistroTerrain40/BistroTerrain40.pak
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
single density plane, one mask instruction, a 192 × 192 lattice, up to eight
species and zero spacing. For non-baseline modes with tile activations, check the exit log for `[PlacementFields]`
dispatches, fallbacks and flags. A requested mode alone does not establish
which shader ran. For specialized canopy look for `flags=0xe0 canopy=1`.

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
