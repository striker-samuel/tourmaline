# Interactive DDGI page baking

## Publish multiple worlds from one recipe

Run `Cook.exe x_recipe` in the project directory with an extensionless recipe
or `x_recipe.tourrecipe`. An explicit path such as `Cook.exe recipes/game.tourrecipe`
also works. Cook finds the enclosing `project.tourproj`, runs the project build
stages and prints the published files. The default destination is the project's
`build/` directory. Keep Pak and GiBaker beside Cook.

```text
recipe 1
entry content/scenes/Castle.tour
bake gi off
bake cubemaps off

[pak game]
output game.pak
world Forest content/scenes/Forest.tour
ddgi-pages bakes/forest
world Castle content/scenes/Castle.tour
ddgi-pages bakes/castle
```

Each `world` names a separate flat tour. Give each world a unique name and
use project-relative paths. The optional `ddgi-pages` directory belongs to
the preceding world. For a first build, omit both directory lines. Bake each
world from that pak using `--scene Forest` or `--scene Castle` with its own
empty output directory. Add the directory lines and rerun Cook to embed
the completed GPU bakes. Changing a world name requires rebaking it.

The example publishes a content-addressed `game-<digest>.pak` and
`x_recipe.tapp`. The appmanifest launches Castle. The pak's `#ids` table
maps both tour IDs to their cooked names. The build receipt records each
world and its bake directory. The runtime keys environment tiles, shape
placements and DDGI manifests by the scene world ID. The first resident
world supplies the renderer's baked field. Siblings never stream automatically.

For direct assembly after cooking the source assets, use
`Pak.exe . --world Forest Forest.tour --world-ddgi bakes/forest --world Castle Castle.tour --world-ddgi bakes/castle --out-pak game.pak`.
The first tour supplies package export defaults. Partitioned families,
shared map or terrain inputs and the single-level export require separate
paks. Existing `scene` recipes and `--tour` keep their original behavior.

## Baked page cascades

Set `TOURMALINE_DDGI_PAGE_CASCADES=2` during fixed or solar auto-baking.
The default is 1. Both grids have 8 probes per axis. The 2 m grid covers
14 m per page, and the 4 m grid covers 28 m. Coarse files have a `c1_`
prefix. The header spacing determines the level, so old files remain valid.
Both levels share the 512-page budget. Auto-baking reserves coarse coverage
first. Playback selects only fine pages by default. With coarse coverage
enabled it samples the first valid page in fine-to-coarse order.
For a smaller high-detail region, register separate bounds with
`SetupBakePages(low, high, cascade)` using level 1 for broad coverage and
level 0 for detail.

## Runtime

The default GI source is **DDGI** (`TOURMALINE_AMBIENT=ddgi`). On ray-query
devices, one fine camera-following grid provides mesh lighting by default.
The edge of the live field fades to sky IBL. Missing or invalid live samples also use sky.
This mode excludes lightmaps, regular grids, convex SG volumes, terrain
SH9, diffuse SSGI, screen-space probes and baked DDGI pages from normal
live shading. Reflection cubemaps remain independent. Loaded bakes
stay available for inspection and source changes.

Select **Live + baked DDGI** (`TOURMALINE_AMBIENT=ddgihybrid`) to blend
the live fine grid into fine baked pages. **Quality → GI / AO → Fine DDGI
only** controls both sides of the transition. Clearing it or setting
`TOURMALINE_DDGI_FINE_ONLY=0` allows coarse live grids and baked levels
where supported. The setting does not affect the offline bake plan.

Select **Automatic GI** (`TOURMALINE_AMBIENT=all`) for mixed lighting.
It adds one camera-following DDGI grid in scenes with diffuse
captures or matching DDGI pages. Terrain worlds use 24 × 9 × 24 probes and other
worlds use 16 × 8 × 16. The default spacing is 1.5 m. The fade follows the grid bounds. Opaque and masked default-lit meshes use live irradiance
where valid, then matching pages wherever live lighting fades or has
no history. Missing coverage keeps the existing lightmap, volume or sky.
Only distant heightfield draws sample SH9.

