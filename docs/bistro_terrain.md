# Bistro terrain stress scene

The placement and navigation examples require the [external sample host](map_nodes.md#which-host-to-use).
Set `$islandHost` to its absolute path. Pass `--workdir` with the original
Tourmaline build directory when replaying relative catalog paths.

`bistro-terrain-40km-flight` flies 3 km through a synthetic valley at
300 m/s. The square runs from −20,000 to +20,000 metres on both X and Z.
The camera starts at (0, 125, 300) and reaches (0, 125, −2700) after 600
measured frames. The benchmark enables automatic exposure and disables AA.
The low sun (72° azimuth, 14° elevation) lights the valley across its width.
Screen-space AO stays off by default to preserve the original benchmark
lighting. Explicit AO settings can now use depth from hills and buildings.

## Close buildings and sun shadows

The original Bistro terrain demo has only a hidden shell prototype and
selects indexed GPU Scene rendering at startup. Enabling Bistro scattering
in a populated world preserves the usual task/mesh preference on supported
hardware. The choice is fixed for the session. Procedural placements and
terrain have their own draw passes and backend controls.
The interactive sample host requests mailbox presentation for this demo
to avoid waiting two refresh intervals on a missed deadline. The usual
device fallback applies if mailbox is unavailable. Use `--present fifo`
for strict VSync or `--max-fps 60` to limit rendering work. Explicit
`--present`, `--vsync` and `--vrr` options take priority. Benchmarks
continue to request immediate presentation by default.

Set `TOURMALINE_GPU_SCENE_TASK_MESH=1` before launch to compare task/mesh
on supported hardware. Press **U** to switch between the selected GPU
backend and CPU direct drawing. The HUD identifies an empty GPU view
separately. Search the log for `[GpuSceneRaster]` to see the frame and
reason for each path change.

### Mixed-world timing, 29 December 2026

This comparison uses the Highlands package with the Bistro scatter
preset enabled, a 7,872-triangle origin shell, nine resident tiles and
202,766 admitted static draws. The synthetic valley flight above has
a different workload. Both routes use the
[forest comparison settings](rt_placement_hulls.md), including 3840 × 2160
output, 2880 × 1620 internal resolution, linear scaling, AA off, live
DDGI, RT sun, fog, SSR, one coverage pass and the shared pipeline cache.
Each row has five uncapped launches, ten warmup frames and 356 measured
frames each on an RTX 5070 Ti. Repeat values are medians of the four
later launches. The GPU timing covers 354 retired frames per launch.
The frame loop includes presentation. Timing and validation ran separately.

| Route | Scene / solid trees | First loop p95 (ms) | Repeat loop p50 / p95 / p99 (ms) | Repeat GPU p95 (ms) |
| --- | --- | ---: | ---: | ---: |
| Flight | Indexed / indexed | 24.32 | 22.31 / 24.45 / 24.94 | 21.68 |
| Flight | Indexed / mesh | 22.27 | 21.00 / 22.06 / 22.51 | 19.28 |
| Flight | Mesh / mesh | 17.05 | 16.28 / 17.15 / 17.48 | 14.42 |
| Walk | Indexed / indexed | 31.50 | 30.09 / 31.45 / 31.92 | 28.42 |
| Walk | Indexed / mesh | 25.88 | 24.28 / 25.44 / 25.98 | 22.47 |
| Walk | Mesh / mesh | 19.64 | 18.41 / 19.60 / 20.43 | 16.40 |

The old mixed preset at `a4155df0a` supplies the first row of each group.
At `4680f21bc` force `TOURMALINE_GPU_SCENE_TASK_MESH=0` for the
second row or leave the switch unset for the third. Keep the opaque
shells and impostor cards indexed in all three. The six sampled shadow
candidate counts matched on each route. In the three paired flight
captures the largest channel difference between the two defaults
was 6/255. The two walking pairs peaked at 18/255. These samples cover
five camera positions.

### Optional task/mesh for opaque placements

A second 30-launch comparison used the same settings, routes and package.
GPU Scene and trees used task/mesh in every run. Only the shell draw
path changed between the two rows for each route. The control was the
previous build at `4680f21bc` with repeat loop p95 of 16.98 ms in flight
and 19.56 ms on foot.

| Route | Shell path | First loop p95 (ms) | Repeat loop p50 / p95 / p99 (ms) | Repeat GPU p95 (ms) |
| --- | --- | ---: | ---: | ---: |
| Flight | Indexed | 17.06 | 16.20 / 17.08 / 17.40 | 14.31 |
| Flight | Task/mesh | 16.99 | 15.93 / 16.72 / 16.99 | 14.19 |
| Walk | Indexed | 19.41 | 18.49 / 19.49 / 20.06 | 16.37 |
| Walk | Task/mesh | 19.25 | 18.10 / 19.19 / 19.64 | 16.27 |

In a separate synchronization validation run, camera frame 60 submitted
20 shell instances and 157,440 triangles before task culling. The mesh
stage emitted 64,985. At frame 300 it emitted 18,920 of 78,720. The
outer sun cascade at frame 240 emitted 118,782 of 149,568. The cost
depends on how much of each mesh survives and on the number of placements.
Across the same five 4K frame pairs, at most 0.013% of pixels changed
by more than 4/255 in any RGB channel. The largest individual channel
delta was 39/255. In a separate mesh-only control, disabling just the
shell meshlet cull changed at most 4/255 on flight frame 210 and 1/255
on walking frames 75 and 340. This isolates culling from raster path
differences on those three frames.

Use [the placement switch](gpu_placement.md#opaque-procedural-meshes)
to measure a different asset. The indexed shell remains the default.

### Main pass and shadows

The indexed main pass can use the standard fragment shader when the
published material table has no layered rows. A layered edit restores
the full shader until the next complete material scan. DDGI shares the
eight probe positions and visibility weights between diffuse and rough
reflections. Each direction keeps its own irradiance samples, validity
and cascade fallback.

When grass is enabled on ecotope terrain, the first ground pass for each
of depth, G-buffer and main shading binds its grass pipeline. This moves
pipeline creation into startup. Grass draws still require visible batches.

With full heightfield shadows the demo defaults to four 2048 by 2048 sun
cascades out to 240 m of view depth. The 4096 by 4096 depth atlas uses
48 MiB more at 32 bits per texel than the previous 2048 by 2048 atlas.
The separate fog tile grows from 512 to 1024, adding another 3 MiB.
Directional PCF pairs adjacent comparisons for a smooth five-texel filter
with nine hardware samples. Mesh shadows fade over the last 30% of the final
cascade. The ground and fog retain heightfield occlusion beyond that range.
The heightfield contains terrain only, so it cannot cast distant building
shadows. DDGI still uses depth statistics for probe spacing.

| Startup setting | Effect |
| --- | --- |
| `TOURMALINE_CASCADE_MAX_DISTANCE` | Local sun shadow range in metres. Zero selects the automatic range up to 1,200 m. |
| `TOURMALINE_SHADOW_FADE` | Fraction of the final cascade to fade, from 0 to 0.95. |
| `TOURMALINE_SDSM=1` | Fit splits to measured depth again, within the selected maximum range. |

## Ground depth and motion

The renderer selects visible terrain patches once for the main camera.
The depth prepass, GPU Scene occluder pass and Main share their heights,
edge stitching and interpolated hole mask. The reflection selects
its own coarse roots. Water writes opaque depth in Main. Depth-only passes
also draw its surface with the vertex shader alone. The G-buffer variant
keeps the ground normals and materials for its receivers. Ripples animate
the shading of a fixed surface, so the renderer omits wave motion vectors.

With the Forward+ prepass enabled, the solid ground primes the 1x reversed-Z
depth buffer. Before binning the procedural camera draws, the renderer builds
a current-frame MIN depth pyramid from the prepass. A building is rejected
only if its entire projected prototype sphere is occluded. Visible
buildings then write their own depth. Shadow and reflection lists use their
own views. When GPU Scene uses temporal occlusion, the renderer also adds
ground and opaque water to the separate seed depth before building that pyramid.

The motion pass reconstructs camera velocity from the completed prepass.
Scene meshes still replay their own velocities over this base. First frames
and camera cuts have no camera history. When the prepass writes the
G-buffer, water pixels can carry the motion of the ground below the surface.

### Patch selection and residency

Terrain and lake water extend to the camera's far plane or the edge of the
authored world. Ocean water continues beyond that boundary. Each 1 km block
has a resident coarse root. The renderer requests detail for visible roots
within 2 km, nearest first. A pending cinematic texture warmup can use remaining slots for roots
inside the supplied frustum. Terrain work has its own four-page batch limit
and runs independently of the texture fetch time budget.

- The GPU draws one shared 16 × 16 quad grid per patch. The 1,600 coarse
  root pages take 3.54 MiB. An asynchronous worker samples up to 129 × 129
  height and paint pairs per detailed block. At most 64 GPU detail pages
  occupy 8.13 MiB. Failed or pending uploads leave the coarse root visible.
  A slot is reusable once every flight referencing its old data has retired.
- Each tree has up to three splits along a path. Selection projects the
  measured height deviation from the coarser triangle mesh into pixels,
  with spacing limits and a four-pixel split threshold. Balancing limits
  neighbouring patches to one level of difference, including at a missing
  page. Interior vertices morph toward the parent. Odd vertices on a finer
  edge collapse onto shared samples. The runtime patch grid has no skirts.
  At the outside of a refined patch, extra vertices snap to the adjacent
  patch's endpoints before evaluating bumps and tracks. Adjacent refined
  leaves share their full-resolution edge across root and page boundaries.
  Scatter uses the same displaced corners.
- When the placement pass builds a current-frame terrain depth pyramid,
  `TerrainPatchCull` reuses it to compact visible patch IDs for Main. Each
  group of 64 candidates writes one indexed indirect command. The direct
  instanced path remains available without the pyramid.
- The ground atlas stays available for surface shading, water and shadows.
  Each R16 atlas is capped at 4,096 samples per axis (32 MiB). A distinct
  shadow atlas is allocated when the cooked occluders change the heights.
  The optional 2,048 × 1,024 maximum-height pyramid adds 4 MiB.
- A mapped pak retains its backing image. The loader still validates all
  terrain records at startup. Decoded height, mask and shadow caches are
  bounded at 32, 16 and 16 MiB respectively, plus active reader leases and
  decode scratch space. Placement and collision use source samples even
  when a render page is missing. A standalone reader without an image pin
  copies its tiles instead.

To exercise eviction, start at `0,700,14000`, face `0,0,-1` and use
`--bench 1800 --bench_move=1000`. The shutdown log reports detail uploads
and slot replacements. Check the final eye position to confirm the flight.

### Terrain normals and materials

When SSR, AO or diffuse SSGI requests the single-sample G-buffer, near and
far ground write both RGBA8 layers during the depth prepass. The dedicated
Hi-Z pass stays depth-only. MSAA uses the existing depth-only fallback.

- The first layer stores the octahedral world normal, roughness and metallic.
  At close range Main and the prepass share the height gradient, interpolated
  normal blend and soil grain. Ground is dielectric. Base roughness blends from 0.90 on dry
  ground to 0.70 in wetland paint and 0.55 along damp banks.
- The second layer stores the unlit ground albedo and material index 255,
  the unindexed fallback for procedural surfaces. The placement mask stays
  independent of roughness. Opaque Bistro draws replace both layers with
  their own normal and material where they pass depth.

On terrain with an authored overview, the G-buffer fades from the full
ground material at 160 m to the overview color, interpolated mesh normal
and 0.8 roughness at 240 m. This avoids evaluating the detailed surface
twice on distant dry ground. Main retains the full material at every
distance. Both paths use the same terrain hole mask. Scatter has its own
shader.

The fade also depends on the environment. The full material remains within
35 m of sea level, within 27 m above a river, from 700 m below the snow
line upward, and when rain reaches 0.05. The overview reaches full weight
at 65 m above sea level, 45 m above a river, 800 m below the snow line
and zero rain, provided the distance condition also holds. A disabled
snow line imposes no altitude limit. See
[`terrain_receiver.hlsli`](../engine/shaders/terrain_receiver.hlsli).

For a diagnostic run, enable SSR and set `TOURMALINE_SSR_DUMP` to a frame
number. The `exports/ssrdump_ssr_gbuffer*_f*.rgba8` files contain the
original four channels in row-major order at render resolution. The PNG
previews omit metallic and material index.

Use `TOURMALINE_HIZ=0` to compare against frustum and distance culling.
`TOURMALINE_PLACEMENT_DIAG=1` samples the camera bins every 60 frames
and prints `visible` and `hizRejected` when the flight slot is reused.
Leave it off for timings because the readback can stall the renderer.

### Close terrain detail

Set `TOURMALINE_TERRAIN_RELIEF` before loading a terrain world. Each mode
includes the preceding one.

| Mode | Additional work |
| --- | --- |
| 0 | Existing heightfield, palette and soil grain only. Skips texture generation. |
| 1 | World-anchored normal, pigment and roughness detail in Main and the G-buffer. |
| 2 (default) | Parallax occlusion mapping (POM) with up to eight height steps and an interpolated crossing. |
| 3 (opt-in) | Local geometric displacement on the finest resident patches. |

Four periodic 512 × 512 materials share the ground paint weights. Each
uses one linear RGBA8 texture with a complete mip chain. The four textures
use 5.33 MiB of texel data per terrain field. The generator runs once when
the field loads. Missing textures disable the entire detail layer.

| Surface | Selection | Repeat | Height scale |
| --- | --- | ---: | ---: |
| Moss | Meadow | 2.8 m | 36 mm |
| Scoria | Heath | 3.2 m | 75 mm |
| Mud | Wetland | 2.4 m | 47 mm |
| Basalt | Exposed rock | 5.6 m | 160 mm |

RG stores tangent normal XY from wrapped height differences. B stores
height with white at the top. A modulates world palette colour and
roughness. Rock blends three planar projections on cliffs. POM fades
from 6 to 18 m, with earlier cutoffs at grazing angles and coarse mips.
Surface detail fades from 48 to 120 m. The mirrored view uses the base
material. Shadow bias follows the underlying surface.

A resident 1 km root can supply a 125 m leaf. Near the eye, each cell of
that leaf can reuse the 16 × 16 grid, giving 1000 / (8 × 16 × 16) =
0.488 m vertex spacing. The subdivision radius defaults to 42 m and
is capped at 40% of a leaf width, bounding subdivision to four leaves.
The same radius controls the geometric fade for terrain depth, shading
and grounded scatter. The renderer frustum
culls subcells before the existing GPU visibility pass. The shutdown log
reports the peak number of selected refined patches before GPU culling.

Two bands of static world-space noise displace the triangulated ground
by at most 13.5 cm, fading to zero at stitched edges, the waterline and
the outer radius. The depth, Hi-Z and main passes share these vertices.
Grass follows the same displaced triangles. POM affects shading only.
Source height spacing, collision, navigation, heightfield shadows and
placement data retain their authored resolution. This feature adds no
persistent footprint or snow deformation data.

To export the test maps, run these commands from the repository root in
a Developer PowerShell with the stb headers available.

```powershell
cl /nologo /std:c++20 /O2 /EHsc /Iengine/include /Iexternal/stb /Foout/terrain_relief.obj /Feout/terrain_relief.exe tools/terrain_relief.cpp
out/terrain_relief.exe out/terrain-materials
```

Each directory contains `packed.png`, `normal.png`, `height.png`, a
reference sRGB `albedo.png` and linear `roughness.png`. Use repeat
addressing. Green in the normal map points along increasing V. The
reference colours help preview the maps independently of the world
palette. The runtime generates its packed textures directly and does
not need these PNGs in a level or pak.

## Build the pak

Use a Release Ninja build from the repository root. The generator needs
NumPy. Supply the original static Bistro glTF with its buffers and textures.
The source assets and generated pak stay local. Use a fresh output directory.

```powershell
$build = "out/build/x64-Release"
$source = "path/to/bistro_static.gltf"
$root = "out/perf/BistroTerrain40"
$geometry = "models/BistroShell/BistroShell.geometry"
$shell = "$root/content/models/BistroShell"
cmake --build $build --target Benchmark Cook Pak HlodBake Import
New-Item -ItemType Directory -Force $shell | Out-Null
python tools/bistro_terrain.py --out "$root/terrain"
& "$build/HlodBake.exe" $source "$shell/BistroShell.gltf" 8000 512
& "$build/Import.exe" "$shell/BistroShell.gltf"
& "$build/Cook.exe" "$root/content" $geometry --lods off --lightmap off
& "$build/Pak.exe" "$root/content" $geometry --terrain "$root/terrain" --out-pak "$root/BistroTerrain40.pak"
```

An existing [Bistro shell](gpu_scene_hlod.md#packed-bistro-benchmark) also
works. Copy its `.geometry`, `.gltf.meta`, material, PNG and KTX2 sidecars
together before the Cook and Pak steps. Check that the pak reports one
material, one texture and 1,634 terrain entries.

## Optional tree impostors for the detailed Bistro

For a separate model with cheaper foliage, run the baker on the static
Bistro glTF with its local binary buffers and KTX2 textures. Install
NumPy, Pillow and KTX-Software (`ktx` and `toktx` on PATH). Choose a fresh
destination outside the source model. The tool leaves the source untouched.

```powershell
$build = "out/build/x64-Release"
$source = "path/to/bistro_static.gltf"
$content = "out/perf/BistroTrees/content"
$model = "$content/models/bistro_static"
python tools/bistro_tree_impostors.py $source $model
& "$build/Import.exe" "$model/bistro_static.gltf"
& "$build/Cook.exe" $content models/bistro_static/bistro_static.geometry --lods on --meshlets on --lightmap off
```

For a terrain scene that references the detailed Bistro, copy its cooked
shell into the same content root and pack the existing tour and terrain
with a new output pak name. Keep the original pak for close views. The
shell-only terrain flight does not reference these meshes.

The alternate model replaces the Italian cypress and both linden leaf
materials with alpha-tested slices along three axes. The baker assigns
each triangle to one slice, fits a shallow surface to the branch depths
and trims empty patches. Trunks, branches, ivy, hedges and transforms stay
in place. The normal depth, shadow and motion passes draw the cards.
The `--size` option sets pixels per slice, with 512 as the default. Each
of the three resulting texture atlases is four tiles wide and high.

This is a fixed asset choice. It does not switch at a camera distance.
Leaf highlights, the gaps between branches and the outline can change
up close. Compare against the original from a moving street camera as
well as from above before using it for a new view.

## Run

```powershell
python tools/perf_harness.py bench --scenario bistro-terrain-40km-flight --exe $islandHost --workdir out/build/x64-Release --repeat 5 --output out/perf/terrain-flight
```

To trace a slow crossing, repeat the flight with
`--env TOURMALINE_HITCH_LOG=17`. The threshold is in milliseconds.
`HostHitch` separates the frame fence, swapchain image acquisition and
presentation. The `present` interval includes the upload flush, submission
and presentation. The nested `queuePresent` time isolates the Vulkan
presentation call. `HitchLog` reports renderer diagnostic output taking
over 1 ms separately from the render tail. For long flights, use a
threshold above the normal frame time to limit synchronous log writes.
The first swapchain uses the requested present mode.
To investigate early stalls, compare a visible run against a separate
diagnostic run with `TOURMALINE_BENCH_HIDDEN=1`. A long fence wait and a
large `retiredGap` with normal GPU duration point to a gap between GPU
frames. Inspect `[Hitch]` pipeline counts and recording times separately
for spikes as new terrain features enter view.

`retiredGpu` is the duration of a previously completed GPU
frame, or -1 if unavailable. It overlaps CPU work. The focus and occlusion
flags describe the window at log time. Check the renderer's `partition`
and `preA` timings for tile activation and visibility preparation stalls.
Discard runs that report `buffer handle shard full` because those frames
can omit geometry or fall back to coarse terrain.

For an interactive view use a fresh PowerShell session from the repository root.

```powershell
$env:TOURMALINE_BISTRO_TERRAIN = "1"
$env:TOURMALINE_BISTRO_TERRAIN_SHADOWS = "1"
$env:TOURMALINE_TERRAIN = "1"
$env:TOURMALINE_TERRAIN_HFSHADOW = "full"
$env:TOURMALINE_TERRAIN_HFSHADOW_STEPS = "32"
$env:TOURMALINE_AUTO_EXPOSURE = "1"
$env:TOURMALINE_CAM_POS = "-230,156,380"
$env:TOURMALINE_CAM_FWD = "0.1,-0.36,-0.927"
Push-Location out/build/x64-Release
try {
    & $islandHost --pak ../../perf/BistroTerrain40/BistroTerrain40.pak
} finally {
    Pop-Location
}
```

### Checking terrain seams

On Highlands, use position `5000,1229,-3000` and forward `.6,-.22,.55`
with relief and bed bumps enabled. A crack used to show clear depth on
the hillside below the branches, near pixels (630, 1560) to (810, 1300)
at 3840 × 2160 output and 2880 × 1620 internal. Inspect depth as well
as color. The whole frame should have coverage. Also check the four-way
root join at `-1000,1124.41,-9000` looking along `0,.13,1`. Small sky
openings between branches at the top are expected there.

## River and water plane

The optional `bistro-terrain-40km-river` scenario uses the same camera
path and shell. After the Cook step above, generate and package the river
separately so the original dry workload remains reproducible.

```powershell
python tools/bistro_terrain.py --river --out "$root/terrain-river"
& "$build/Pak.exe" "$root/content" $geometry --terrain "$root/terrain-river" --out-pak "$root/BistroTerrain40River.pak"
python tools/perf_harness.py bench --scenario bistro-terrain-40km-river --exe $islandHost --workdir $build --repeat 5 --output out/perf/river-flight
```

For the interactive river view, use the same environment as above with
these changes and open `BistroTerrain40River.pak` instead.

```powershell
$env:TOURMALINE_TERRAIN_WATER = "29"
$env:TOURMALINE_CAM_POS = "232,104,345"
$env:TOURMALINE_CAM_FWD = "-0.42,-0.305,-0.855"
```

The benchmark above floods a carved valley with one horizontal plane.
`TOURMALINE_TERRAIN_WATER` sets its world-space Y in metres, including zero
and negative values. Unset or `off` disables the plane. The generator masks
building footprints at 29 m. A runtime height check also rejects building
centres below the plane. The footprint mask stays tied to the cooked level.

Choose `TOURMALINE_WATER_MODEL` at startup or **Water surface** under
**Atmosphere** in the viewer.

| Model | Surface |
| --- | --- |
| `auto` (default) | Selects ocean if every perimeter block lies entirely below the plane. Otherwise selects lake. |
| `ocean` | Adds long swells, shore foam and an extension beyond the terrain boundary to the horizon. |
| `lake` | Keeps the plane inside the terrain bounds, with smaller ripples and clearer shallows. |

Wet blocks share instanced draws. A uniform palette needs two triangles
per block. Spatial palettes use the coarse terrain grid to interpolate the
painted colours. The terrain depth buffer cuts the shoreline at the current
LOD. Water receives sun and heightfield shadows and writes opaque depth.
Waves change shading only and emit no motion vectors.
With MSAA, centroid interpolation keeps the water palette within the
triangle's range even when a narrow triangle misses the pixel centre.
This prevents negative absorption and bright streaks at grazing angles.

All three surfaces use dielectric Fresnel for air and water (index 1.333)
and a GGX sun reflection with Smith masking. Unresolved ripples broaden the
highlight as they fade with distance. A refracted ray samples the R16
height atlas to estimate the bottom. Beer–Lambert attenuation accounts for
the path down to the bed and back to the surface. The [world palette](world_palette.md)
sets the bed tint, deep scattering colour, absorption and ripple strength.
Refraction approximates terrain only. Submerged meshes are absent from this
estimate.

When Main loads the camera prepass depth, it draws opaque water before
shading the ground. This allows early depth rejection below the surface
while preserving the terrain geometry in the prepass. In Main, MSAA and
views without terrain depth draw the ground first. The separate 1× MSAA
prepass includes water so fog ends at the surface. Beyond 16 m of water,
the shader skips the bed calculation when a conservative upper bound on
transmission is below 0.00007 in all three channels. Clear water still
evaluates the bed at that depth.

The half-resolution mirrored view includes terrain, static surfaces and
the textured GPU placement layer. The reflected placement list uses its
own frustum and shares the shadow buffers in a separate range. The automatic
water mirror can draw coarse terrain beyond the mesh distance limit within
its root budget. It uses up to 16 heightfield shadow steps in full mode. A host
planar receiver takes priority, in which case the water reflects the sky.

For lakes and oceans the mirror follows the swell. Short ripples fade out
of its distortion as a pixel grows from 8 mm to 85 mm on the water. Direct
sun, sky and refraction retain the detailed wave normal. A seven-tap
triangular filter averages reflected light and coverage together along
projected world down. Its spacing grows with roughness and the projected
footprint, up to three full-resolution pixels. It narrows at shore contact
to avoid pulling bright sky across the land.

At a shallow viewing angle, the clipped mirror can miss a narrow strip
of land at the waterline. For lakes and oceans, the shader compares water
depth with the horizontal span of a screen pixel. Where depth is less
than twice that span inside the terrain bounds, it samples 1.5 mirror
texels farther into the reflection. The sample's coverage controls how
much of the original reflection it replaces. This closes bright gaps along
the shore without changing wave normals or the direct sun highlight.

### Sloping rivers and rapids

On a terrain view, supply a downstream centreline with a surface height and
full width in metres at each point. The renderer joins the banks at bends
and draws two triangles per segment. Ribbons can run alongside the plane
or on their own. They reflect the sky and carry foam downstream, with more
foam at the banks and on steeper reaches.

```cpp
auto& water = context.renderSettings().Water(); // app::Context
water.plane = tour::WaterPlane::Ocean;
const tour::RiverPoint channel[] = {
    {0, 35, 0, 4}, {12, 33, 2, 6}, {25, 29, 8, 9},
};
const bool added = water.AddRiver(channel, 3.5f, 1.2f); // speed (m/s), foam multiplier
```

Call `AddRiver` once per channel. A rejected chain leaves the others intact.
Use `ClearRivers()` to replace them or `riversEnabled` to toggle visibility.
For a single preview, set
`$env:TOURMALINE_RIVER = "0,35,0,4;12,33,2,6;25,29,8,9"`.
The coordinates must fit the local bed and banks. The ribbon does not carve
the bed or change grass, building placement or navigation. Neither water
surface simulates fluids, underwater effects or gameplay collision.

## Valley fog and ecotopes

The optional `bistro-terrain-40km-zones` flight uses the same river and
route. [Five scene nodes](../benchmarks/bistro_valley.tour) drive both the
paint masks and the cooked environment volumes. See the [migration guide](map_nodes.md).

```powershell
$scene = "benchmarks/bistro_valley.tour"
python tools/bistro_terrain.py --river --zones $scene --out "$root/terrain-zones"
& "$build/Pak.exe" "$root/content" --tour $scene --schema benchmarks/maps.nodeschema --terrain "$root/terrain-zones" --verify on --out-pak "$root/BistroTerrain40Zones.pak"
python tools/perf_harness.py bench --scenario bistro-terrain-40km-zones --exe $islandHost --workdir $build --repeat 5 --output out/perf/valley-flight
```

In the interactive river setup, add the following settings and open
`BistroTerrain40Zones.pak` from the build directory. Use the zones pin
only with the matching pak. Unset it for the original river and dry scenes.

```powershell
$env:TOURMALINE_BISTRO_TERRAIN_ZONES = "1"
$env:TOURMALINE_VOLUMETRIC = "1"
```

The valley preset enables a 48-step march out to 2,050 m. Density falls
exponentially above Y = 32 m. Set `TOURMALINE_VOLUMETRIC=0` for the
analytic fallback while keeping the same ground, placement and water.
For a uniform haze comparison, change the third value of each
`setEnvVolume` command to 0.000115 in a copy and repack it.
The main view includes fog up to the water surface.
The planar capture shares the ground palette and does not march a second
fog ray along the reflection.

Each zone has an XYZ centre and half extents in metres, a right-handed
`yaw` in degrees about Y, an outward `feather` in metres, a positive
`priority`, an extinction `density` in inverse metres and an `ecotope`.
The highest-priority influencing box wins. Its feather fades into the
base environment. The environment grid covers the central corridor,
within the engine's 16 km grid limit. Beyond the zones, the full 40 km
landscape still has height fog and procedural ecotope weights.

| Region | Ecotope | Extinction (1/m) |
| --- | --- | ---: |
| Willow Bend | Wetland | 0.00155 |
| Sunward Heath | Heath | 0.000035 |
| Westmere | Wetland | 0.00225 |
| Mill Meadow | Meadow | 0.000085 |
| Lower Marsh | Wetland | 0.00190 |

Restart to pick up density edits. Regenerate the masks and repack after
changing a footprint, priority or ecotope. The cooker blends the box
influence at ground height with drainage, elevation and soil noise. R is
heath, B is wetland and the remaining weight is meadow. G preserves the
original building suitability and A remains solid. GPU placement multiplies
suitability by `1 - B` in addition to the water-level check. These weights
change the terrain material and settlement density. They spawn no vegetation.

## Inspect building shadows

The Bistro exteriors cast directional shadows by default. Set
`TOURMALINE_BISTRO_TERRAIN_SHADOWS=0` to disable their casting while
keeping placement and terrain self-shadowing fixed. Use the valley camera
above or move closer with `TOURMALINE_CAM_POS=-85,105,158` and
`TOURMALINE_CAM_FWD=0,-0.28,-0.96`.

The GPU culls the same resident instances against each sun cascade.
It applies the placement spacing verdict and draw distance even for
off-camera casters. Each tile uses one dispatch with a workgroup per
cascade and separate ranges for the resulting indices and draw commands.
The depth pass uses the same opaque shell, rotation and scale as Main.
Ground and walls receive shadows on their direct sunlight. Outside the
cascade range only the terrain heightfield can cast distant shadows.

### Fog zone traversal

For live maps where the far list covers every record and contains at most
eight finite boxes plus the base, the integration shader intersects each
camera ray with the feather-expanded boxes once. It keeps matching IDs in
priority order, stopping at the all-covering base. Every march segment
still evaluates the box falloff at its midpoint. Local-only zones, larger
sets, infinite faces and cooked tile tables keep the paged lookup.

### Fog lighting

The renderer tests each local light's range against the camera's maximum
fog distance. A sphere touching the march volume stays in the list, as
does a light with unlimited range. If any light qualifies, fog uses the
original sorted list and tile indices. Surface lighting always keeps the
full list.

The integration pass uses Vulkan specialization constant 34 to match
the lighting inputs published for that frame.

| Available inputs | Fog integration |
| --- | --- |
| Any world field, enabled GI volume or unknown field count | Full march with field sampling and volume blending |
| No fields or GI volumes, local lights in range | Sun, sky and the original Forward+ fog lists |
| No fields or GI volumes, no local lights in range | Sun and sky |

All three keep the same zone falloff, segment count, jitter, terrain
shadow ceiling, directional shadows and extinction. Local lights keep
their existing sampling cadence. The first use of each pipeline can
incur a driver compilation cost.

To check the specialization, compare the lit image with matched
`TOURMALINE_FOG_GI_DEBUG=2` (transmittance) and `=3` (cascade visibility)
captures before and after a shader change. Use a fixed camera, seed and
exposure. A live DDGI surface field is independent of the fog volume
bindings.

### Terrain shadows in fog

With `TOURMALINE_TERRAIN_HFSHADOW=full`, the fog pass also tests sunlight
against the terrain. `TerrainFogShadow` marches the caster heightfield toward
the sun and stores the highest shadowed altitude at each world position.
For a sample at horizontal distance d, this is its height minus d times the
sun slope. The maximum over the ray gives the shadow ceiling. The 512 × 512
R16F grid follows the camera in whole cells and covers the fog distance.
It uses at most 32 terrain samples per cell, independent of screen size.
The pass skips missing terrain, disabled sun, vertical or below-horizon sun,
and cameras outside the footprint of the map plus the fog range.

Each fog segment compares its height to the interpolated ceiling, with a
soft edge half a grid cell wide. The lower of terrain and shadow-map
visibility attenuates only direct sunlight. Ambient light, local lights
and extinction stay independent. The approximation can miss narrow ridges,
and dynamic meshes still rely on the shadow maps. `near` and `off` bypass
the terrain fog pass. The separate `TOURMALINE_VOLUMETRIC_STEPS` control
changes how often the fog samples density and lighting along the camera ray.

When the terrain shadow ceiling is active, the step count is an upper
bound. Rays shorter than 512 m use a shorter section of the quadratic
sampling pattern, keeping at least four segments and a quarter of the
budget. The final segment ends at the visible surface. Distant rays
retain the full step count.

## Inspect terrain self-shadowing

For a clear view of overlapping ridges use `TOURMALINE_CAM_POS=3870,912,1770`
and `TOURMALINE_CAM_FWD=0.02,-0.4,-0.916`. Compare the same camera in
`near` and `full` modes. The camera, sky and sun stay fixed.

| `TOURMALINE_TERRAIN_HFSHADOW` | Main-view terrain lighting, all LODs |
| --- | --- |
| `off` or `0` | No directional shadow receive |
| `near` or `1` | Cascaded shadow maps only |
| `full` or `2` (default) | Cascades and heightfield self-shadowing |

In full mode each sunlit receiver traces toward the sun for up to 4,096 m
horizontally, including beyond the last cascade. The shader stops at the
world edge and fades the last 16% of the range. It combines shadow factors
by taking the lower visibility and leaves sky irradiance intact. The
step budget is 4–64 (default 32). More steps can resolve narrower ridges.

The cooked maximum-height pyramid skips clear intervals of up to eight
samples. Only a filtered full-resolution R16 sample can confirm a hit.
Paks without the pyramid use the same march without skipping. A separate
caster atlas is needed only for cooked static meshes that raised heights.
The ground still supplies the receiver height, placement and collision.
Terrain holes affect raster coverage only. GPU-placed shells are absent
from the heightfield shadow calculation. Planar reflections omit the march.

## What the scene exercises

- The height source has 4 × 4 RG16 tiles of 1,024 samples per side.
  The sample pitch is 9.765625 m. The occlusion atlas assumes a 4,096-square
  source. Regenerate the terrain and rebuild the pak to pick up finer
  authored relief. The generator layers hills at wavelengths from 690 m
  to 38 m around flatter sites. The fragment shader adds
  filtered surface variations down to 0.61 m without changing collision.
- The 1,600 paint tiles have 256 × 256 samples each. R controls ground
  colour, G controls placement probability and A keeps the terrain solid.
  Eight probes roughly 55 m from each site use the quantized heights,
  including adjacent tiles. The outer 100 m is unpainted.
- WorldPartition clips the placement window to the terrain edges.
  A 1 km camera radius requires at most nine 1 km placement tiles. The GPU
  evaluates 320 candidates per tile from a fixed graph seed. It filters by
  paint and a 75 m spacing rule, varies yaw and scale, culls by frustum
  and distance (900 m), tests terrain occlusion, then compacts visible
  indices for indirect draws.
  Constraint generation admits one new tile per frame. The runtime can
  retain previous tiles until the slot budget needs them.
- There are 512,000 possible candidates over the map, up to 2,880 in the
  resident slots. Neither count measures visible instances. The benchmark
  logs published placement slots and their Z range every 60 frames. The
  separate task/mesh triangle counter excludes placement indirect draws.
- The app shares one exterior HLOD and an opaque base-colour atlas.
  The placement fragment shader uses direct sun, sky irradiance and fog.
  The static shells contribute camera motion and reversed-Z depth, including
  with MSAA off. They have no physics or navigation representation and do
  not cast into spot or point lights. Spacing is local to
  each tile. Buildings can overlap at seams or intersect sloped ground.
  This scene leaves foliage, impostors and grass for later assets.
