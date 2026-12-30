# Placement hulls for the ray tracing world

## The question this experiment answers

Can a ray see a forest as a few connected masses, keep its clearings and
still reach the short vegetation or stone below? At world-map scale the
interesting features are the outline of each stand, the break in elevation
at a clearing and the colour of the canopy. The visual reference is a
low-detail overworld seen at a grazing angle. Its raised forest islands
motivate the 8 m setting. The raster trees, terrain and camera projection
stay unchanged.

## What the mesh represents

![Concept for a shared crown envelope](images/rt-canopy-overlay.jpg)

The cyan surface is the intended approximation. Every connected stand
shares vertices across neighbouring crowns. A track between stands can
stay open. The terrain beneath the crowns has its own mesh.

![Concept for wireframe and textured canopy](images/rt-canopy-lod.jpg)

Both images above are concept art. They illustrate the shape and the
desired textured appearance. The current material path still samples
the compact probe material described below.

![CPU mesh projection of two stands, low vegetation and terrain](images/rt-canopy-cpu.svg)

The last image projects triangles produced by the CPU baker on a
synthetic stand at 4 m with 5% openings. Green is the upper layer,
orange the lower one and grey the 16 m terrain. This diagnostic uses a
simple orthographic projection and flat colours. It shows the geometry
independently of Vulkan and the lighting estimator.

## Ground in the ray scene

The terrain cooker bakes a full-extent ray mesh as it reads the height
and mask tiles. The editor uses the same sampling code. This works in
terrain-only scenes and with placement hulls disabled. It needs no
placement asset. The ground grid is uniform and uses 64 quads per
block, capped by the cooked height channel resolution and 2,560 quads per
axis. The world edges stay fixed. On a 40 km island with 1 km blocks and
a 4096-square height channel this gives 15.625 m spacing, 13,107,200
triangles before masking and a 225.06 MiB ground page. The shared geometry
allocation also reserves about 100 MiB of shading data. The acceleration
structure requires additional device memory. Moving a reflection probe
does not change ground sampling. Recook old terrain packages and rebake
lighting when the ground grid changes.

The ground uses the raster grid diagonal, upward winding and no skirts.
A centre sample of mask alpha below 0.5 removes the quad. The largest
base/red/blue weight selects one of three Ground palette entries for
linear albedo and dry roughness. The three ranges precede both hull
layers in the TLAS. They appear grey in layer inspection. The base colour
and probe views use the same material records as lighting.

**View → Ray scene → Rebuild ground** replaces the preview explicitly,
even with Hull cells off. The button requires a live idle Lit viewport.
The result stays in memory. Save the terrain source before exporting.
Export always regenerates the page from the saved terrain. The separate
Save bake action writes only the placement mesh.

The terrain package carries a single raw `terrain/rt/ground` page.
Its TRG1 header contains the side in quads and three index counts.
Shared float XYZ positions precede contiguous 32-bit triangle indices.
The reader checks the SMPA CRC, dimensions, finite positions and every
cell's winding and bounds before publishing a view of the bytes. A
pinned pak retains the original byte ranges. Unpinned readers own one
copy. Recook packages without this page to include ground.

The first ray consumer uploads the page. That upload and the acceleration
build can stall. Camera motion, palette edits, placement edits and hiding
and showing terrain reuse the static geometry. A sculpt, mask change or
terrain refresh detaches stale ground until a new explicit rebuild. A
failed replacement retains the previous allocation. Small holes, cliffs
and roads can disappear. Coarse triangles can cross detailed raster
receivers and cause self-shadowing. There is no microdisplacement, wet
surface shading, water mesh or fine texture lookup in this ground proxy.

## Bake placement hulls in Editor

Open the source world and set the viewport pivot in the desired stand.
Choose **View → Ray scene**. The first inspection mode displays base
colour. **Hull layers and edges** shows existing casters in grey, lower
hulls in orange, upper hulls in green and misses in black. The instance
identifier preserves submission order even when the backend rejects a
candidate. Active terrain contributes coarse ground. Use the full-resolution ray
setting for small triangles.

1. Choose a cell size, openings percentage and tile radius. A radius of
   seven covers 15 × 15 tiles, a 480 m square. The centre is the 32 m
   tile containing the viewport pivot. A footprint outside the square can
   still contribute to an edge tile. The radius controls the authored
   area independently of the camera far plane and streaming distances.