| `TOURMALINE_DDGI` | Behavior |
| --- | --- |
| Unset | Use the selected source. New sessions default to standalone DDGI. |
| `0` | From the default, select Automatic GI with its near DDGI layer disabled. |
| `1` | Select standalone DDGI using the selected grid policy. |
| `baked` | Skip DDGI tracing and use matching pages throughout their coverage. |

For comparisons, set one source selector. An explicit `TOURMALINE_AMBIENT`
overrides the mode selected by `TOURMALINE_DDGI`. The legacy
`TOURMALINE_GI=1` selects Automatic GI and `TOURMALINE_GI=0` demotes
DDGI to sky IBL. Leave both unset for the default.

Tracing and baking require hardware ray queries and a ready TLAS.
A device without ray queries can sample matching baked pages and keeps
the underlying ambient wherever no page applies. The baked-only pin
does not disable ray queries for unrelated passes.

The strength slider blends the underlying diffuse ambient with the
selected DDGI field. Zero preserves the original ambient on both device
paths. Raw irradiance and cascade debug views show coverage independently
of strength, including on devices that can only sample published pages.

## Bounce lighting and comparisons

Live and baked DDGI use the same path tracer. The first ray supplies
directional visibility and probe classification. At a front face the
tracer adds emission and shadow-tested sun. It then samples a cosine
hemisphere direction and carries the diffuse reflectance to the next hit.
Misses see the sky. Each segment has a 60 m limit and may cross grid
and page boundaries. The previous probe grid supplies relocation history
for incremental updates only.

- `TOURMALINE_DDGI_BOUNCES` sets the number of secondary segments from
  0 through 6, default 3. Zero keeps primary sky, emission and direct sun
  at the first hit. `TOURMALINE_DDGI_INDIRECT` scales the secondary
  contribution once from 0 to 1, default 1. Both affect the fingerprint.
  Rebake earlier transport versions, including solar sets.
- **Quality → GI / AO → DDGI sky fallback** controls analytic diffuse sky
  light where live or baked probes have incomplete coverage. It defaults
  to on. Set `TOURMALINE_DDGI_SKY_FALLBACK=off` to inspect gaps during
  streaming. This leaves sky radiance on traced misses, the visible sky,
  reflections and baked data unchanged. No rebake is needed.
- `TOURMALINE_DDGI_SHADOW_LIFT` or the **DDGI shadow lift** slider adjusts
  the final diffuse response from 0 to 1. Zero preserves linear lighting.
  The default is 0.65. Below 10% of open-sky irradiance the control blends
  toward a square-root response, capped at 16× gain. It preserves black,
  direct lighting and the stored irradiance. No rebake is needed.
- For a comparison pin exposure, clock, camera and seed. Use
  `TOURMALINE_DDGI=baked` on the staged pak and `TOURMALINE_DDGI=1` on
  the original package without pages. Use `TOURMALINE_DEBUGVIEW=ddgi`
  for irradiance before shadow lift. With coarse coverage enabled,
  the second grid can span an entire archway,
  so check `ddgi_cascades` before interpreting a brighter patch as a bounce.

## Editor and scheduling

Open **View > GI probe viz > DDGI pages** or the DDGI section of the
Bake panel. Keep a Lit viewport active. Click terrain to place the camera
pivot, or place reflection pins in rooms. Choose the pivot plane, a
terrain patch, or one cell per pin. The terrain option samples the ground
at each cell centre plus 1.6 m. A radius of one covers a 3 × 3 patch.
Use the 2 m grid around doorways and the 4 m grid around a site. The 16 m
district grid and 192 m island grid use the same page layout. Interactive
terrain patches use one height per cell, which can miss steep slopes. For
complete coverage, plan the full terrain height range with the
[offline planner](world_probes.md).

