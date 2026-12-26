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
first. The renderer samples the first valid page in fine-to-coarse order.
For a smaller high-detail region, register separate bounds with
`SetupBakePages(low, high, cascade)` using level 1 for broad coverage and
level 0 for detail.

## Runtime

The default GI source is **DDGI** (`TOURMALINE_AMBIENT=ddgi`). On ray-query
devices, two camera-following cascades provide mesh lighting. The outer
cascade fades to sky IBL. Missing or invalid live samples also use sky.
This mode excludes lightmaps, regular grids, convex SG volumes, terrain
SH9, diffuse SSGI, screen-space probes and baked DDGI pages from normal
live shading. Reflection cubemaps remain independent. Loaded bakes
stay available for inspection and source changes.

Select **Automatic GI** (`TOURMALINE_AMBIENT=all`) for mixed lighting.
It adds one camera-following DDGI grid in scenes with diffuse
captures or matching DDGI pages. The default 16 × 8 × 16 grid has 1.5 m
spacing. Its contribution fades out by about 10 m horizontally or 4 m
vertically. Opaque and masked default-lit meshes use live irradiance
where valid, then matching pages wherever live lighting fades or has
no history. Missing coverage keeps the existing lightmap, volume or sky.
Only distant heightfield draws sample SH9.

| `TOURMALINE_DDGI` | Behavior |
| --- | --- |
| Unset | Use the selected source. New sessions default to standalone DDGI. |
| `0` | From the default, select Automatic GI with its near DDGI layer disabled. |
| `1` | Select standalone DDGI with fine and coarse cascades. |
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
- `TOURMALINE_DDGI_SHADOW_LIFT` or the **DDGI shadow lift** slider adjusts
  the final diffuse response from 0 to 1. Zero preserves linear lighting.
  The default is 0.65. Below 10% of open-sky irradiance the control blends
  toward a square-root response, capped at 16× gain. It preserves black,
  direct lighting and the stored irradiance. No rebake is needed.
- For a comparison pin exposure, clock, camera and seed. Use
  `TOURMALINE_DDGI=baked` on the staged pak and `TOURMALINE_DDGI=1` on
  the original package without pages. Use `TOURMALINE_DEBUGVIEW=ddgi`
  for irradiance before shadow lift. Live DDGI uses two adaptive grids
  in this explicit mode. The coarse cascade can span an entire archway,
  so check `ddgi_cascades` before interpreting a brighter patch as a bounce.

## Editor and scheduling

- Use the GI panel to register the scene bounds, select the iteration budget
  and enable baking. The renderer processes one full iteration each frame.
  One working volume stays on the same page until convergence. Its grid
  has 8 × 8 × 8 probes at 2 m spacing, with 64 rays per probe per iteration.
- `EditorApp::InvalidateBakeForEdit` approximates transform edits with a
  buffered world-space sphere. The edit region and page fingerprint use
  the same reach for the primary ray, diffuse continuations and final sun
  ray, plus one cell for relocation and offsets. Three continuations at
  60 m with 2 m spacing give 302 m. Pages with newly included meshes
  require rebaking. Other edits and unknown bounds invalidate the queue. Exact old
  and new bounds for long moves remain open.
- After the last iteration, `DownloadDataFromBuffers` blocks until the copy
  completes. An intervening edit discards that result. Recording, download
  or allocation failures leave work pending. Progress counts published
  pages, independent of optional disk output.
- Loaded and registered pages share a limit of 512 unique keys. A warning
  reports partial coverage. Pool growth appends buffer pairs, keeping
  earlier addresses valid. Both slots of a page descriptor point to its
  published data, separate from the working volume.

## Persistence and compatibility

`WriteBakedPage` injects the page and manifest into the world. Setting
`SetBakeOutputDir` or `TOURMALINE_DDGI_BAKE` also requests disk output
as `<x>_<y>_<z>.ddgipage` and `ddgimanifest`. The loader reads
`gi/<scene>.ddgimanifest` and its listed paths from world bake payloads.
On a ray-query device the fixed bake requests its own tracing work, even
with a pages-only display preset. You can leave `TOURMALINE_DDGI` unset.
An explicit baked-only device pin conflicts with baking and fails at startup.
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
.\Benchmark.exe --pak original/Reflections.pak --disable_control --bench 600 --lean
Remove-Item Env:TOURMALINE_DDGI_BAKE
.\Pak.exe content --tour Reflections.tour --out-pak staged/Reflections.pak --ddgi-pages bake-10 --verify on
$env:TOURMALINE_DDGI = "baked"
.\Benchmark.exe --pak staged/Reflections.pak --disable_control --bench 600 --lean
```

Run these commands from the build directory with the original content
and tour paths adjusted as needed. Leave `TOURMALINE_DAY_SECONDS` unset.
For legacy single-scene bakes, keep the same pak stem because the host uses it as the scene ID.
`--ddgi-pages` accepts the GPU baker's flat manifest and embeds only the
listed files. Assembly checks page names, header and payload sizes,
grid layout and consistent lighting. The runtime compares the fingerprints
with the loaded world. Verify the loaded page count in the `[DDGI]` log.
`TOURMALINE_DEBUGVIEW=ddgi_cascades` shows live fine coverage in green,
coarse in blue and baked coverage in orange. Magenta means no DDGI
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
.\Benchmark.exe --pak original/Reflections.pak --disable_control --bench 2790 --present immediate --lean
Remove-Item Env:TOURMALINE_DDGI_BAKE_SOLAR
.\Pak.exe content --tour Reflections.tour --out-pak staged/Reflections.pak --ddgi-pages bake-solar --verify on
$env:TOURMALINE_TIME_OF_DAY = "5"
$env:TOURMALINE_DAY_SECONDS = "10"
.\Benchmark.exe --pak staged/Reflections.pak --disable_control --bench 600 --lean
```

Solar pages (DDGP v2) contain ten irradiance grids in the same order as
[solar cubemaps](time_of_day.md). The first preserves the authored light.
Nine more capture the rising and setting sun, sharing twilight, horizon
and noon. The baker restarts the same ray sequence for each key. It checks
distance moments, relocation and validity against the first key before
publishing a page. A manifest cannot mix fixed and solar pages.

The renderer uploads every key once at load. The shader interpolates
linear irradiance using the cubemap pair and weight during one visibility
lookup. Disabling the clock or `blendProbes` selects the authored key.
One shared distance grid keeps a page at 6.078125 MiB, or 97.25 MiB
for 16 pages, excluding descriptors and live tracing. Budget for the full
resident set when choosing coverage. Clock playback does no DDGI page I/O.
`TOURMALINE_HITCH_LOG` also logs changes of the active solar pair.

## Fingerprints

The 120-byte page header uses its former reserved word for the transport
configuration fingerprint. **Rebake pages with missing fingerprints.**
The loader checks the grid, nearby mesh and material data, environment,
static lights, ray settings and algorithm revision. Iteration count is a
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