2. Select **New canopy graph** or **Edit RT graph** and configure the
   [placement outputs](#placement-graph-outputs). **Rebuild hulls** explicitly
   runs the CPU baker and uploads the result.
   This can block the editor. It needs a live Lit viewport and an idle
   scene. Finish active edits, GI jobs, cooks and Play first. Draft changes
   leave the published geometry untouched. A rebuild replaces the entire
   region, including any previous unsaved result. Moving the pivot alone
   has no effect until the next rebuild.
3. **Save bake** writes `bakes/world-<id>.rayhulls` in the project. **Load
   bake** restores it and its settings. Reload is disabled with an unsaved
   bake. Switching worlds requires saving or discarding a pending bake
   and retrying the switch. Closing the ray panel leaves the bake pending.
   **Save and exit** writes it even with the panel closed or in an unlit
   view, using the original bake key. The world holds a copy of the
   current result alongside the other editor bake payloads. The editor
   can work entirely from source.
4. To compare coverage, rebuild with the same pivot at 8 m and 2 m. At
   100% openings, an eligible upper crown disappears. The ray can reach
   a lower layer, ground, ordinary casters or the sky. Closed sides still occlude
   oblique rays. **Lit** leaves the chosen hulls enabled for existing RT
   lighting. **Close and restore Lit** leaves inspection and disables
   their contribution in the editor.

### Placement graph outputs

The scene's **Placement Graph** owns these choices. Its named attributes
and typed links live in `place.graph.*` editor settings in the source
`.tour`. Save the scene to retain edits. **Save bake** writes the separate
geometry used by the game. Only explicit rebuilds evaluate these branches.
Rebuild after editing the graph, terrain, accepted placements or libraries.
The Ray scene panel and TCP inspection mark changed graph inputs as
pending, including disabled or deleted outputs. Undoing back to the baked
values clears that warning. Moving nodes on the canvas is cosmetic. Loaded
geometry carries no graph provenance, so rebuild to verify it against an
authored graph. External library changes still require a manual rebuild.

Right-click the canvas to add **RT world**. Connect its **source** to
one **instances** pin. Rebuild visits every connected active output,
including graphs other than the one open on screen.

| Source | Input to the offline job |
| --- | --- |
| World canopy | Reconstruct the scene ecotope collection with the placement evaluator. Prototype indexes are species rows. |
| Instance clouds | Resolve each imported cloud's tile-local palette to that cloud's prototype rows. |
| placement.layer | Evaluate the graph with authored candidates, brush masks, transforms, prototype selection and spacing. Use real prototype mesh URIs. |

Scene terrain layers need painted ecotope masks. The editor's moving
unpainted preview patch has no fixed footprint to bake. The offline job
evaluates all painted cells together, including cells outside the
16-cell preview. Split a layer if it exceeds 256 painted cells or
1,048,576 candidates. World canopy reconstruction uses the selected
region plus a one-tile halo.

| Control | TCP knob | Meaning |
| --- | --- | --- |
| Representation | `representation` | 0 Off, 1 Bounds, 2 Isosurface. |
| Layer | `band` | 0 Lower, 1 Upper canopy. The openings filter affects only upper crowns. |
| Prototype | `prototype` | -1 includes all rows. Select a zero-based row to give one species its own output. Overlapping selections on the same source fail compilation. |
| Keep fraction | `density` | Stable sampling from 0 to 1 after raster placement acceptance. Zero disables the output. |
| Max per tile | `tileLimit` | Hard limit from 1 to 65536 retained roots per 32 m world tile per output. Zero leaves the count uncapped. |
| Base trim | `trim` | Remove 0 to 0.95 of the height from below a bounds stamp. Measured columns already have a lower surface. |

The density filters rank roots by position and stable ID. A cap retains
the lowest ranks within each root tile. Shuffling source traversal or moving
the bake centre leaves the ranking intact. Published statistics count
placements that actually intersect the region. The build log reports
eligible and retained roots, including the halo, for each output.

**Isosurface** projects [offline samples](isosurface_baker.md#native-placement-hulls)
from `bakes/<stem>.crowns`. Enter a project bundle stem of up to 64 ASCII
letters, digits or underscores in **Samples**. Generate the bundle from
source meshes first. The editor projects each rotated, scaled sample column
into the selected grid, collapsing vertical gaps. The result is a welded
envelope. Missing keys, invalid bundles or exhausted budgets abort before
publication. With no enabled outputs the editor keeps the previous bake.
Turn off **Hull cells** to inspect the scene without placement hulls.

#### Highlands example

Set the pivot in a forest, choose 4 m cells, radius 7 and 10% openings.
**New canopy graph** connects World canopy to RT world with upper bounds
and 0.55 base trim. Compare this with Isosurface using the exported
`canopy` bundle. Try keep fraction 0.75 and max per tile 16. For mixed
representations, set the original output to row 0 and connect another
RT world output to the same source for row 1. Add outputs for all other
species you want represented. The raster forest remains unchanged.

To repeat the edit over authenticated TCP after exercising the UI, use
the isolated project copy and substitute the current scene, graph and
output IDs. The scaffold's output is node 2. Inspect `graph S` and follow
its node cursor to confirm the IDs before writing.

```text
v2 rayscene S graph
v2 graph S bundle G 2 canopy
v2 knob S G 2 representation 2
v2 knob S G 2 density 0.75
v2 knob S G 2 tileLimit 16
v2 rayscene S rebuild
v2 rayscene S stats
```

### Package and use

Declare `ray-hulls bakes/world-<id>.rayhulls` after its `world` in the
project recipe. The file is a tracked cook input. With Pak directly use
`--world-ray-hulls <file>` after `--world <name> <tour>` or `--ray-hulls
<file>` for a single scene. Pak validates the entire payload before staging
it as `gi/<stem>.rayhulls` in the world's bake channel. The standalone
pak uses the output stem. Independent worlds use their world identifiers.
Pak keeps exact mesh URIs first. It drops a leading content directory only
when the complete remaining URI resolves in the cooked scene tables. It
reports unresolved material ranges, which fall back to neutral shading.
The source bake and the indexed geometry stay unchanged.

Enable **RT placement hulls** in App or set `TOURMALINE_RAY_HULLS=1`.
The default is off. The activation switch alone does not request any rays.
Hardware sun shadows default to off. Enable them explicitly in the
shadow settings or with `TOURMALINE_RAYTRACED_SHADOWS=1`. A value of
`0` disables an authored override. DDGI and the camera ray modes can
still request the ray scene independently.

Open **Tab → Debug → Debug view → RT world** or launch with
`TOURMALINE_DEBUGVIEW=rtworld`. **RT inspection** starts in **Raster
proxies + textures**. It shows the placement hulls with the current
textured terrain and ordinary alpha-tested scene meshes for context.
Turn off **Textured terrain context** or use `TOURMALINE_DEBUGVIEW=rt_proxy`
to inspect the actual gray ground triangles used for rays. The two
ground representations are mutually exclusive. The preview itself
needs no ray tracing acceleration structure.

Toggle **Ground**, **Lower** (amber) and **Upper** (green)
independently. **Hull opacity** uses a screen-door pattern to reveal
objects behind the placement shells. The bake stores positions without
UVs. Projected material colour helps identify the surface, and the facets
show the actual resolution. Neither transparency nor projected texture
holes affect ray intersections. A bake marked **preview only** is visible
for inspection even when placement hulls are disabled for rays.
Switch to a ray mode to check actual hits. **F1** returns to Lit.

The renderer loads the prepared indexed geometry once when needed. It has no
placement baker, opening slider or camera-driven retessellation. To
change the result, rebuild and save it in Editor and repack the world.
The device still builds acceleration structures for submitted geometry.

### What the ray actually samples

**Denoise probe lighting** applies a spatial filter to the camera probe
readout. It compares logarithmic first-hit distances from the ray scene
and keeps sky misses separate. Compare `rt_probe` with `rt_probe_raw`
at the same camera. The filter has no history and leaves probe updates,
bakes and the other inspection modes unchanged.


| RT inspection ray mode | Displayed result |
| --- | --- |
| RT base color | RayHitMaterial from the committed instance, with the same base factor and resident texture mip as DDGI. |
| Probe lighting | TraceProbePath from the camera, with current bounce count, indirect and sun scales, shadow rays, geometry normals, emission and sky misses. |
| Diffuse reflectance | Resolved base times (1 − resolved metallic), before lighting. |
| Metallic | Resolved metallic factor including the selected texture channel. |
| Roughness factor | Stored scalar only. The diffuse estimator has no roughness texture lookup or specular lobe. |
| Emissive radiance | Resolved base times the non-negative scalar emission. |
| Hull layers + edges | Surface class and triangle edges, independent of material. |

For a diagnostic check, put an emissive surface, a metallic object and a
textured crown in one view. Verify a material edit changes base colour
without moving the silhouette. Fully metallic surfaces should be black in
diffuse reflectance. Verify missing texture slots retain material factors.
Compare a probe-lighting sky miss with a black base-colour miss. Disable
the camera mode and verify sun visibility returns. Repeat after streaming
a texture and after reloading shaders.

Material modes show the compact RT representation. A shared atlas can
resolve to the same coarse colour across a whole patch. The probe lighting
view uses one stable sample per pixel, the camera far distance and the
probe estimator's own near-ray bias and backface rejection. It can be
noisy, and is not the final temporally accumulated probe field. Lighting
and emission use a per-channel x/(1+x) display curve. Other channels clamp
to [0,1]. Black is a miss except for the lit sky.

The diagnostic reuses the R32F visibility target. Hardware rays add a
40-byte suffix to the 56-byte push prefix for material, vertex and index
addresses and probe settings. Screen-space contact shadows retain their
56-byte push. Missing required addresses force the layer view. The camera
dispatch encodes square-root RGB as an exact 24-bit integer in R32F.
Tonemap mode 7 point-samples before unpacking. Main never receives the
packed value as sun visibility. This dispatch replaces hardware sun
visibility during inspection. It runs over background pixels too.

## From placements to triangles

| Stage | Contract | Main source of error |
| --- | --- | --- |
| Procedural input | QueryCanopy reconstructs roots from source terrain and ecotope masks in the requested area. Use its species, scale and yaw. | Wind, seasons and later GPU constraint kills are absent. |
| Authored input | Resolve tile-local palette IDs or evaluate the graph's Layer. Transform the chosen prototype bounds or sample columns. | AABB ellipses exaggerate slender rotated objects. Unresolved materials use neutral solid shading. |
| Footprint | Add a stamp to each intersected 32 m tile. Test ellipse versus cell area on a world-aligned XZ grid. | Conservative occupancy expands edges by up to a cell. Very narrow streams can close. |
| Layer fit | Honor the explicit layer on each RT world output. | A mixed prototype table needs a separate output per row to split heights. |
| Height and material | Highest top wins within each layer. Apply base trim to bounds and quantize vertical bounds outward in quarter-cell increments. | Overhangs, trunks, multiple strata within one band and true foliage density are lost. |
| Openings | Compare a deterministic grid hash modulo 100 with the slider. Remove an entire upper crown cell before clipping lower overlap. | The slider is an expected area fraction. Individual tiles need not match it. LOD changes resample openings. |
| Mesh | Weld edge neighbours, fit the roof and underside and close only exposed edges. | A ray originating inside a shell can see a backface. Coarse cells can bridge narrow gaps. |
| Publication | Group indices by layer and material, upload once through UploadStaticGeometry and append identity transforms to the existing shared ray scene. | Explicit publication and BLAS construction can stall. Edits require a fresh bake. |

The bake collects both layers before triangulation. Each directed edge
has a world-space segment key including its layer and crown/solid class.
On a resolution boundary the coarse side splits at fine endpoints. Paired
segments join the corresponding corner fans. This lets adjacent species
share the same seam while retaining separate material ranges. Diagonal
contacts stay independent. The resulting mesh has no wall along matched
edges. Tile-local layer disagreement can still leave two separate rims.

The roof and underside average incident intervals at each shared vertex.
Measured columns retain their sampled profile. Exposed crown edges bend
down and taper toward the underside. An isolated crown gets a centre
peak. Ordinary quads choose the diagonal with the smaller roof height
change. Transition cells use a centre fan to meet every split edge.
The selected cell size controls triangle density. This spends more
triangles than large flat rectangles on uniform fields.

Graph outputs bypass the native baker's automatic height clustering.
Two identical trees on different terraces stay in the same layer.
Lower solids never receive random holes.
An opening is a geometric decision shared by all rays. There is no noisy
per-bounce coin flip, extra any-hit shader or opacity micromap requirement
for the hulls.

The top-down bake is an **indexed material map**. A texel stores a material
identity together with the height interval. Triangles sharing a material
and layer are submitted together in one BLAS range. Existing hit records carry base
colour, emissive intensity, metallic and roughness factors and the resident
base and metal texture slots. Live probe shading samples the existing
coarse mips. This avoids a new descriptor and keeps a rock from averaging
with adjacent leaves. It cannot reproduce spatial variation inside a
single atlas, species tint, normal maps or UV-dependent alpha. A true
orthographic mesh capture with a filtered PBR atlas is a follow-up when
those differences dominate. Compare its colour error and residency cost
against this palette before adding another texture stream.

## Lifetime and failure modes

- Auto uses 2 m below three tiles, 4 m below eight and 8 m beyond,
  measured from the fixed bake anchor. The selected resolution and
  deterministic openings are part of the asset. Neither camera movement
  nor tile publication changes those triangles.
- Rebuild after changing placements, heights, canopy assets or masks.
  Changes to density and silhouette are not detected automatically.
  Material references resolve by mesh URI. Changes to ordinary material
  values and texture residency can update lighting without retessellation.
  An unresolved reference uses neutral shading.
- Rebuild and save to get connected geometry. Existing RHUL v1 assets
  still load as prisms. The new RHUL v2 asset permits shared triangle
  indices and variable-length ranges. It contains the plan, counters, material ranges, vertex
  positions and indices. The reader checks the version, size, checksum,
  finite bounds, complete index partition, layer ordering and index range.
  Manual publication swaps complete assets. Failure to decode or allocate
  a replacement leaves the current generation intact. A missing initial
  asset leaves ordinary casters available.
- Stamps with a horizontal radius above 32 m are excluded. The offline
  budget is 1,048,576 tile entries or vertices and 4,096 material ranges.
  Use a smaller region when the baker reports overflow. An explicitly
  baked fully open crown field can validly have zero triangles.
- The renderer retains the published allocation across toggles and retires
  previous generations through deferred frees. At the vertex ceiling
  position and shading streams cost 28 MiB plus up to 24 MiB of indices. Budget
  for CPU scratch, upload staging and acceleration structures separately.
  The experiment adds placement coverage. It leaves ordinary casters,
  splines and particles on their existing paths.

## Validation and release gates

Build RayHullTests and run ctest -R ray_hull_tests --output-on-failure.
The same CPU test can be compiled without Vulkan from the repository root.

    g++ -std=c++20 -Wall -Wextra -Werror -pedantic -Iengine/include tests/ray_hulls_cpu.cpp -o /tmp/ray-hulls
    /tmp/ray-hulls

For the uniform synthetic 64 m square fixture, 1,024 stamps, 25% openings,
the measured CPU outputs are as follows. These are geometry counts only.

| Cell | Upper cells retained | Open | Triangles |
| --- | ---: | ---: | ---: |
| 2 m | 806 | 218 | 4,788 |
| 4 m | 197 | 59 | 1,236 |
| 8 m | 45 | 19 | 340 |

### Historical Highlands measurements, 28 December 2026

These results predate the connected meshes and coarse ground. Repeat
them before making performance claims about the new geometry.

A private Highlands test at 35fc5fc5b used an RTX 5070 Ti, Release,
3840×2160 output from 2880×1620 via the tonemap linear sampler, AA off,
DLSS off, immediate presentation, RT sun, live DDGI with three bounces,
SSR and volumetrics. The shared Vulkan cache was loaded for every run.
The camera stayed at (-266.9, 1008.3, -8966.2) facing (-60.1, -69.36, 74.2).
Five rounds rotated the order. The first run of each configuration is
separate. Repeat values are medians of four per-run results. Frame times
include all 355 measured frames, GPU timings use the final 300 of 353
retired samples. Launch seeds were unpinned.
These initial runs predate content-relative material rebinding. They
measure geometry and timing, with neutral shading on unresolved ranges.

A later test used measured canopy columns, a 0.55 normal blend on both
tree tiers, the same view and a fixed seed of 42. The 4 m editor bake
covered 4,319 placements over 224 occupied tiles and produced 113,556
triangles in 2,271,563 bytes. Pak rebound all seven material ranges.
Three 355-frame runs each installed one generation. First / repeat loop
p95 measured 26.11 / 26.07 ms. The corresponding GPU p95 was 20.93 /
20.96 ms over the final 300 retired frames. Repeat is the mean of two
runs. These are separate workloads, so the difference does not isolate
the cost of measured columns.

| Cells | Triangles | Asset bytes | First frame-loop p50/p95 (ms) | Repeat loop p50/p95/p99 (ms) | Repeat GPU p50/p95 (ms) | RT sun / DDGI trace p50 (µs) |
| --- | ---: | ---: | --- | --- | --- | --- |
| Off | 0 | 0 | 25.34 / 26.66 | 24.66 / 26.15 / 26.89 | 20.18 / 20.63 | 43.3 / 4.7 |
| Auto | 98,256 | 1,965,924 | 25.45 / 26.73 | 24.43 / 26.03 / 26.95 | 20.27 / 20.84 | 89.9 / 7.7 |
| 2 m | 233,040 | 4,661,604 | 25.50 / 26.86 | 24.40 / 25.84 / 26.60 | 20.19 / 20.72 | 90.9 / 7.8 |
| 4 m | 89,184 | 1,784,484 | 25.05 / 26.30 | 23.81 / 25.30 / 26.33 | 19.91 / 20.45 | 88.0 / 7.7 |
| 8 m | 34,656 | 693,924 | 25.47 / 26.63 | 24.46 / 25.67 / 26.32 | 20.22 / 20.71 | 85.2 / 7.3 |

The 480 m bake included 4,286 placements over 224 occupied tiles, with
15% openings. A separate editor run with Vulkan synchronization validation
measured rebuild / installation at 7.60 / 4.08 ms for Auto, 13.56 / 7.65 ms
at 2 m, 7.35 / 4.24 ms at 4 m and 4.72 / 2.50 ms at 8 m. Installation is
the time in the editor publication call, excluding later AS work.

In packaged playback the hulls added 12 TLAS instances to 202,766, with
one install and one initial scene AS build per enabled run. Median repeat
initial AS time (including all geometry and waits) varied from 47 to 78 ms.
No further builds appeared. Pass times include shading and dispatch costs.
The off case lacks placement occluders. Differences in loop time do not
establish a speedup or a quality ranking. At 4 m placement depth took
5.07 ms and the four raster shadow cascades together took 6.58 ms.
The full scene missed 16.67 ms even without these hulls.

The editor also exercised the views above, beside and below the canopy,
a jump out to sea, return, save, reload, empty-region rejection and
repeat rebuilds. The 8 m files matched byte for byte. Failed bakes kept
the previous publication. A moving 4K performance run, a full tree
geometry reference and peak heap measurement remain separate checks.

### Connected canopy and ground measurements, 28 December 2026

A second run used the same Highlands camera, renderer settings and
sampling windows described above. All four cases ran on the same
Release executable with seed 42. Each case ran five times in rotating
order. First is the first launch with the shared cache. Repeat is the
median of the next four per-run results. DDGI trace sums both cascades
per frame. All 20 launches loaded the cache, rendered 2880×1620 into
3840×2160 and built the initial ray scene once.

| Package and enabled proxies | First loop / GPU p95 (ms) | Repeat loop p50 / p95 / p99 (ms) | Repeat GPU p50 / p95 (ms) | RT sun / DDGI trace p50 (µs) | Initial AS build (ms, repeat) |
| --- | --- | --- | --- | --- | --- |
| Previous, both off | 26.35 / 21.14 | 25.25 / 26.46 / 27.00 | 20.64 / 21.23 | 43.3 / 9.3 | 43.43 |
| Previous, 4 m cells | 26.51 / 21.08 | 25.24 / 26.45 / 27.19 | 20.62 / 21.21 | 86.6 / 12.1 | 43.60 |
| New, ground only | 26.62 / 21.33 | 25.31 / 26.49 / 27.12 | 20.71 / 21.32 | 143.9 / 13.4 | 45.98 |
| New, ground and 4 m surface | 27.05 / 21.20 | 25.26 / 26.63 / 27.29 | 20.67 / 21.24 | 122.0 / 15.8 | 44.27 |

The new package contains 524,288 terrain triangles in 9,449,504 bytes
and three material ranges. The 4 m canopy shrank from 113,556 triangles
to 58,348 and from 2,271,563 to 1,032,515 bytes. All seven canopy
ranges found their materials. The two packages have different shadow
coverage. These stationary results do not establish visual parity or
a frame-rate improvement. The full view still exceeds 16.67 ms.

In a separate editor run with Vulkan validation requested, the first
explicit ground build took 13.74 ms plus 4.42 ms to install. This
excludes the subsequent acceleration build. A TCP rebuild produced the
same counts. The inspector loaded a v1 bake, rebuilt the same region
at Auto and 2, 4 and 8 m, and produced byte-identical repeated 8 m
files. A sculpt stroke changed 368 samples. Both that stroke and a
separate ecotope repaint hid the ground without advancing its generation.
Undo restored the sampled source values. An explicit rebuild brought
the mesh back.

### Moving Highlands comparison, 28 December 2026

The Release build at f3eba4b62 used the private 480 m woodland bake
with 15% openings. Run Benchmark with `--disable_control --bench 356
--bench-passes --present immediate --bench-move=31 --bench-turn=3`.
Start at (-244, 1020, -9030) facing (-0.54, -0.27, 1). The ten warmup
frames hold the camera still. The last eye was (-352.542, 978.164,
-8888.481) in every launch. The hidden Vulkan window used 3840×2160
output and 2880×1620 internal rendering via the tonemap linear sampler.
The GPU was an RTX 5070 Ti. Live DDGI, RT sun, SSR and volumetric fog
were enabled. AA and DLSS were off. Seed 42 and the shared pipeline
cache were fixed. Ground only uses the 4 m package with hulls disabled.

Five rounds rotated launch order. First is the first launch of each
case. Repeat is the median of the next four per-run results. Loop
times include presentation and all 356 measured frames. GPU and pass
times use the last 300 of 354 retired frames. Trace sums both cascades
per frame. AS includes the CPU work and wait for the initial build of
the entire ray scene. It is outside the measured flight.

| Canopy | Triangles | First loop / GPU p95 (ms) | Repeat loop p50 / p95 / p99 (ms) | Repeat GPU p50 / p95 (ms) | RT sun / trace p50 (µs) | Initial AS (ms) | Worst crossing (ms) |
| --- | ---: | --- | --- | --- | --- | ---: | ---: |
| Ground only | 0 | 32.01 / 23.62 | 30.04 / 31.57 / 32.33 | 22.57 / 23.49 | 141 / 14 | 46.44 | 32.89 |
| 2 m | 223,004 | 31.87 / 23.57 | 30.23 / 31.90 / 32.90 | 22.59 / 23.49 | 102 / 23 | 46.06 | 33.54 |
| 4 m | 58,348 | 31.99 / 23.63 | 30.10 / 31.81 / 32.47 | 22.60 / 23.54 | 127 / 23 | 47.96 | 32.67 |
| 8 m | 15,472 | 31.80 / 23.52 | 29.96 / 31.66 / 32.31 | 22.42 / 23.40 | 96 / 22 | 43.53 | 32.86 |
| Auto | 72,252 | 31.58 / 23.50 | 30.00 / 31.70 / 32.85 | 22.58 / 23.50 | 101 / 23 | 43.19 | 37.02 |

Worst crossing is the maximum loop time across repeat runs within two
frames of each 32 m boundary, clipped to the measured window. The
crossings occur at measured frames 14, 49, 88, 163, 166, 248, 264, 335
and 355. Each launch built the ray scene once and logged six cache
hits. No ecotope tiles exited. This does not measure eviction or
replacement. The streaming pool peaked at 895 MiB. A separate 4 m
diagnostic sampled 5,548 MiB of device-local usage at frame 315.
That single reading is insufficient to establish peak VRAM use.

#### Isolating the forest cost

Three runs per row used the same path and settings as above. The first
two replayed the same December 26 ForestDescent-gi package on the
archived 2793518d5 executable and its matching shaders, then on the
December 28 build. The last two used a pair of private Highlands cooks
on the new build. Only the optional edge recipe changed in that pair.
These controls have no ray hulls or coarse ground mesh.

| Build and content | Median loop p50 / p95 (ms) | GPU p50 (ms) | Four raster cascades p50 (ms) | Placement depth p50 (ms) |
| --- | --- | ---: | ---: | ---: |
| Dec 26, common release | 27.34 / 29.06 | 19.83 | 4.94 | 2.43 |
| Dec 28, common release | 27.05 / 28.71 | 19.69 | 4.94 | 2.46 |
| Dec 28, original stand mix | 26.89 / 28.45 | 19.40 | 4.94 | 2.46 |
| Dec 28, test edge mix | 30.19 / 31.63 | 22.71 | 6.65 | 3.88 |

The test mix puts seven of eight edge tickets on species 5 and the
other on species 4 across rows 3 through 6. This stress recipe changes
the mesh at existing sites. It is confined to the lab. Its two largest
pass increases are 1.72 ms of raster shadows and 1.42 ms of placement
depth. The same-package runs show no comparable slowdown from changing
the executable and shaders alone. These numbers apply to this forest
flight and cannot establish the performance of the full descent.

#### Procedural task/mesh comparison, 29 December 2026

At eee3ffd35 the same moving Highlands workload used the 4 m hulls and
the edge recipe above. This run recooked the eight seasonal prototypes
with meshlets split at each seasonal boundary. Their vertex and original
index bytes were unchanged. Both paths used the same recook, the same
GPU Scene backend, 64 resident tiles and the shared pipeline cache.
Only `TOURMALINE_PLACEMENT_MESH` changed. The first launch follows
validation and diagnostics with the cache enabled. It is not a cold
driver measurement.

| Solid tree path | First loop p50 / p95 (ms) | First GPU p50 / p95 (ms) | Four repeats, median loop p50 / p95 / p99 (ms) | Repeat GPU p50 / p95 (ms) | Worst measured frame in five runs (ms) |
| --- | --- | --- | --- | --- | ---: |
| Indexed | 21.62 / 22.82 | 16.82 / 17.51 | 21.50 / 22.83 / 23.54 | 16.89 / 17.60 | 24.43 |
| Task/mesh | 20.67 / 21.98 | 16.12 / 16.66 | 20.91 / 22.12 / 22.85 | 16.27 / 16.85 | 23.29 |

Four-cascade raster fell from 1.63 to 1.08 ms and Main from 3.69 to
3.49 ms. Placement depth rose from 3.63 to 3.69 ms. In a separate
diagnostic at retired frame 360, seasonal selection scheduled 116,440
of 210,540 camera meshlets before spatial culling. Distant cards kept
their indexed draw. A single additional pair using the original mixed
meshlets gave 16.94 ms GPU for task/mesh and 16.89 ms for indexed.
Indexed remained the default at this checkpoint. The later tests below
include the optimized mixed layout. Use the
[placement switch and counters](gpu_placement.md#task-and-mesh-shaders-for-procedural-trees)
to compare on other content.

Separate camera diagnostics on the same segmented cook measured
solid-tree triangles before and after the task shader. The last column
comes from Vulkan mesh primitive queries in Main. Matching the six
samples by original frame and layer gives 35.71% rejection across
22,130,361 input triangles. With camera meshlet culling disabled, all
six query results matched the input counts exactly.

| Retired frame | Scheduled triangles | Generated triangles |
| --- | ---: | ---: |
| 60 | 3,405,870 | 2,654,470 |
| 120 | 3,570,284 | 2,733,957 |
| 180 | 3,696,292 | 2,718,225 |
| 240 | 3,816,416 | 2,638,738 |
| 300 | 3,657,710 | 2,124,807 |
| 360 | 3,983,789 | 1,357,850 |

Two additional runs per configuration with diagnostics disabled isolated
the task shader's spatial tests. With these tests, median GPU time was
16.27 ms on both runs. Bypassing them for the camera raised it to
16.56 and 16.59 ms. Bypassing them everywhere raised it to 17.17 and
17.20 ms. Cascade raster rose from 1.07 and 1.08 ms to 1.68 and 1.69 ms.
These controls kept mesh dispatch enabled throughout.

The maximum per-channel differences between indexed and task/mesh were
5, 5 and 5 out of 255 at frames 75, 210 and 340. At frame 340 the
mean absolute difference was 0.0162. A static ground check with fog,
motion blur and automatic exposure disabled reached 11. These samples
do not establish parity across all viewpoints or weather. The hidden
window includes time waiting for presentation. Neither path meets the
8 ms frame target on this flight.

#### Forest CPU and coverage follow-up, 29 December 2026

Using the same 356-frame route, camera, features and segmented cook, we
reused native geometry and spatial leaf publications on stable frames,
counted LODs during chain rebuilds, and replaced dense leaf ID sorting
with a slot bitmap. The CPU timing probe on the render thread measured
3.52 / 4.34 ms median / p95 in frame elements before the publication
changes and 2.02 / 2.86 ms afterward. GPU publication remains per flight.
Slot recycling still waits for in-flight frames to retire. These probes
were separate from the benchmark runs.

In a diagnostic with only the camera's middle tree LOD omitted, GPU
time fell from 16.27 to 11.88 ms. Omitting only the distant cards gave
15.91 ms. This includes changes in the surfaces visible behind those
trees. The table below retains all LODs. With
`TOURMALINE_CANOPY_DEPTH_PREPASS=1`, a cutout-only pass rejects
hidden leaf layers before populating both receiver attachments. The
coverage column adds `PlacementMaskZ` and `PlacementDepth` within each
frame before taking medians.

| Solid tree path | First loop p50 / p95 (ms) | First GPU p50 / p95 (ms) | Four repeats, median loop p50 / p95 / p99 (ms) | Repeat GPU p50 / p95 (ms) | Repeat coverage (ms) | Worst measured frame in five runs (ms) |
| --- | --- | --- | --- | --- | ---: | ---: |
| Indexed | 18.65 / 19.72 | 15.82 / 16.58 | 18.61 / 19.84 / 20.38 | 15.78 / 16.60 | 2.68 | 21.51 |
| Task/mesh | 18.21 / 19.20 | 15.21 / 15.70 | 18.01 / 19.01 / 19.60 | 15.13 / 15.74 | 2.72 | 20.56 |

These runs used the split path and shared cache following diagnostics.
Comparing the coverage change alone, the largest RGB channel
difference at frames 210 and 340 was 1/255 for task/mesh. A fixed view
with volumetrics, motion blur and automatic exposure disabled also
differed by at most 1/255 on each path. The camera was about 52 m above
the sampled ground at that location. The flight remains over 8 ms.

A second route started at (-305, 930.5, -8875), about 2 m above the
source heightfield, looking along (0.9659, 0.12, 0.2588). Over 356 frames
with speed 2.45 and turn 0.3, the extra raster work **cost** time. Two
runs per configuration in reverse order gave these median coverage times.

| Walking under the canopy | Single pass (ms) | Separate coverage (ms) |
| --- | --- | --- |
| Indexed | 2.58 and 2.58 | 3.27 and 3.31 |
| Task/mesh | 2.70 and 2.70 | 3.35 and 3.36 |

Keep separate coverage opt-in. Test both viewpoints when changing the
canopy. Above the trees, overlapping cutouts dominate. At walking height
the task/mesh runs spent 5.81 to 5.84 ms on the four sun cascades.

#### Tree root culling, 29 December 2026

A bare tree's root flare can bend downhill by at most 1.5 local metres.
The task shader now expands the bounds of low meshlets by that amount
in addition to the 0.25 m wind allowance. The vertex and culling stages
share these limits. Seasonal tiers remain exempt because ground
attachments can move to match a separate contact surface. The draw
order, instance list and LODs are unchanged.

The forest walk and flight above used the same segmented cook and
task/mesh renderer on both sides of this comparison. Both also include
the [terrain depth change](gpu_placement.md#terrain-scatter-on-task-and-mesh-shaders).
The flight uses separate cutout coverage. The walk uses one depth pass.
Each row reports one first run and the medians of four repeats, in ms.
The cascade column sums all four shadow passes within each frame.

| Route | Include low meshlets in culling | First loop p50 / p95 | First GPU p50 / p95 | Repeat loop p50 / p95 / p99 | Repeat GPU p50 / p95 | Repeat cascades |
| --- | --- | --- | --- | --- | --- | ---: |
| Walk | No | 22.76 / 23.80 | 19.85 / 20.32 | 22.80 / 24.07 / 25.00 | 19.82 / 20.39 | 5.83 |
| Walk | Yes | 22.01 / 23.25 | 19.03 / 19.47 | 22.00 / 23.17 / 23.68 | 19.05 / 19.54 | 5.22 |
| Flight | No | 17.07 / 18.27 | 14.04 / 15.17 | 16.95 / 18.13 / 18.58 | 14.10 / 15.06 | 1.10 |
| Flight | Yes | 16.92 / 18.21 | 14.11 / 15.12 | 16.93 / 18.25 / 18.55 | 14.10 / 15.06 | 1.08 |

The flight is effectively tied. At frame 60 of the walk, the camera
scheduled 8,217,368 solid triangles in both diagnostics. The hardware
query counted 2,063,707 before and 1,704,644 after culling changed.
The maximum per-channel RGB differences on the walk were 1, 1 and 3 out
of 255 at frames 32, 191 and 344. On the flight the maximum was 5 at
frames 75, 210 and 340. At frame 340, 0.003% of pixels differed by more
than 4. This is a sample of six views. Neither route reaches 8 ms.

#### Solid tree coverage, 29 December 2026

The mesh shader only draws the near and middle tree meshes. Their two
alternate atlas coordinates and view weights are always zero. Specialization
constant 35 removes the three-view selection from the mesh fragments at
pipeline creation. The original indexed fragment still selects a view for
each pixel quad of the distant cards. Both paths keep the alpha, LOD,
snow and close-range masks. This uses the existing pipeline binds.

Both builds include [raster class ranges](gpu_scene_task_mesh_raster.md)
and use the same segmented forest on an RTX 5070 Ti. The 3840 × 2160
output uses 2880 × 1620 internal rendering and linear scaling at tonemap.
The hidden window uses immediate presentation, live DDGI, ray-traced sun,
SSR and volumetrics. The walk uses one depth pass. The flight uses a
separate cutout pass. Each route alternates builds for five runs each.
Loop percentiles cover 356 moving frames. GPU percentiles use the last
300 of 354 retired frames. Repeat columns are medians of four runs in ms.

| Route | Mesh fragments | First loop p50 / p95 | First GPU p50 / p95 | Repeat loop p50 / p95 / p99 | Repeat GPU p50 / p95 | Repeat cascades |
| --- | --- | --- | --- | --- | --- | ---: |
| Walk | Shared | 20.37 / 21.56 | 17.32 / 17.76 | 20.10 / 21.40 / 21.99 | 17.17 / 17.62 | 5.22 |
| Walk | Specialized | 18.34 / 19.74 | 15.49 / 15.86 | 18.41 / 19.54 / 20.23 | 15.48 / 16.07 | 3.89 |
| Flight | Shared | 15.78 / 17.02 | 12.95 / 13.78 | 15.70 / 16.79 / 17.13 | 12.81 / 13.59 | 1.07 |
| Flight | Specialized | 15.02 / 16.02 | 12.26 / 12.98 | 15.11 / 16.19 / 16.66 | 12.26 / 13.03 | 0.83 |

The shared pipeline cache stayed on. The very first use of the changed
build spent 1801 ms on frame one, outside the measured walk. With the
saved cache the first frame of the repeat runs took a median 451 ms on
the walk and 440 ms in flight. Pipeline counts stayed at 50 graphics
and 40 compute for the walk. Frame 60 still produced 1,704,644 solid
camera triangles. Five of six captures differed by at most 1/255 per RGB
channel. On walk frame 344, 12 pixels differed by more than 1/255, with
a maximum of 5/255. Repeating that frame with each build gave a maximum
of 1/255 between the new and repeated control captures.

A second comparison switched only `TOURMALINE_PLACEMENT_MESH` in the
specialized build. GPU Scene, terrain scatter and the coverage policy
stayed fixed on each route.

| Route | Solid geometry | First loop p50 / p95 | First GPU p50 / p95 | Repeat loop p50 / p95 / p99 | Repeat GPU p50 / p95 | Repeat cascades |
| --- | --- | --- | --- | --- | --- | ---: |
| Walk | Indexed | 22.21 / 23.36 | 19.27 / 19.78 | 22.36 / 23.48 / 24.16 | 19.35 / 19.89 | 6.29 |
| Walk | Task/mesh | 18.56 / 19.63 | 15.69 / 16.10 | 18.61 / 19.68 / 20.40 | 15.66 / 16.15 | 3.89 |
| Flight | Indexed | 16.43 / 17.76 | 13.70 / 14.62 | 16.25 / 17.39 / 17.80 | 13.52 / 14.37 | 1.64 |
| Flight | Task/mesh | 15.31 / 16.51 | 12.43 / 13.18 | 15.12 / 16.24 / 16.81 | 12.30 / 13.17 | 0.83 |

The first task/mesh walk hit 154.42 ms at frame 181, including
135.05 ms in the CPU interval labelled uniforms. The retired GPU frame
took 15.23 ms and the pipeline count stayed flat. The longest frame in
the other four task/mesh walks took 21.89 ms. The flight reached 60 FPS
at p95 but missed at p99. Both routes remain above 8 ms.

#### Forest runs without diagnostic logging, 29 December 2026

At 7f181ff33 we repeated the walk and flight without
`TOURMALINE_HITCH_LOG`, `TOURMALINE_PLACEMENT_DIAG` or
`--bench-passes`. All 20 launches used the same segmented forest, 4 m
hull bake, shared pipeline cache, 10 warmup frames and 356 measured frames.
The camera, pass settings and resolution match the coverage test above.
The walk starts at (-305, 930.5, -8875) facing (0.9659, 0.12, 0.2588)
with `--bench-move=2.45 --bench-turn=0.3`. This is a hidden-window
renderer test. The loop includes presentation. The historical GPU column is the final
exponential moving average (EMA) of the timer with weight 0.08 per
retired frame. It emphasizes the end of the route. All times are milliseconds.

| Route | Tree path | First loop p50 / p95 | First GPU EMA | Repeat loop p50 / p95 / p99 | Repeat GPU EMA | Worst of four repeats |
| --- | --- | --- | ---: | --- | ---: | ---: |
| Walk | Indexed | 22.47 / 23.52 | 19.16 | 22.20 / 23.34 / 24.01 | 19.38 | 25.00 |
| Walk | Task/mesh | 18.56 / 19.69 | 15.28 | 18.40 / 19.73 / 20.32 | 15.39 | 21.63 |
| Flight | Indexed | 16.10 / 17.60 | 14.19 | 16.26 / 17.61 / 18.04 | 14.29 | 18.87 |
| Flight | Task/mesh | 15.08 / 16.27 | 12.90 | 15.08 / 16.21 / 16.53 | 12.87 | 18.05 |

The repeat columns are medians of four per-run results except for the
worst frame. Only the flight with task/mesh stayed below 16.67 ms at
p99. The 8 ms target remains open. Comparing the same executable with
indexed trees at walk frames 32, 191 and 344 gave maximum RGB differences
of 10, 8 and 10 out of 255. Flight frames 75, 210 and 340 each differed
by at most 5/255. The near views include alpha edges and motion.

A separate ten-launch comparison used the December 28 executable
(f3eba4b62) and its shaders against 7f181ff33 on the same segmented
package. We verified the resolved settings, loaded terrain and canopy
triangle counts, final camera position, render extents, DLSS state and
cache path on all ten launches. This measures the combined CPU, GPU Scene,
terrain and canopy changes. The new build used task/mesh and separate
cutout coverage. The earlier build rendered its indexed trees in one
coverage pass.

| Flight build | First loop p50 / p95 | First GPU EMA | Repeat loop p50 / p95 / p99 | Repeat GPU EMA | Worst of four repeats |
| --- | --- | ---: | --- | ---: | ---: |
| December 28 | 29.15 / 30.82 | 21.93 | 28.94 / 30.29 / 30.79 | 22.10 | 42.90 |
| December 29 | 14.99 / 16.17 | 12.88 | 15.13 / 16.26 / 16.84 | 12.95 | 19.73 |

Repeat p95 fell by 46%. The new flight p99 in this series was 0.17 ms
above a 60 FPS frame budget. The two comparisons straddle that threshold.
Matched captures of the earlier build and the new task/mesh path gave
maximum per-channel differences of 5, 6 and 5 out of 255 at frames 75,
210 and 340. At frame 340, 0.008% of pixels differed by more than 4/255.

In a separate diagnostic, delaying the frame 181 weather report by
135 ms caused a 153.44 ms frame before the reporting change. With the
same injected delay at shutdown the maximum was 20.93 ms. The two
runs emitted the same eight weather and lighting records. This isolates
the cost of synchronous output under controlled delay. It does not
establish the cause of the earlier 154 ms outlier.

#### Snowy forest, 29 December 2026

A seasonal draw used to disable culling for the whole tree. Each
32-byte command now carries the length of the validated permanent
meshlet prefix in the upper 30 bits of the tier word. The task shader
tests those local indices before adding the prototype base. Permanent
meshlets use the same wind and root bounds as a bare tree. Snow and
litter can settle onto the ground, so the task shader keeps them.
A mixed winter draw without a verified prefix still keeps every meshlet.

The storm flight starts above the treetops at (302, 1392, −8422), looks
along (0.6, −0.38, 0.8), moves at 5.2 m/s and turns at 1.1 degrees/s.
The two Release builds use the same Highlands cook, RTX 5070 Ti, shared
pipeline cache, single coverage pass, live DDGI, SSR, fog and RT sun.
Output is 3840 × 2160 with a 2880 × 1620 internal image, linear upscale,
AA and DLSS off, immediate presentation. Each launch has 10 warmup
frames and 356 measured frames with pass timers. GPU summaries cover
the last 300 retired frames. Repeats show the median of four launches.

| Permanent culling in seasonal draws | First loop p50 / p95 (ms) | First GPU p50 / p95 (ms) | Repeat loop p50 / p95 / p99 (ms) | Repeat GPU p50 / p95 (ms) | Repeat four cascades (ms) |
| --- | ---: | ---: | ---: | ---: | ---: |
| Off | 19.32 / 20.23 | 16.53 / 17.20 | 19.21 / 20.11 / 20.47 | 16.49 / 17.23 | 4.35 |
| On | 18.54 / 19.52 | 15.73 / 16.39 | 18.48 / 19.31 / 19.84 | 15.74 / 16.50 | 3.73 |

With synchronization validation and diagnostics in separate runs,
frame 60 drew the same 170 visible instances. Of 2,075,798 scheduled
solid triangles, the main pass generated 1,489,102 after culling,
down from 2,075,798. Across captures at 32, 191 and 344 the largest
absolute RGB channel differences were 2, 5 and 2 out of 255.

#### Mixed meshlet layout and default selection

A follow-up used the older mixed meshlets on the same Highlands walk
and flight. For each route only `TOURMALINE_PLACEMENT_MESH` changed
between arms. Both flight arms used the split coverage pass. The walk
used a single pass. Each arm ran five times with the configuration
above, with 356 measured frames per run and pass timers enabled.

| Route | Solid path | First loop p50 / p95 (ms) | First GPU p50 / p95 (ms) | Repeat loop p50 / p95 / p99 (ms) | Repeat GPU p50 / p95 (ms) |
| --- | --- | ---: | ---: | ---: | ---: |
| Walk | Indexed | 22.07 / 23.32 | 19.17 / 19.68 | 22.17 / 23.03 / 23.54 | 19.24 / 19.80 |
| Walk | Task and mesh | 20.44 / 21.53 | 17.58 / 18.22 | 20.51 / 21.74 / 22.18 | 17.67 / 18.14 |
| Flight | Indexed | 16.21 / 17.06 | 13.43 / 14.22 | 16.12 / 17.16 / 17.57 | 13.44 / 14.27 |
| Flight | Task and mesh | 15.53 / 16.33 | 12.76 / 13.51 | 15.50 / 16.49 / 16.83 | 12.81 / 13.65 |

On this GPU task and mesh shaders won on both layouts. The current
[tree default](gpu_placement.md#task-and-mesh-shaders-for-procedural-trees)
uses them for supported solid draws. Distant cards stay indexed.
No runtime timing heuristic switches paths. Use the indexed override
when comparing devices.

#### Spatial clustering for seasonal foliage, 29 December 2026

The placement shader tests wind-expanded spheres and draws two-sided
geometry. Repairing a degenerate facing cone can regroup leaves from
different parts of a crown. Keeping the spatial clusters inside each
seasonal tier reduced the number of clusters and made them easier to
cull. The [tree import settings](gpu_placement.md#reimporting-trees-for-the-live-editor)
describe when this applies.

I compared two independently imported and cooked copies of Highlands.
Across all LODs, the 30 seasonal tree meshes retained 561,034 triangles.
Their cluster count fell from 16,959 to 13,215 and vertex references
from 958,334 to 828,799. A comparison of the decoded meshlets checked
triangle membership and winding. The other 14 meshes in that source
kept all 5,879 clusters byte for byte. The complete package shrank by
742,783 bytes. Both packages passed verification.

The table uses a single Release build with task/mesh for solid trees,
indexed cards, seed 42, RT sun, live DDGI, SSR and fog. These runs
used immediate presentation, 3840x2160 output, 2880x1620 internal,
linear scaling, AA off and the shared pipeline cache. The flight used
split coverage. Both ground routes used single-pass coverage. Five
launches per configuration ran in A B B A A B B A A B order, with
10 warmup and 356 measured frames per launch. The first column of
timings reports the first launch after warmup. The remaining columns
are medians over four repeats. GPU and cascade statistics use the
last 300 retired pass samples. All times are milliseconds.

| Route | Tree import | First p95 | Loop p50 | Loop p95 | Loop p99 | GPU p50 | GPU p95 | Cascade sum p50 |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Walk | Original | 19.699 | 18.267 | 19.442 | 20.011 | 15.456 | 16.057 | 3.877 |
| Walk | Spatial | 18.887 | 17.897 | 19.066 | 19.617 | 15.088 | 15.656 | 3.598 |
| Flight | Original | 15.885 | 14.972 | 16.014 | 16.342 | 12.292 | 13.086 | 0.826 |
| Flight | Spatial | 15.649 | 14.932 | 15.950 | 16.481 | 12.140 | 12.834 | 0.801 |
| Snow | Original | 19.169 | 18.285 | 19.311 | 19.673 | 15.673 | 16.531 | 3.737 |
| Snow | Spatial | 18.500 | 17.388 | 18.339 | 18.673 | 14.765 | 15.591 | 3.007 |

The largest benefit was in the snowy forest. On the flight the change
in loop p95 was small and p99 increased by 0.139 ms. None of these
runs reached an 8 ms loop. On frame 60 of the walk, both imports drew
6,151 camera instances covering the same 8,228,214 indexed triangles.
Solid tasks scheduled 201,717 meshlets instead of 238,206. The Main
mesh primitive query fell from 1,704,644 to 1,411,815 triangles.

Matched 4K captures at frames 32, 191 and 344 of the walk and snow
routes had maximum 8-bit RGB differences of 5 and 3 respectively.
Flight frames 75, 210 and 340 peaked at 5, 5 and 6. The largest mean
absolute channel difference across the nine pairs was 0.011 out of
255. This samples specific views and does not establish temporal parity
over the entire route.

In the separate live editor test, only Trees.geometry and its import
metadata differed between private project copies. The tree GUID stayed
fixed. A 1920x1080 window used a 1147x860 Lit viewport and both task
paths. Across six launches in A B B A A B order, first-run p95 for
299 settled Lit frames went from 10.13 to 9.86 ms. The two-repeat
median went from 10.29 to 9.88 ms, with GPU p95 down from 7.40 to
7.25 ms. Unlit with procedural detail was nearly unchanged at 5.87
and 5.86 ms. The editor and 4K game figures cover different workloads.

#### Final sun cascade receiver bounds, 29 December 2026

The last PCF tile can cover receivers past its camera split. In the
snow route the old sweep reached indefinitely along the sun direction
and could reject no casters in that cascade. The tile's outgoing depth
plane places a finite limit on the sweep. The normal-bias margin applies
before projection so a grazing ray can still reach a biased sample.

At frame 240, layer zero, the last tile went from 23,852,746 requested
and emitted solid triangles to 15,983,336 requested and 14,458,105
emitted. The latter is a 39.4% reduction in emitted primitives. The walk
still emitted 12,102,488 out of 16,361,421. These counts come from
separate Vulkan validation runs with the mesh query enabled.

Both Release executables used the same shader package, spatially
clustered trees and single-pass canopy coverage. The 356-frame snow
route used the same settings as above. Each row gives the first
measured run and then the median of four repeats in milliseconds.

| Receiver sweep | First p95 | Repeat p50 / p95 / p99 | GPU p50 / p95 | Sun raster p50 |
| --- | ---: | --- | --- | ---: |
| Open | 18.37 | 17.60 / 18.48 / 18.84 | 14.76 / 15.54 | 3.00 |
| Light tile | 18.21 | 17.23 / 18.24 / 18.76 | 14.32 / 15.28 | 2.55 |

This improvement depends on light and camera orientation. Matched
3840 × 2160 captures on the same nine frames as the preceding comparison
differed by at most 2 levels in snow, 5 on foot and 1 in flight per 8-bit
RGB channel. The light bound adds no dispatch, pipeline or readback.

#### Production defaults across three routes, 29 December 2026

This comparison uses the same spatially clustered tree package for all
45 launches. It isolates the default renderer changes between f3eba4b62
and a060873a2, then switches only `TOURMALINE_PLACEMENT_MESH=0` on
a060873a2 to isolate solid tree task/mesh. Grass stays on the vertex
path. The optional canopy depth pass is off. Each run covers the same
356 moving frames after warmup, with the shared cache, uncapped
immediate presentation, 2880 × 1620 linear upscale to 3840 × 2160,
AA off, live DDGI, ray shadows, hulls and volumetrics. No pass tracing.

| Route | Build and tree path | First loop p95 (ms) | Median loop p50 / p95 / p99 of four repeats (ms) |
| --- | --- | ---: | --- |
| Flight | Dec 28 indexed | 30.70 | 29.00 / 30.58 / 31.22 |
| Flight | Dec 29 indexed | 18.27 | 17.10 / 18.16 / 18.58 |
| Flight | Dec 29 task/mesh | 16.83 | 15.88 / 16.83 / 17.18 |
| Walk | Dec 28 indexed | 33.60 | 32.09 / 34.03 / 35.18 |
| Walk | Dec 29 indexed | 23.28 | 22.14 / 23.34 / 23.96 |
| Walk | Dec 29 task/mesh | 19.35 | 17.99 / 18.97 / 19.64 |
| Snow | Dec 28 indexed | 29.50 | 27.25 / 28.62 / 29.09 |
| Snow | Dec 29 indexed | 19.66 | 18.62 / 19.66 / 20.10 |
| Snow | Dec 29 task/mesh | 18.21 | 17.04 / 18.21 / 18.58 |

Task/mesh saves the most on foot (4.38 ms at p95). The other improvements
are visible even with indexed trees. None reaches an 8 ms loop at this
resolution. These timings include presentation. The older end-of-run
GPU display reports a moving average and cannot supply GPU percentiles.

#### Replaying the original forest package, 29 December 2026

This separate control uses the December 26 `ForestDescent-gi.pak` on all
three builds, including its original species mix. No geometry was recooked.
The package SHA-256 is
`6e05dd579ff79c3df69203b4846b4cbb067ddffabf3bd40f170a9c95b8bb20d4`.
Each executable used its matching shaders. The flight starts at
`-244,1020,-9030` facing `-0.54,-0.27,1` with `--bench-move=31`
and `--bench-turn=3`. All 15 runs ended at `-352.542,978.164,-8888.481`.

On the RTX 5070 Ti, each hidden launch used immediate presentation,
3840 × 2160 output from 2880 × 1620 with linear scaling, AA and DLSS off,
seed 42, volumetric fog, live DDGI, ray-traced sun, SSR and the shared
pipeline cache. There were no optional ray hulls. Detailed pass timing
was off. Each run measured 356 frames after ten warmup frames. Launch
order was A B C C B A A B C B C A C A B. The repeat columns are medians
of the four runs after the first launch of each build.

| Build | First loop p50 / p95 / p99 (ms) | Repeat loop p50 / p95 / p99 (ms) | Frames over 16.67 ms across all five launches |
| --- | --- | --- | ---: |
| A · Dec 26 | 26.73 / 28.20 / 28.78 | 26.78 / 28.17 / 28.88 | 1,780 |
| B · Dec 28 | 26.43 / 28.17 / 28.74 | 26.53 / 28.24 / 28.86 | 1,780 |
| C · Dec 29 | 14.88 / 16.09 / 16.45 | 14.92 / 16.28 / 16.70 | 22 |

The change from A to B was under 0.1 ms at repeat p95. C used task/mesh
for solids and indexed cards. Its repeat GPU p50 / p95 / p99 was
12.31 / 13.69 / 13.93 ms using 354 retired samples per run. These figures
combine the renderer changes since B. Use the same-build toggle above to
measure the contribution of task/mesh alone.

In a separate capture run on this package, all three builds reached the
same camera positions at frames 75, 210 and 340. Against B, the 99.9th
percentile of the largest absolute RGB channel difference per pixel
was 1, 2 and 2 out of 255 for C. The maxima were 5, 5 and 6. A versus B
had five pixels on frame 340 with a channel difference above 16, peaking
at 73. Those outliers predate the change to procedural mesh shaders.
These stills sample the flight and cannot rule out temporal artifacts.

### Required hardware checks before promotion

- Build App, EngineScene_shaders and RendergraphContractTests. Run the
  contract suite and Vulkan validation. Require zero new descriptor,
  barrier, allocation lifetime or AS validation errors across reload,
  detach, eviction, shader hot reload and all toggles.
- Capture matched views from above, the edge and below a two-storey stand.
  Include a rock, a clearing and a tile boundary in negative coordinates.
  Require no filled interior of a clearing more than one cell from occupied
  footprints. At 100% openings verify an unobstructed vertical ray reaches
  the expected low patch. Confirm an isolated solid survives every setting.
- Test a terrain-only world before loading a placement asset. Check a
  ridge, valley, world boundary and masked hole. Change a height and
  repaint a mask. Verify stale preview removal and an unchanged bake
  generation, then rebuild and check the new shape. Disable terrain
  and check that all ground hits disappear. Reload a v1 bake,
  rebuild as v2 and verify the paths through Pak and live inspection.
- Compare regular Lit with all ray consumers disabled against the base commit.
  Require identical deterministic pixels on the same device, no hull
  allocation and no extra dispatch. Test missing RT capability, an empty
  scene and an exhausted static heap. Verify switching back restores sun
  visibility and the ordinary Contact Shadows view.
- Hold the camera in a fixed cell for 300 settled frames. Require no hull
  rebuild for jitter, yaw or moving unrelated actors. Cross a boundary,
  evict a tile and return. Confirm no stale silhouettes or accumulating
  live ranges. Check captures with both half and full resolution.
- Benchmark the same exported path five times with the shared pipeline
  cache enabled. Separate first-use and repeat timings. Use 3840x2160
  output and verify 2880x1620 internal at scale 0.75. Record actual scaler,
  CPU bake and upload wait, BLAS/TLAS time, traversal time, peak heap,
  frame p50/p95/p99 and worst tile crossing. Compare hulls off, fixed
  2/4/8 m and Auto. Use a full-geometry reference for quality when
  available. The old path omits these placement casters, so beating its
  cost alone is an invalid optimization target.
- Keep this experimental until an agreed scene budget and visual tolerance
  are met. If crossing spikes dominate, partition the allocation by tile,
  retain an outer LOD ring and promote ready batches on the graphics
  timeline. If geometry dominates, consider simplifying coplanar
  regions while preserving seam vertices and material boundaries.