The offline ground bake concentrates up to one eighth of each axis's sample
budget around authored reflection pins. The ray mesh keeps its original
topology and allocation size. Moving a pin can change the spacing elsewhere.
Rebuild the ground before baking lighting. DDGI checks the packed ground
page CRC at load, so a change to that mesh requires fresh lighting pages.

### Building height and terrain relief

Use **DDGI volumes** for buildings, caves and elevated walkways. Place the pivot
at the base, then click **Add DDGI volume at pivot**. The initial spatial box
is 10 × 14 × 10 m under an identity scene root. Adjust its centre and full
extents in the transform inspector. Scaling about the centre moves both
faces, so raise the centre by half the added height to keep the base fixed.
The editor draws the existing spatial volume gizmo. Preserve the
`SpatialVolume_DDGI_` prefix when naming the building. This is the opt-in
marker on an ordinary transform. Removing it excludes the box on the next
plan. Existing convex GI volumes and reflection pins have independent roles.

Each box contributes every page with positive overlap against its world
axis-aligned bounds. A rotated building can include extra corner pages.
For example, X and Z from 1 to 11 m and Y from −14 to 28 m request fine
Y keys −1, 0 and 1. The top plane already contains probes at 28 m.
The same box requests two broad pages. Overlapping boxes share keys.

**Terrain relief + all DDGI volumes** adds the local terrain patch to those
boxes. Radius limits only the patch. Each column samples the 8 × 8 probe
footprint and covers the lowest sampled ground through 1.6 m above the
highest sample. A steep slope can need several layers. Narrow features
between samples and overhangs may still need boxes. Check the preview
before starting. The renderer rejects the whole batch on a budget failure.
Moving or removing a box changes future requests. Previously registered
pages remain in the session, so use a fresh session to validate a smaller set.

Both options plan whole pages. They do not measure error against sky or
discard individual probes. A sky comparison alone can miss an elevated
interior above a clear gap. Any future automatic pruning should preserve
authored cells and compare all relevant lighting keys against a dense
reference. The headless scene-bounds fallback remains independent.

### Registration and budget

**Bake area** adds new pages and updates dirty work. **Pause bake** finishes
a pending readback. **Update pending** resumes without registering the
current camera patch. **Refresh all** deliberately restarts the registered
pages. Changing the iteration count restarts previous work on acceptance.

The interactive renderer first checks up to 32,768 instance bounds per
frame. It reads at most 1 MiB of retained geometry and texture data per
frame for the local fingerprint. Instances share one geometry digest.
The renderer keeps the preview clock during preparation. The sun sweep
begins after those inputs are ready.

The GPU cap covers existing and proposed immutable page pools, including
unused slots in allocation chunks. It excludes the working volume, CPU
snapshots and other viewport memory. A batch that would exceed the cap
or the 512-key limit is refused in full. One solar page stores ten
irradiance grids and one shared distance grid (6.08 MiB). A 3 × 3 solar
patch fits a fresh 64 MiB budget. Use one sun schedule per session.

The preview groups pages by the weather at their centres. The baker
samples the ecotope blend at all 64 XZ probe columns, respecting the
world's active profile and any forced override. Adjacent pages use the
same climate at their shared probes. Changes to the local daylight sky
multiplier or storm strength require a refresh. Solar pages support scrubbing the clock
without baking again. A fixed-light bake needs a stopped clock. The
renderer traces one full iteration each frame, with 64 rays per probe
and one shared working volume. Its readback still blocks at each key.

- `EditorApp::InvalidateBakeForEdit` approximates transform edits with a
  buffered world-space sphere. The edit region and page fingerprint use
  the same reach for the primary ray, diffuse continuations and final sun
  ray, plus one cell for relocation and offsets. Three continuations at
  60 m with a 200 m sun reach and 2 m spacing give 442 m. Pages with newly included meshes
  require rebaking. Placing or configuring a reflection pin leaves diffuse
  pages alone. Unknown bounds invalidate the queue. Exact old
  and new bounds for long moves remain open.
