# Persistent surface compression

Each patch is an opaque mesh on a separate world channel. Patches can face
any direction and share a palette of pressure masks. A contact depresses the
mesh along its local negative Y axis. Depth persists across camera cuts,
off-screen updates and clean frames. The original
[surface field proposal](https://github.com/striker-samuel/tourmaline/pull/339)
also discusses a graph compiler. This implementation uses a fixed update shader.

## Game code

Call `CreateSurfaceCompression` for each patch after attaching the world. Supply the world
index of an opaque DefaultLit material from the StandardLit shader family.
The renderer needs GPU Scene raster programs and the Forward+ prepass. Place
the base surface high enough above other geometry to accommodate the full
depression. The outside rim stays at the undeformed height.

```cpp
// bootR8 and pawR8 are decoded, single-channel linear image bytes.
auto stamps = std::make_shared<tour::StampPalette>();
auto boot = stamps->Add("boot", 32, 64, bootR8);
auto paw = stamps->Add("paw", 32, 32, pawR8);
if (!boot || !paw)
    return false;

tour::SurfaceCompressionDesc snow;
snow.origin = {-2.0, 0.1, -2.0}; // world position of the local origin
snow.width = 4.0f;
snow.maxDepth = 0.08f;
snow.texels = 256;
snow.material = snowMaterialIndex;
snow.palette = stamps;
snow.collision = true;
auto* patch = renderer.CreateSurfaceCompression(snow);
if (!patch)
    return false;

// Centre, toe direction, width and length, depth, mirror left-to-right.
return patch->StampTexture(boot, {0, .1, 0}, {0, 0, -1}, {.135f, .32f}, .04f, true);
```

Set `snow.id` to a unique nonzero channel ID for each additional patch and
`snow.rotation` to its local-to-world quaternion. The undeformed surface spans
local X and Z from zero to `width`. Place a wall by rotating local +Y toward
the camera. When stamping a wall, supply a forward vector along the wall.

### Choose the representation

The same boot ID works for either path. Choose geometry when the footprint
must affect the depth buffer, a shadow or a contact probe. Use a projector
for visual detail on an existing opaque StandardLit mesh. The game can use
both in one world. There is no automatic distance switch.

| Choice | What changes | Main cost |
| --- | --- | --- |
| `SurfaceTessellation::Indexed` (default) | Full regular grid | Rasterizing the entire patch |
| `SurfaceTessellation::AdaptiveMesh` | Same displacement, dense triangles near dents | Number of occupied blocks, plus a small mesh dispatch over the patch |
| `StampRelief::Parallax` | View-dependent relief, normal, tint and roughness | Projected area and ray steps |
| `StampRelief::Normal` | Normal, tint and roughness | Projected area and mask taps |

Set `snow.tessellation = tour::SurfaceTessellation::AdaptiveMesh` and choose
`snow.texels` **before** creating a geometry patch. A four-metre patch at
512² has 7.8 mm sample spacing. The mesh shader subdivides the base plane
before fetching vertex displacement. It preserves the authored sample
resolution. Increasing the mask resolution alone cannot add geometric detail.
Devices without enabled mesh shaders use the full indexed grid.

For visual stamps, create one world-owned projector layer. For example,
the following takes a Jolt contact from a tagged receiver and projects
the selected palette mask into a 6 cm thick box.

```cpp
auto* tracks = renderer.CreateStampDecals(stamps, 64);
if (!tracks)
    return false;

// Keep tracks for subsequent contact events.
tour::StampDecalStyle style;
style.relief = tour::StampRelief::Parallax; // or Normal
style.reach = .03f;
style.roughness = .9f;
style.tint = {.68f, .65f, .60f};
return tracks->Project(boot, hit.point, hit.normal, travelDirection,
                       {.135f, .32f}, .04f, leftFoot, style);
```

The world channel `surface.stamp_decals` holds one palette and a bounded
list of 1–256 projectors. `Reset()` clears it. Adding to a full layer
replaces its oldest entry. The existing Forward+ budget is shared with
authored decals. Authored decals take priority. The most recent stamp
entries fill remaining frame slots. With the default 16-word tile row, up
to 16 projectors use a direct list. A larger frame set uses one bit per
projector and visits the visible ones in order. The high 16 bits of the
tile count identify nonempty words. Eight words cover all 256 projectors.
Custom rows with fewer than eight words fall back to a truncated list
when the mask would exceed the row.
Projectors work in world space. Keep `reach` small to avoid projecting
onto other nearby surfaces. The target set filters the source ray query.
The projector itself covers front-facing fragments inside its box.

Parallax occlusion mapping marches 5–18 steps in the pressure mask and
interpolates the first crossing. Near grazing angles it fades the offset
while retaining material detail. Both decal modes derive a normal from
the pressure gradient. They leave the silhouette, prepass depth, motion
geometry, collision, shadow maps and ray geometry unchanged. The simplified
planar capture shader does not evaluate the main view's tiled decals.

### Palette format and cost

The first image row is the toe. A value of 0 leaves the surface alone and
255 requests full pressure. The shader and CPU collision grid bilinearly
sample the same mask. To select a rectangle from an atlas, pass a subspan
starting at its first byte and the source row pitch in bytes as the last
argument to `Add`. The palette copies the data. A caller can release the
source image immediately.

Entries are append-only. Resolve a name once with `stamps->Find("boot")` or
save the ID from `Add`. IDs belong to one palette and remain valid across
appends. Save names in assets and resolve them at load time. Empty names,
duplicates, invalid layouts and capacity failures return an invalid ID.
Each palette supports 256 masks up to 1024×1024, with a combined 4 MiB limit
including padding to four bytes per entry. Four samples fit in each GPU word.
The first textured write uploads the packed palette. Patches on the same
device share the upload. Populate the palette before play to avoid a fresh
upload after adding entries.

### Authored sets and point contacts

In the editor, select nodes, open **Inspector → Node collection**, enter a
name and choose **Copy selection as collection**. Paste the result into text
owned by the game. The editor prefers UUIDs and checks that every selection
resolves uniquely. A cook that strips names requires UUIDs. The game supplies
the text to `NodeCollections::Load`. A file can contain multiple sections.

```ini
[Feet]
uuid=00112233445566778899aabbccddeeff
name=RightFoot
[Ground]
name=LandingPad
```

Keep the sets and contact tracker alive for the lifetime of the hierarchy.
Load after creating the patches. Update after propagating node transforms
and before rendering. The particle call and error handler below belong to
the host game.

```cpp
#include <Engine/Scene/contact_events.h>

tour::NodeCollections groups(world.m_hierarchy);
std::string error;
if (!groups.Load(collectionText, error))
    throw std::runtime_error(error);
auto& feet = groups["Feet"];
tour::ContactEvents contacts(&groups["Ground"], world.channels.get());

// Each frame. Only start a new print on touchdown.
for (const auto& hit : contacts.Update(feet, .3f)) {
    if (hit.phase != tour::ContactEvent::Phase::Begin)
        continue;
    emitDust(hit.point, hit.normal);
    if (hit.surface && !hit.Stamp(*world.channels, boot, travelDirection,
                                  {.135f, .32f}, .04f, hit.source == leftFoot))
        reportRejectedFootprint();
}
```

- `feet.Add(handle)` and `feet.Remove(handle)` change membership between
  updates. A generic `NodeSet` stores a sorted 32-bit slot and generation per
  member. `Contains` and `ForEach` skip retired handles. `Prune` releases stale
  entries. Loading replaces only named sets and keeps references valid.
  Unknown or ambiguous identities reject the whole document.
- `Update` casts each locator's local -Y by default. It returns a borrowed
  span valid until the next update. Events include the world point, incoming
  unit direction, outward normal, distance, source, hit node or patch ID and
  phase. `Move` defaults to 2.5 cm from the last reported point. Removal or
  separation emits `End`. A changed target ends the old contact first.
- `contacts.Probe(origin, direction, reach)` returns one optional closest
  hit without tracking a locator. Jolt tests only the target set's authored
  boxes, spheres and capsules plus patches with `collision` enabled. Pass
  `nullptr` for either unused input. The cost scales with tagged locators
  times tagged targets and world channels. Patch tests walk only the cells
  crossed by the clipped ray. Keep target sets local for large worlds.
- A patch hit can use `hit.Stamp(*world.channels, radius, depth)` for a
  radial dent or the palette overload shown above. An ended contact or a
  replacement patch with the same ID rejects the stamp. For a separate
  scene collider, send the hit point directly to the intended patch with
  `StampAt` or `StampTexture`.
- Collision is an opt-in CPU grid for these queries. Accepted stamps update
  the affected cells immediately. This leaves rigid-body simulation, terrain
  heightfields and the navmesh unchanged.

### Queue and lifetime

The world owns the pointer until channel removal or world destruction.
Creation returns null for an invalid descriptor, an unsupported material or
a duplicate channel. GPU resources are allocated on first use. Check the
renderer log for allocation or shader failures. The registry name is
`surface.compression` for the default ID. Its sample count follows the world's resolution profile
unless `resolution` selects Full, Half or Quarter. Each sample represents the
centre of a cell. The resolved side must be at least two samples, the requested
side at most 1024. The renderer rejects origins too large to represent the
half-cell rim or full depression in float coordinates.

Serialize calls on the frame thread before rendering. A texture mask or
radial `StampAt` uses one contact. `StampFootprintAt` places up to 16 radial
contacts atomically to make a procedural sole. The horizontal helpers
`Stamp` and `StampFootprint` accept XZ positions in metres. A full queue rejects
new work and increments `Rejected()`. The queue holds 64 contacts. Disjoint and
zero-depth contacts succeed without consuming capacity. `Reset()` discards queued
contacts and starts a fresh epoch. Contacts after reset apply over zero.

## Loose material and rolling support

Set `SurfaceCompressionDesc::maxRise` in metres to opt into deposits.
Pass a negative depth to `StampTexture` to raise a clump along local +Y.
The highest deposit wins until a positive cut reaches that sample. Cuts
then take priority over deposits regardless of order. Zero pressure is
neutral. A reset clears both. This also applies to the CPU collision grid
and to mesh subdivision, motion and ray geometry. Radial contacts still
require nonnegative depth. This models a groove and displaced shoulders
without simulating mass conservation.

`tour::SurfaceBumps` in `Engine/Scene/surface_bumps.h` stores a one-byte
height range in centimetres. Its `At(localXZ)` returns height in metres and
the two local slope components. Supply patch-local coordinates relative to
the same origin for visual seeding and rolling support. A zero value skips
the noise evaluation. The 1.15 m lattice is rotated relative to the run.
This is a CPU sampler for opted-in consumers. It adds no physics body data,
GPU resources, per-mesh work or changes to serialized physics rows.

The Snow Island sample uses `snowBumpsCm` in the local zone JSON. Use 0
for a smooth run and 18 for the default. The sample accepts integers up to
22 to keep all three balls within the graded run. Solid spheres roll on
the firm layer at 120 Hz, can leave the surface at a crest, and slow in
deeper powder. The compression field represents the soft cover above that
layer. Clumps come from eight R8 masks with deterministic placement every
32 cm. Ball motion uses a dedicated slope model. Jolt ray queries can
sample the displaced cover independently.

### Play the local terrain variant

Build `App`, `Import`, `Cook` and `Pak` with Ninja Release. The generator
needs NumPy, Pillow, a local 40 km Cinder Sound terrain directory and
a BistroShell model directory. It copies the terrain and
grades a 32% slope near the caldera. All generated assets stay under
the specified output. Set the two source paths before running.

```powershell
python tools/snow_island.py --terrain $terrain --shell $shell --out out/perf/SnowIsland
python tools/snow_island.py --out out/perf/SnowIsland --play
```

Edit the [version 2 ecotope map](cinematic_camera.md#map-lighting-and-ecotopes)
at `out/perf/SnowIsland/zones.json` and relaunch to change bump height.
Rebuilding regenerates this file. `TOURMALINE_SNOW_ISLAND=1` selects the
demo and enables terrain. Snow fades in around 1,650 m and sheds from
steep slopes. Only the 64 m landing has a live 512² deformation grid. The
three balls reset and the tracks clear after nine seconds.

On the RTX 5070 Ti, three 600-frame Release runs per setting at 2880×1620
scaled to 3840×2160 with bilinear tonemapping gave the following medians.
The camera was fixed at (-874, 3270, -106) facing (-0.06, -0.45, -0.89),
with AA and DDGI disabled. Both runs included clumps and a full loop reset.

| Bump height | CPU ms | GPU ms | Mean frame ms | Loop p95 ms |
| --- | ---: | ---: | ---: | ---: |
| 0 cm | 0.907 | 5.579 | 6.117 | 6.875 |
| 18 cm | 0.931 | 5.663 | 6.125 | 6.860 |

The frame-time difference was inside run-to-run variation. A separate GPU
trace measured median costs of 0.006 ms for the active compression writer,
0.067 ms for compression depth and 0.040 ms for compression motion.
App captures at frames 231 and 771 differed by at most one 8-bit RGB level.

## Rendering and lifetime

- The graphics queue runs `SurfaceCompress` on initialization, reset and contact
  frames. For positive cuts a texel takes the maximum of its previous depth and each contact's
  depth times the mask pressure or `saturate(1 - distance² / radius²)` for a
  radial contact. Depth is clamped at enqueue.
  Repeated steps cannot dig past the maximum. No stamp history is replayed.
- Two persistent R32F storage buffers hold the current and previous grid. A
  submitted update retires only its frozen queue prefix. The CPU submission
  receipt tracks successful queue submission. Render graph buffer dependencies
  order the GPU reads and writes. Views recording the same framebuffer share
  the update and maintain independent visibility and history. After losing
  the last renderer, only a collision-enabled patch can restore its depth
  from the CPU grid. Removing the channel or restarting loses the marks.
- A 256² patch uses 512 KiB for the two depth grids, 8 KiB for their block
  occupancy and 3 KiB of contacts and mask metadata per used flight. The
  optional CPU collision grid adds 256 KiB. Indexed raster adds 1,585,176
  bytes of indices for 132,098 triangles.
- In adaptive mode each mesh workgroup covers up to 8×8 cells. Occupied
  blocks, their one-block normal halo and partial boundary blocks use the
  exact indexed triangulation. Flat blocks emit two triangles or a centre
  fan that subdivides only the edges touching dense neighbours. The
  occupancy words are written alongside the depth grid. All raster passes
  use the same subdivision. Motion can rely on current occupancy because
  occupied samples stay occupied until a reset invalidates history. The adaptive path
  saves the raster index allocation. It retains full-resolution history
  and, when enabled, collision and ray geometry.
- With a live ray-query scene, shadow-casting patches reserve position and
  index ranges in the geometry heap. The writer also updates vertex heights.
  Each changed patch refits its BLAS and the shared TLAS on the graphics
  queue. Static geometry retains its existing acceleration structures.
  Ray hits use the material factors without a separate textured shading
  vertex stream. Allow for heap, acceleration structure and scratch memory.
- Prepass, G-buffer, opaque shading, planar capture, raster shadows and motion
  use the same displaced vertices. The caster revision invalidates cached
  directional depth. Local and EVSM shadow passes disable preservation on
  changes. An accepted write can trigger a refresh even when the maximum
  leaves the stored depths unchanged.
- Motion projects previous geometry on continuous updates. First visibility,
  missed versions, cuts and resets suppress invalid velocities. A clean patch
  can use camera reconstruction. Culling uses bounds expanded by maximum depth and rise
  and never suppresses the writer.

## Reproduce the checks

Build the Ninja Release `Benchmark`, `ContactEventsTests` and `WorldChannelsTests` targets. The
following camera uses the Sponza_10 cook. Set `$project` to its absolute
`.tapp` path and run from the Release build directory in a fresh shell.

```powershell
$env:TOURMALINE_CAM_POS = "7,1.53,-3.15"
$env:TOURMALINE_CAM_FWD = "-0.815,-0.58,0"
$env:TOURMALINE_AUTO_EXPOSURE = "0"
$env:TOURMALINE_AA = "off"
$env:TOURMALINE_DDGI = "1"
$env:TOURMALINE_RNG_SEED = "42"
$env:TOURMALINE_BENCH_OUTPUT = "3840x2160"
$env:TOURMALINE_RENDER_SCALE = "0.75"
$env:TOURMALINE_FOOTPRINTS = "walk"
.\Benchmark.exe --project $project --bench 180 --disable_control --present immediate
```

Run matched cases with `0` (disabled), `flat` (geometry only) and `walk` (eight
alternating prints on frames 2 through 58). The fixture chooses an existing
opaque material and anchors a four-metre patch once relative to the starting
camera. It writes no scene data. Use `--bench-passes` separately to inspect
the writer, depth, motion and shadow costs. Add `--bench_turn=180` to cross the
visibility boundary. The first ten frames are warmup.

Use `palette` and `mesh` for eight alternating prints with a 32×64 tread on
the same 512² patch. The log reports `tessellation=adaptive-mesh` when the
mesh shader runs. Use `TOURMALINE_MESH=0` to exercise the indexed fallback.
Use `pom` and `normal` for the same tread projected onto a flat 2² receiver
with the same material. The small patch exists only to match the demo's
base surface. Game projections require no patch. Use `views` with
`TOURMALINE_CAM_FWD=-0.93,-0.37,0` for a 256² floor
and 96² vertical wall sharing the boot and impact masks. Three Jolt probes
dent the wall on frame 18. The two view states should record two writers
on that frame and one per subsequent footfall. Use `mirror` to inspect the
raw planar capture. These modes use the same graphics submission.

Use `audit` or `mesh-audit` for correctness only. The test raises the patch by 20 cm to clear
the floor and blocks for GPU readback of frames 13–24.
Expect zero mismatched texels, a centre peak of 0.12475586 m after frame 14,
no change on the weaker contact at frame 18, zero after reset at frame 22
and a rotated and mirrored boot at frame 23. `CompressionAudit` checks the
full collision grid against the GPU and `CompressionRay` compares a ray hit
at one grid vertex with the raster depth when ray queries are active.
The diagnostic prints cascade reuse alongside the results. A static camera and
`TOURMALINE_MOTION_DUMP` can isolate velocity on the contact and reset frames.

## Moving Sponza_10 overlap checks

Use the camera and settings above with `mesh`, `palette` (indexed), `pom`
or `normal`. Set `TOURMALINE_FOOTPRINT_STRESS=256` for a deterministic
prefill, `TOURMALINE_FOOTPRINT_RATE=4` for four additional marks per measured
frame and `TOURMALINE_FOOTPRINT_SCALE=1` for standard boot size. The limits
are 512 initial marks, 64 per frame and scale 0.25–4. The geometry
diagnostic reads back once during warmup to count occupied samples and
reconstruct the mesh shader's dense blocks and triangle count.

```powershell
.\Benchmark.exe --project $project --bench 180 --bench_move=0.28 --bench_turn=9 --disable_control --present immediate
```

These are medians of three Release runs on an RTX 5070 Ti at 2880×1620
internal, 3840×2160 output with bilinear tonemap scaling. The flight
ended at (6.340, 1.061, -3.343). The moving writer submitted 976 contacts.
Geometry keeps the accumulated relief. Projectors keep the newest 256.

| Rolling workload | Mean GPU ms | Mean frame ms | Loop p95 ms |
| --- | ---: | ---: | ---: |
| Indexed | 7.192 | 8.023 | 8.761 |
| Adaptive mesh | 6.990 | 7.859 | 8.721 |
| Forward+ parallax | 5.743 | 6.294 | 7.211 |
| Forward+ normal | 5.686 | 6.260 | 7.170 |

With the same camera movement and **zero** new marks after prefill,
increasing coverage narrowed the geometry gap. The first three rows
are individual sweeps. The 512-mark rows are three-run medians.

| Prefill | Scale | Dense blocks | Adaptive triangles | Adaptive frame ms | Indexed frame ms |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 16 | 1 | 16.1% | 83,446 | 6.166 | 7.060 |
| 128 | 1 | 54.3% | 290,150 | 6.972 | 7.292 |
| 256 | 1 | 70.5% | 376,092 | 7.249 | 7.762 |
| 512 | 1 | 87.5% | 464,548 | 7.620 | 7.754 |
| 512 | 1.65 | 95.9% | 506,380 | 7.611 | 7.762 |
| 512 | 4 | 99.9% | 525,898 | 7.153 | 7.221 |

At 99.9% coverage the indexed grid emitted 526,338 triangles. Its p95
was 7.883 ms versus 7.950 ms adaptive. There was no repeatable mean-time
crossover. Compare modes within each row because widening the prints
also changes shading. The mesh selection remains explicit.

For 256 stationary marks the 45-frame mesh and indexed sequences showed
no cracks along subdivision boundaries. Large pixel differences were
confined to isolated scene intersections at the walls and curtain.
At 4× stamp size the old projected path visibly clipped at tile boundaries.
The mask fixed those cutouts while the standard-size capture was unchanged.
The dense POM trace measured 0.784 ms for Forward+ culling and 4.300 ms for
Main, compared with 0.722 and 2.613 ms at standard size. These trace
medians include the other work in both passes. Rolling a full projector
ring still replaces old marks, which can be visible.

## Sponza_10 geometry and decal comparison

The static aisle camera ran on an RTX 5070 Ti at 2880×1620 internal
resolution, scaled to 3840×2160 with bilinear tonemapping. Live DDGI and
PCF were enabled, AA was off and presentation was immediate. The numbers
are medians of three 180-frame Release runs per mode after a priming run.
The percentiles are medians of per-run loop percentiles.

| Same eight boot prints | CPU ms | GPU ms | Mean frame ms | p95 ms | p99 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Indexed 512² | 0.465 | 6.511 | 6.968 | 7.660 | 7.879 |
| Adaptive mesh 512² | 0.418 | 5.403 | 5.827 | 6.674 | 6.949 |
| Forward+ parallax | 0.469 | 4.871 | 5.280 | 5.936 | 6.198 |
| Forward+ normal | 0.482 | 4.918 | 5.323 | 6.045 | 6.311 |

Adaptive tessellation saved 1.14 ms per frame on this sparsely marked
patch. The largest absolute difference between the two 4K geometry
captures was one 8-bit value per RGB channel. Both geometry cases built
the same full-resolution ray mesh. At higher stamp coverage the number
of dense groups increases, reducing the potential saving.

On the third footfall, both geometry modes peaked at 28.31 internal
pixels of motion. The maximum difference between their motion vectors
was under 0.005 pixels. The static-camera parallax case reported zero.
With the ten warmup frames, use `--bench 9` to read back that step from
the preceding submission. Keep these blocking dumps out of performance
runs. Both the adaptive and forced indexed audit runs passed all 12
collision and ray comparisons. The Vulkan validation runs reported no
errors and the same ten unconsumed output warnings.

The two projector runs use a flat receiver and measure whole frame time.
Removing the fixture completely exposes different floor geometry and
material shading. Subtracting that baseline would misstate the cost of a
decal. The small gap between the two projector modes is within the spread
of the normal-mode runs. Larger screen coverage or overlapping projectors
can make the extra parallax samples more expensive.

## Sponza_10 palette and ray geometry checks at c908c4d7

The static aisle camera above used an RTX 5070 Ti, live DDGI, PCF,
immediate present, AA off and bilinear tonemap scaling from 2880×1620 to
3840×2160. Values are medians of three 180-frame Release runs after a
priming run. The percentile columns are medians of per-run loop percentiles.

| Case | CPU ms | GPU ms | Mean frame ms | p95 ms | p99 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Disabled | 0.424 | 5.040 | 5.459 | 6.174 | 6.389 |
| Procedural sole, 256² | 0.439 | 5.800 | 6.247 | 6.982 | 7.208 |
| Palette boot, 512² | 0.469 | 6.462 | 6.936 | 7.590 | 8.069 |

The larger patch grid has four times as many samples. These timings include
the cost of drawing the grid and updating ray geometry. A separate GPU trace
measured a median of 0.156 ms for the 512² writer including refits on the
six footfalls after warmup. Clean frames skipped the writer.

The 12 readbacks matched all 65,536 collision samples per frame with DDGI
on and off. With DDGI on, the frame 23 ray hit measured 0.07775807 m against
0.07775793 m of raster displacement. Vulkan synchronization validation
reported no errors and ten unconsumed shader output warnings per run.
The floor and vertical wall shared one write per changed patch across the
main and reflected views. Both showed the same three wall impacts. Separate
editor windows and local-light shadow images remain unverified. Small bright
slivers in the surrounding reflection also appeared on an unstamped floor
without the wall, even with the reflection draw limit raised to 4096.

## Initial Sponza_10 measurements at 3a6d68eb

The Release benchmark used an RTX 5070 Ti (driver 617.42), GPU Scene task/mesh
for the scene, indexed draws for the patch, live DDGI, PCF, immediate present
and bilinear tonemap scaling from 2880×1620 to 3840×2160. The camera above
looks down at a patch covering most of the image. Each row gives the median
of three 180-frame runs after a priming run. The p95 and p99 columns are
medians of per-run loop percentiles. CPU excludes waiting.

| Case | CPU ms | GPU ms | Mean frame ms | p95 ms | p99 ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Disabled | 0.481 | 5.107 | 5.429 | 6.077 | 6.336 |
| Flat | 0.459 | 5.711 | 6.134 | 6.853 | 7.114 |
| Walk | 0.448 | 5.704 | 6.148 | 6.825 | 7.084 |

Most of the cost is present with the flat surface. The 0.014 ms difference
between flat and walk is smaller than the run-to-run spread. In a separate
pass trace, the six measured footfalls had median GPU durations of 0.0033 ms
for the writer, 0.0733 ms for depth and 0.0378 ms for the motion override.
Cascade build and four raster passes took 0.0545 and 0.0807 ms respectively.
The static view reused all four tiles between updates. The full Main pass
includes the patch. The narrower scene draw timer excludes it.

The 4K audit matched all 65,536 texels on each of 12 readbacks. Motion
peaked at 59.14 internal pixels on the first contact and zero on the
following clean frame and reset. The weaker overlap stayed below 0.004
pixels. A separate 420-frame turning run recorded three off-screen updates.
Vulkan synchronization validation reported no errors in the PCF and EVSM
checks. Both the disabled and enabled runs reported the same ten warnings
about unconsumed shader outputs. These initial measurements covered one
viewport before the palette, collision and ray geometry work.