- After the last iteration, `DownloadDataFromBuffers` blocks until the copy
  completes. An intervening edit discards that result. Recording, download
  or allocation failures leave work pending. Progress counts published
  pages, independent of optional disk output.
- Loaded and registered pages share a limit of 512 unique keys. The automatic
  full-scene path warns about partial coverage. Pool growth appends buffer pairs, keeping
  earlier addresses valid. Both slots of a page descriptor point to its
  published data, separate from the working volume.

## Persistence and compatibility

**Export pages** creates a fresh project folder under `bakes/`.
The button becomes available when all registered pages are complete.
The exporter checks the stored page headers against the live fingerprints,
then publishes the manifest last. Add the reported project-relative
folder as a `ddgi-pages` line immediately after the matching world in
the recipe. Use the source tour filename without the extension as the
world name. The editor leaves the recipe untouched. Runtime validation
still requires matching cooked geometry, materials, lighting and weather.
A successful editor export alone does not verify that a cooked scene
matches. Check for rejected fingerprints on a cold launch.

`WriteBakedPage` injects the page and manifest into the world. Setting
`SetBakeOutputDir` or `TOURMALINE_DDGI_BAKE` also requests disk output
as `<x>_<y>_<z>.ddgipage` and `ddgimanifest`. The loader reads
`gi/<scene>.ddgimanifest` and its listed paths from world bake payloads.
On a ray-query device the fixed bake requests its own tracing work, even
with a pages-only display preset. You can leave `TOURMALINE_DDGI` unset.
An explicit baked-only device pin conflicts with baking and fails at startup.
A page can be visible in memory before it reaches disk. The writer
replaces a closed page first, then its manifest. A failed manifest
replacement restores the previous page. The editor reports `save_failed`
and keeps work pending. The automated baker exits with an error. When
no output folder is set, a successful in-memory bake needs no disk writes.

Keep the scene name identical across the original and the repacked
package. The name participates in the regional fingerprint. Use different
directories for the two packages, as in the example below. Keep the
shared pipeline cache enabled during capture and validation.

To package a fixed-light bake, run the GPU baker on the original cooked
pak. Use a fresh directory, a fixed clock and enough frames to converge
all pages. For a 16-page Sponza scene at 16 iterations, 600 frames suffice.
The readback blocks during baking. Measure frame time in a separate run.

```powershell
$env:TOURMALINE_TIME_OF_DAY = "10"
$env:TOURMALINE_DDGI = "1"
$env:TOURMALINE_DDGI_BAKE = "bake-10"
$env:TOURMALINE_BENCH_OUTPUT = "3840x2160"
$env:TOURMALINE_RENDER_SCALE = "0.75"
.\Benchmark.exe --pak original/Reflections.pak --disable_control --bench 600
Remove-Item Env:TOURMALINE_DDGI_BAKE
.\Pak.exe content --tour Reflections.tour --out-pak staged/Reflections.pak --ddgi-pages bake-10 --verify on
$env:TOURMALINE_DDGI = "baked"
.\Benchmark.exe --pak staged/Reflections.pak --disable_control --bench 600
```

Run these commands from the build directory with the original content
and tour paths adjusted as needed. Leave `TOURMALINE_DAY_SECONDS` unset.
For legacy single-scene bakes, keep the same pak stem because the host uses it as the scene ID.
`--ddgi-pages` accepts the GPU baker's flat manifest and embeds only the
listed files. Assembly checks page names, header and payload sizes,
grid layout and consistent lighting. The runtime compares the fingerprints
with the loaded world. Verify the loaded page count in the `[DDGI]` log.
`TOURMALINE_DEBUGVIEW=ddgi_cascades` shows live fine coverage in green,
coarse in blue and baked coverage in red. By default only fine live and
fine baked grids contribute. Set `TOURMALINE_DDGI_FINE_ONLY=0` to inspect
the full hierarchy. Magenta means no DDGI
contribution. The lit view still uses the underlying ambient there.

Fixed pages (DDGP v1) describe a single sun position. Loading skips
them during playback and rejects a different sun. A clock change after
loading also gates sampling. Use a solar set for an animated clock.

## Solar DDGI

Use `TOURMALINE_DDGI_BAKE_SOLAR` with a **fresh output directory** on a
ray-query device. The baker drives the lighting itself. Keep geometry,
lights and materials static. Leave the fixed bake and baked-only overrides
unset. Each key needs one frame per iteration and one for readback.
For 16 pages at 16 iterations, budget at least 16 × 10 × 17 = 2,720 frames
plus startup. Check the final `[DDGI] solar bake complete` page count
before packaging. An interrupted bake can leave a partial manifest.

```powershell
$env:TOURMALINE_BENCH_OUTPUT = "3840x2160"
$env:TOURMALINE_RENDER_SCALE = "0.75"
$env:TOURMALINE_DDGI_BAKE_SOLAR = "bake-solar"
.\Benchmark.exe --pak original/Reflections.pak --disable_control --bench 2790 --present immediate
Remove-Item Env:TOURMALINE_DDGI_BAKE_SOLAR
.\Pak.exe content --tour Reflections.tour --out-pak staged/Reflections.pak --ddgi-pages bake-solar --verify on
$env:TOURMALINE_TIME_OF_DAY = "5"
$env:TOURMALINE_DAY_SECONDS = "10"
.\Benchmark.exe --pak staged/Reflections.pak --disable_control --bench 600
```

Solar pages (DDGP v2) contain ten irradiance grids in the same order as
[solar cubemaps](time_of_day.md). The first preserves the authored light.
Nine more capture the rising and setting sun, sharing twilight, horizon
and noon. The baker restarts the same ray sequence for each key. It checks
distance moments, relocation and validity against the first key before
publishing a page. A manifest cannot mix fixed and solar pages.

Each resident page includes all its keys. The shader interpolates
linear irradiance using the cubemap pair and weight during one visibility
lookup. Physical time can cross the meridian far below the shared 75°
sample. At 12° elevation, for example, rising key 4 would switch directly
to setting key 8. Inside 10° of the meridian plane the shader also samples
the opposite pair at the same elevation. The extra contribution reaches
50% at the crossing and fades smoothly to zero at the band edge. Using the
sun's east component handles both north wrap and southern transit.
This costs up to two extra irradiance reads per directional tap within
the band. All four keys use the same distance and relocation data.
The artistic clock retains its original curve. Disabling the clock or
`blendProbes` selects the authored key. A deliberate large jump in the
clock immediately evaluates its destination. No frame history is used.
One shared distance grid keeps a page at 6.078125 MiB, or 97.25 MiB
for 16 pages, excluding descriptors and live tracing. Large sets stream
into a window of 32 pages. The [world field](world_probes.md) keeps a
compact directional copy of the broadest grid resident outside the window.
Changing the clock alone does no DDGI page I/O.
`TOURMALINE_HITCH_LOG` also logs changes of the active solar pair.

## Fingerprints

The 120-byte page header uses its former reserved word for the transport
configuration fingerprint. **Rebake pages with missing fingerprints.**
The loader checks the grid, nearby mesh and material data, environment,
static lights, fixed DDGI lamps, local lighting climate, ground proxy, ray
settings and algorithm revision. Iteration count is a
quality setting. Worlds that discard CPU mesh uploads contribute mesh
identity, bounds and counts instead of full vertex and index bytes.
Changing geometry while preserving that metadata can escape detection.
Texture references use asset URIs and include source bytes when retained.
If the runtime has discarded those bytes, changing pixels at the same URI
requires an explicit rebake.

## Open work

- Neighboring pages trace shared border probes independently. Check shared
  borders when changing ray sampling or relocation.
- Measure frame time during readback, convergence, page lookup cost and
  GPU memory use. See [validation](ddgi_correctness_validation.md).

The adapter remains a foundation, not a complete editor service or a new cooked
asset format. The current DDGI transport uses compact material approximations.
Do not claim CPU bake parity or a performance improvement without measurements.
