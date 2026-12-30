# NVIDIA forest scene

[The NVIDIA forest demo](https://github.com/NVIDIA-RTX/Whitepapers/tree/main/blogs_demos/forest_blog)
uses [a separate content pack](https://github.com/nvpro-samples/vk_forest_ray_tracing#getting-the-assets).
The offline converter targets the [20261112 pack](https://developer.download.nvidia.com/ProGraphics/nvpro-samples/forest_ray_tracing_assets_20261112.zip).
Use a dedicated local output folder. Keep the converted assets and the pack out of Git.

## Import and open

Extract the trusted pack so that `out/forest/data` contains
`nvidia_forest.nvforest`, `LICENSE`, `biome`, `scatter` and `terrain`.
Use a Python environment with NumPy, OpenCV with EXR support, SciPy and Numba.
In a Developer PowerShell, from the repository root with a configured Ninja build, run

```powershell
$bin = (Resolve-Path out/build/x64-Release).Path
cmake --build $bin --target Import Cook Pak Editor App
python -m pip install numpy scipy opencv-python-headless numba
python tools/nvforest_scene.py out/forest/data out/forest/NvidiaForest --importer "$bin/Import.exe"
$project = (Resolve-Path out/forest/NvidiaForest).Path
$scene = "$project/content/scenes/Forest.tour"
$env:TOURMALINE_PIPELINE_CACHE_DIR = "$project/.pipeline-cache"
$env:TOURMALINE_STREAMING = "0"
$env:TOURMALINE_RAYTRACED_SHADOWS = "1"
Push-Location $bin
./Editor.exe --project $project --scene $scene
Pop-Location
```

Open **World Channels** to inspect and paint the masks. The editor uses a
registered terrain asset and imported geometry. It can open the project before
packaging. The converter replaces the generated scene, meshes and terrain
on each run. Copy the project before editing if you intend to rerun it.
The first pass projects the 29 XML plant models and caches the results in
`.plant-cache`. Use a fresh cache when changing the source plants or projection.
Keep the generated `credits` directory with the content.

## Cook and verify

Use the project root for both commands. The scene's model reference includes
the `content/` prefix. Run each step only after the previous one succeeds.

```powershell
$model = "content/models/Woodland/Woodland.geometry"
& "$bin/Cook.exe" $project $model --tour $scene --lods off --meshlets on --lightmap off
& "$bin/Pak.exe" $project $model --tour $scene --terrain "$project/content/terrain/Forest" --verify on --out-pak "$project/Forest.pak"
$env:TOURMALINE_CAM_POS = "-522.09834,345.46049,-101.87076"
$env:TOURMALINE_CAM_FWD = "0.92243,-0.08701,-0.42243"
$env:TOURMALINE_BENCH_OUTPUT = "3840x2160"
$env:TOURMALINE_RENDER_SCALE = "0.75"
$env:TOURMALINE_AUTO_EXPOSURE = "0"
Push-Location $bin
./App.exe --pak "$project/Forest.pak" --with=terrain --no-dlss
Pop-Location
```

## What transfers

The full 5 km square uses 64 height tiles from the 8192-square EXR.
The 1,024 world masks map road to heath, wetness to wetland, and the
combined planting signal to density. The remaining weight is meadow.
Slope controls the limestone layer. Sun, sky, fog and exposure are authored
in the scene for a side-lit valley. The starting view comes from the pack's
camera. The published NVIDIA screenshot shows a different view.

The editor and cooker read an optional `surfaces.bin` in the registered
terrain directory. The TSF1 file starts with the four ASCII magic bytes,
then a 2048-square overview (sRGB colour, linear sky visibility), followed
by four pairs of 1024-square textures in meadow, heath, wetland, cliff
order. Each pair carries sRGB base colour with linear roughness and linear
normal XY with height and ambient occlusion. Images are RGBA8 with complete
mip chains, largest first. The same bytes travel in `terrain/surfaces`.
Terrains without this set retain procedural relief. The overview includes
static canopy occlusion, so regenerate it after changing tree placements.

Placement is deterministic and follows the three source density fields.
Large trees and clusters of saplings cover the map. Higher-density medium,
small and groundcover radii are 680, 195 and 80 metres around the original
camera. Rock outcrops use the source rock mask and share mesh instances. The converter groups
masked foliage into spatial meshes. Distant crowns use inclined projections
with outward-facing normals, varying height and leaf backlighting. Near
the entry (100 metres) and along the river corridor, cross sections of
the source plants add depth.
Near the entry, conifers within 60 metres and large broadleaf trees within
52 metres use separate wood meshes and paired projections of individual
twig templates. Saplings use this representation within 24 metres, small
maples and brambles within 11. Cornus retains its sliced representation.
Every twig keeps its source attachment, rotation, colour and cutout.
Rocks, grass, fallen branches, ferns, nettles and sprouts near
the entry use source glTF geometry, including the supplied normal and
packed material maps where present. Grove vertices are local to the cell
so the streamer measures distance to that grove. The glTF extension
`SMVK_materials_translucency` carries a scalar `factor` from zero to one
for the renderer's thin-surface diffuse and backlighting approximation.
It leaves the alpha-test and shadow-caster paths intact.

For this scene the commands keep textures resident. Streaming changes to
the large alpha atlases can cause expensive opacity micromap and ray scene
rebuilds. This choice increases the initial texture allocation. Ray queries
provide additional sunlight visibility on supported GPUs. The terrain
also receives cascaded shadows and uses its heightfield for distant ridges.

## Foliage textures and wind

The general-purpose offline packer needs NumPy and OpenCV. For example,
to assemble a plant from your own maps, run

```powershell
python tools/vegetation_textures.py leaves.png output/Leaf --normal normal.png --opacity opacity.png --roughness roughness.png --ao ao.png --transmission transmission.png --tint tint.png
```

All optional maps share the base resolution. Omitted maps use the source
alpha, colour and local density to estimate detail. For a grid atlas, use
`--tile-size` in pixels to limit dilation and filtering to each square.
Keep the source and output prefixes distinct.

| Texture | Colour space | Channels in RGB order |
| --- | --- | --- |
| Leaf.png | sRGB, linear alpha | Base colour and coverage |
| LeafNormal.png | Linear | Tangent normal |
| LeafSurface.png | Linear | Ambient occlusion, roughness, transmission, tint mask |

The arrangement keeps the alpha test in a single base texture read.
Bind the surface as the glTF metallic-roughness map with metallic factor 0,
roughness factor 1 and the normal map in its normal slot. Set
`SMVK_materials_vegetation.enabled` to true and use
`SMVK_materials_translucency.factor` to scale the transmission mask.
The importer writes `vegetation=1` to the material. Bark uses the same
wind flag with no transmission. The distant atlas enhances branch-scale
contrast before mip generation to preserve gaps in the crown.

`COLOR_0` carries the square root of local height divided by 48 metres
(sqrt(height / 48)), branch weight, habitat and coverage. Zero height pins
the roots. The blue channel runs from dry heath through meadow to wetland.
It comes from the same world masks as terrain at conversion time. Nearby
meshes share a prototype per species and habitat band. The tint mask
protects wood and stems. Reconvert to pick up habitat edits.

GPU Scene evaluates two analytic wind joints per close vertex. Between
25 and 48 metres, the branch rotation blends into a single sway. Wind
fades from 115 to 180 metres and costs no trigonometry beyond that point.
Mesh and indexed draws share the same deformation for depth, lighting,
motion and directional cascade rasterization. The previous camera carries
the previous time sample. Instances and meshlets allow 25 cm of local
motion. Raster shadow caching and static camera-only motion are disabled
while animated vegetation is present. The breeze is procedural and has
a fixed direction. Ray tracing and collision retain the rest pose.

The design draws on the public [GDC vegetation presentation](https://www.gdcvault.com/play/1025530/).
The converter uses the installed forest pack. No game textures or tools
from Guerrilla are needed.

## River and spline placement

The supplied masks distinguish wet ground, roads and rock. The converter
adds a river to the valley using an authored course for this heightfield.
It cuts a pool and outlet, clears plants and paints wet banks. The river
surface uses the engine's animated water ribbon. Its reflection estimates
sky visibility from terrain elevation. Fine foliage and individual rocks
do not appear in that reflection.

The optional terrain file `rivers.bin` becomes `terrain/rivers` in the pak.
After the four bytes `TRV1`, each chain starts with a little-endian uint32
point count and float32 speed and foam. Each point has four float32 values
(X, Y, Z and full width in metres) in downstream order. The extra ribbon
width sinks into the banks. Explicit startup rivers take precedence.

The optional `spline.placement` in the same folder becomes `terrain/spline`.
It is a separate editable source for one GPU mesh placement layer. The
converter derives its knots from the wetted channel width and resolves
the rock mesh URI from the imported model. The same producer can follow a
road, trail or fence. A host-supplied GPU placement layer takes precedence.

```text
spline1
mesh "content/models/Example.geometry#mesh.0/prim.0"
instances 120 0.4 1.2 350 1234 -1
curve 8 0 1 0 0.8 -0.05 0.9
band 1.2 0
knot 0 10 4
knot 15 10 5
knot 25 15 3
```

- `mesh` selects a resident, single-surface opaque mesh by logical URI.
  The prototype supplies the material. The example URI is illustrative.
- `instances` gives the candidate count for the full path (up to 65536),
  minimum and maximum scale, draw distance in metres, seed and density
  mask channel (0–3, or -1 to ignore paint).
- `curve` sets subdivisions per span, closed, alternate sides, align +X
  to tangent, lateral spread in metres, vertical offset in metres and
  fractional spacing jitter (0–1). Use one subdivision for an existing
  polyline. Higher values sample the engine's Catmull-Rom spline.
- Optional `band` sets an influence radius in metres and the area-scatter flag.
  The GPU rasterizes a 256 × 256 R32F texture per active tile, retains full
  density to half the radius and fades smoothly to zero at the outer edge.
  The mask multiplies graph density. With flag 0 it tapers the arc candidates.
  Flag 1 scatters across the tile with that candidate count per tile and
  requires tangent alignment off. Omit the band for pure arc placement.
  Rasterization supports up to 1,024 tessellated spans and uses 256 KiB
  per tile. The renderer reuses the texture until the tile changes or leaves.
- Each `knot` contains world X, world Z and signed lateral offset in metres.
  Ground height comes from the live terrain. With alternating sides and
  zero jitter, candidates are staggered evenly along the two margins.

Game code can build `tour::PlacementSpline` from `tour::SplineAsset` and
bind it through `PlacementSystem::LayerBinding::spline` on a heightfield
layer. Keep it alive while bound. The CPU compiles cumulative XZ distances
once per edit. The GPU picks positions, projects them onto the terrain,
evaluates the field and appends mesh instances on tile activation. Adjacent
tiles share position seeds and accept only their half-open bounds. The
source layer uses up to 12 resident tiles and the regular shadow draws.

## Limits

The original Forest and ForestMosaic use distances fixed at import.
Moving the camera or painting density does not regenerate their trees. Close views away from the entry can reveal
flat silhouettes. The project omits the aircraft, audio, source animation, dynamic
lights and the sample's custom renderer.

## GPU trees and the island descent

The island generator paints world-space groves at several rotated scales
to break up long diagonal density bands. Repaint the masks and recook the
scene to update an existing island.

Full terrain shadows and volumetric sunlight enable canopy shadow heights
by default. Each activated placement tile stamps a 192 x 192 float grid
of accepted tree tops. The 512 x 512 fog pass traces 16 nearby canopy
samples alongside the terrain march. A 64-tile allocation costs 9 MiB.
These cells approximate crowns as solid columns, independent of leaf
alpha and wind. They have no effect on collision, surface height or DDGI.
Use `TOURMALINE_CANOPY_FOG=0` for a terrain-only comparison.

For offline tree placement with blended colors and streaming collections,
use `--mosaic` and substitute ForestMosaic in the project and scene names.
For live GPU trees, use a separate output directory as follows.

```powershell
$bin = (Resolve-Path out/build/x64-Release).Path
python tools/nvforest_scene.py out/forest/data out/forest/ForestCanopy --importer "$bin/Import.exe" --gpu-trees
$project = (Resolve-Path out/forest/ForestCanopy).Path
$model = "content/models/Woodland/Woodland.geometry"
$scene = "$project/content/scenes/ForestCanopy.tour"
& "$bin/Cook.exe" $project $model --tour $scene --lods off --meshlets on --lightmap off
& "$bin/Pak.exe" $project $model --tour $scene --terrain "$project/content/terrain/ForestCanopy" --verify on --out-pak "$project/ForestCanopy.pak"
```

ForestCanopy keeps the original valley, river, rocks and ground cover.
Its trees use eight layered atlas prototypes at all distances. The imported
probability field approximates the distribution of the source plants.
A deterministic GPU scatter over 625 m tiles creates the trees. The spline
still supplies river stones. Both participate in depth, main, directional
shadow and planar reflection rendering. Runtime trees have no individual
ray-tracing instances. See [placement collections](ecotope_palette.md).

The [map migration guide](map_nodes.md) covers recooking older projects.
To create a separate island, point the converter at a local rolling-ball
SnowDescent source project with its original 40 km terrain, 31 rolling
bodies, zones and Descent.statemachine. Choose an unused destination.
The island tool uses SciPy for the three [river courses](../tools/island_waters.py).
Each course widens into a level lake before dropping to the ocean.
The tool sculpts the height tiles, excludes trees from the channels and
paints meadow on the banks. Pass `--dry-valleys` to retain the original
heightfield. Set [ecotope water colors](world_effects.md) on the source
asset palettes to override the island defaults. In the source `zones.json`,
use `base`, `red`, `blue` or `altitude` for each ecotope's `mask`. Set
`altitudeLine` on the altitude asset palette. Regenerate the paint and
recook the terrain after updating the source.

Build Benchmark for the probe sweep. Set `$islandHost` to the absolute path
of the [external sample host](map_nodes.md#which-host-to-use) for gameplay.
Use App to explore the same pak in free flight.

```powershell
cmake --build $bin --target Benchmark
python tools/forest_descent.py --base out/perf/SnowDescent --forest $project --out out/perf/ForestDescent --bin $bin
$island = (Resolve-Path out/perf/ForestDescent).Path
if (!$env:TOURMALINE_PIPELINE_CACHE_DIR) {
    $env:TOURMALINE_PIPELINE_CACHE_DIR = "$island/.pipeline-cache"
}
$env:TOURMALINE_FOREST_DESCENT = "1"
$env:TOURMALINE_TERRAIN_WATER = "29"
$env:TOURMALINE_TERRAIN_HFSHADOW = "full"
$env:TOURMALINE_STREAMING = "1"
$env:TOURMALINE_AA = "smaat2x"
$env:TOURMALINE_CONTACT_SHADOWS = "1"
$env:TOURMALINE_RAYTRACED_SHADOWS = "0"
$env:TOURMALINE_GPU_SCENE_SCOPED_BARRIERS = "1"
$env:TOURMALINE_BENCH_OUTPUT = "3840x2160"
$env:TOURMALINE_RENDER_SCALE = "0.75"
Push-Location $bin
& $islandHost --pak "$island/ForestDescent.pak" --with=terrain --no-dlss
Pop-Location
```

Add `--descent-500` to the sample host command to stress the CPU on the same
course. This keeps the original 31 rolling bodies and spawns 469 extra
spheres at load time using existing meshes and materials. The flag needs
`TOURMALINE_FOREST_DESCENT` and an authored sphere with radius at most
0.8 m. No recook is needed. Omit the flag for the authored pack.

All 500 bodies participate in collisions, terrain tracks and rendering.
The pair solver still runs at 120 Hz, with the usual vertical update
cadence for distant bodies. Wind and contact particles each keep a
32-entry budget per update, with authored bodies first. For repeatable
timings use `--bench 9000 --disable_control --present immediate` and
`TOURMALINE_SSR=1`. The `game` column of `[perf] sections` includes the
course simulation and camera. The renderer reports command recording
separately under `[perf] rg phases`.

For a fullscreen recording of the 500-body run, reuse the environment
above and start the interactive sample host with the following options.

```powershell
$env:TOURMALINE_DESCENT_START = "0"
$env:TOURMALINE_DOF = "1"
$env:TOURMALINE_DOF_FOCUS = "26"
$env:TOURMALINE_DOF_RANGE = "19"
$env:TOURMALINE_DOF_RADIUS = "2.5"
$env:TOURMALINE_LENS_FLARE = "1"
$env:TOURMALINE_STATS_HUD = "1" # Start with the Ctrl+T overlay visible.
$env:TOURMALINE_SSR = "1"
$env:TOURMALINE_CONTACT_SHADOWS_STEPS = "24"
Push-Location $bin
& $islandHost --pak "$island/ForestDescent.pak" --no-dlss --descent-500 --fullscreen
Pop-Location
```

Check the `[EXTENT]` line before labeling a video. Fullscreen follows
the display mode and the recording covers the swapchain output. The
windowed benchmark size can differ. The course loops after splashdown.
Preserve the demo package, its zones file, camera state machines and
the shared pipeline cache when clearing benchmark captures.

The Ctrl+T HUD shows the actual output and internal render sizes
for the current frame. It reports GPU Scene entries by material class before
visibility culling. Moving bodies count alongside fixed geometry.
Triangle rows show the last retired GPU queries for Main. Terrain
includes the ground, grass, water and foam drawn by the terrain pass.
Placement includes instanced trees. The HUD shows `n/a` until a result
is available or when the device lacks the corresponding query.

For a reflection check, watch the chrome ball as it passes through the
trees. The prepass marks visible canopy texels after alpha testing.
SSR accepts both sides of those cards and refines hits to individual
depth pixels on polished surfaces (roughness up to 0.10). The usual
distance, depth and screen-edge checks still apply. Trees hidden from
the camera or outside the image can appear only through the fallback
reflection probes.

Press J to switch between group tracking and panoramic framing. Set
`TOURMALINE_DESCENT_START` to a time in seconds (e.g. 72) to advance the
120 Hz simulation before the first frame. Clear both descent variables
before loading a different scene. ForestDescent preserves the route and
ball dynamics, uses static trunk contacts in the course solver and keeps
a lower density on the course. It omits the original capture manifest,
which predates the forests. The demo reads the copied project's daylight,
atmosphere scale and cloud cover, with a low sun and volumetric scattering.

The CPU reconstructs nearby trunks from the same placement rules as the
GPU. These cylinders participate in the rolling simulation. They are static
proxies for woody stems and exclude the crown. The camera checks a second
window when a wide shot leaves the simulation neighborhood.

Rollers stamp snow and sand at 120 Hz. Signed centimetres and raised banks
live in sparse 16 m pages at eight samples per metre. Each flight uploads
only changed pages and a directory for a 256 m square around the camera.
The tracks survive camera cuts until the run resets. Deformation affects
terrain positions and shading. Rollers still use the authored surface and
penetration model for physics. The original particle system is separate.

With terrain enabled, screen-space sun contacts march the terrain prepass,
including its own grass and scree, before the separate tree placement pass
writes depth. Only the ground samples that visibility. The march estimates
the slope from neighbouring depths, subtracts the receiver plane's own
occlusion and measures the minimum separation along the surface normal.
This keeps a low sun from outlining the displaced triangle grid. The
maximum thickness stays in view space and fades out near the limit.
Trees retain directional shadow maps. Hardware sun rays and the contact
debug view use their own full-scene paths.

### Optional Highlands scan library

Use the [Highlands island field guide](highlands_biomes.md) for rock types,
grass references, palette rows and placement checks for each habitat.

Pass `--library <folder>` to `tools/forest_descent.py` for the scanned
island. Keep source scans, the library and the cooked level outside Git.
The base build still works without Blender or any third-party scan library.

1. Prepare `verified/` with the local sandstone, volcanic and wood LOD4
   scans. Add granite and aggregate LOD4 scans for more coastal variation. Under `sources/`, keep each supplementary glTF in its own named
   folder with its textures. The tool expects `boulder_01`, `rock_face_01`,
   `namaqualand_cliff_02`, `fern_02`, `grass_medium_01` and `shrub_02`.
   Cutouts also use matching Diffuse and Alpha PNGs. The replacement
   materials for scanned geometry are `rock_08`, `lichen_rock`, `cliff_side`
   and `bark_brown_02`.
2. Each of the five layer directories listed in
   [island_materials.py](../tools/island_materials.py) needs tileable
   1024-square Diffuse, nor_gl, Rough, AO and Displacement PNGs.
   Colour is sRGB. Other maps are linear. The cooker flips the normal map
   green channel to match the terrain UV basis.
3. Optionally add summit scans under `verified/alpine`. The loader accepts
   single-surface `Aset_rock_*_LOD3` FBX and OBJ files with UVs unwrapped
   into the unit square. Supply the tileable `cliff_side` and `snow_02`
   PNG sets in `sources/`. The rime tool skips an empty alpine set.
   For a separate layer of wind-exposed debris, also place granite
   chips and broad volcanic shelves in `verified/alpine/cornice/`.
   Both families and the parent alpine set are needed. Keeping these
   sources separate preserves the choice of rock at existing sites.
4. Run Blender twice, then build to a fresh destination. Install NumPy,
   SciPy and OpenCV in the external Python interpreter.

```powershell
blender --background --factory-startup --disable-autoexec --python tools/island_prototypes.py -- <folder>/verified <folder>/sources <folder>/prototypes
blender --background --factory-startup --disable-autoexec --python tools/island_ground_assets.py -- <folder>
python tools/island_rime.py <folder>
python tools/forest_descent.py --base <SnowDescent> --forest <ForestCanopy> --bin out/build/x64-Release --library <folder> --out <Highlands>
```

Blender converts source geometry and builds the grass atlas. The engine
uses meshoptimizer for LODs and meshlets. The final cook checks eligibility
after applying the placed transforms.

The two large cliff scans also get a closed back for views from the valley.
To give them fine relief, put one tileable sedimentary rock set in
`sources/strata/`. Use square JPEG maps with the same dimensions and
the same prefix followed by `_Albedo`, `_Normal` (OpenGL), `_Roughness`
and `_AO`. The cooker samples the original colour atlas at the vertices,
then applies a shared 2K detail material. It gives the thin edges their
own UVs so the normal map has a valid tangent frame. Short outcrops
under 68 m taper toward the bed at the ends. A separate fit on the
generated back redistributes the tile across the new surface and gives
folded or severely stretched faces a local projection. The front keeps
the scan coordinates. Omit the directory
to retain the original atlas materials.

The outcrops face downhill and broaden toward the foot of the slope.
On cliffs at least 68 m wide, small groups of boulders and chips follow
the actual intersection with the terrain. Each parent supplies a stable
seed. The slide deposits avoid water, high snow, very steep faces and the
rolling-ball route. These fragments have no individual contact skirts.
Optional `Aset_rock_*.npz` files in `prototypes/slide/` give the
rockfall its own palette, independent of the coast and river banks.
Use the same Blender import command with the slide scans, an empty
model directory and the slide directory as the output.
On cliffs at least 96 m wide, the placement tool compares the horizontal
outline with the buried section. For the two largest projections, it
chooses thicker blocks to support the lip. Only these large rocks can
receive an additional skirt, subject to the same 12 m contact threshold.

Building `Import` also builds `CanopyCandidates`. The island generator
uses it once while dressing the map, before cooking the package. It
reads space-separated `minX minZ maxX maxZ` world rectangles on standard
input and writes jittered X, Z and the random density threshold as three
little-endian float32 values per cell on standard output. The tile size
argument uses metres. Bounds can touch or overlap. Cells are deduplicated
and may contain a candidate just outside a rectangle.

The island uses 1 km tiles with full-resolution 256 by 256 placement masks.
Only the green density channel changes. The terrain survey uses the final
triangle heights at the proposed trunk centres. Keep the unmodified
ecotope masks for future recooks. The GPU and CPU continue to generate
trees from the same cooked masks without a runtime exclusion list.

### Optional high resolution ground materials

A complete island library with roads and rivers can override individual
ground layers under `ground/detail`. Use the source name from
[LAYERS](../tools/island_materials.py) plus `.npz`. Each archive contains
two square uint8 RGBA arrays of the same size, either 2048 or 4096.

* `color` holds sRGB base colour and linear roughness.
* `relief` holds tangent normal XY with positive V down the image,
  displacement centred on 0.5 and ambient visibility.

For powder, start with a greyscale height study at least 512 pixels square.
The first command makes a 4 m patch in Blender, smooths it with adjacent
copies and checks both seams. The second uses the library's `snow_02`
scans for the finer structure. Run the normal island cook afterwards.

```text
blender -b -t 4 --python tools/island_drift.py -- --height study.png --out drift.npz --blend drift.blend
python tools/island_drift.py --pack drift.npz --sources library/sources --out library/ground/detail
```

The optional TSF6 layout follows the road set. A little-endian 32-bit
word after the magic stores five pairs of bits from least significant
to most significant in pasture, sand, woodland, cliff and powder order.
Codes 0, 1 and 2 mean 1024, 2048 and 4096 respectively. Code 3 and
nonzero spare bits are invalid. The two maps in a pair have complete mip
chains. The overview, plant atlas, gravel, river heights and road data
retain their original sizes. A 2K pair adds 32 MiB to the 1K baseline.
A 4K pair adds 160 MiB. These are resident terrain resources. Higher
resolution changes the sample pitch without moving the material repeats
or the distance where parallax fades.

### Packing fallen leaves

A TSF7 set carries the same layer sizes as TSF6 with one extra 512 by
512 sRGB RGBA cutout sheet before the road table. Its full mip chain adds
1,398,100 bytes. The cutout atlas contains four padded silhouettes, each
with its own coverage target. Supply matching albedo and opacity sheets
with four separate objects. The central crease runs along image Y.
For example, from the project root run

```powershell
python tools/island_ground_cards.py albedo.tga opacity.tga library/ground/detail/ground_cards.npz
```

Install Pillow to read TGA sheets. The next island surface cook with roads
attaches the ground litter graph by GUID. Edits to the project copy take
precedence. Changing the grass coverage cutoff for small mip levels also
changes the last corrected ground-card mip. The alpha test stays at 0.38.

### Choosing a mixture of tree species

For the scanned trees, place optional `canopyMix` lines in
`terrain/ecotopes.placement` after the last `canopy` line. The first
two values are an ECO2 row and a tint byte. Supply one integer weight
from 0 to 7 for each tree in declaration order. The reduced and
octahedral meshes share the weight of the full tree. Each row must
appear at most once, have a positive sum and only select trees whose
rule admits the row. For example, the island uses eight trees in
[FORMS order](../tools/island_trees.py).

```text
canopyMix 3 116 6 5 4 2 1 1 2 4
canopyMix 4 76 7 3 7 3 2 1 2 3
canopyMix 5 160 0 1 0 6 7 5 4 1
canopyMix 6 202 0 0 0 4 2 1 7 0
```

The cooker normalises each row, blends the painted proportions over
8 by 8 texels and stores eight relative weights and the tint in one
32-bit word. Only matching blocks need a 32 by 32 grid in the optional
CMX1 section of `terrain/collections`. A stand with no matching paint
uses the uniform species draw. Density is independent of the recipe.
The CPU collision query and GPU scatter use the same integer selection
and the same placement seed. The GPU gets the extra 4 KiB per painted
placement tile in the density buffer. Recook after changing paint or
weights and refresh the probes for the new crowns.

Under mixed woodland, a small RG8 texture stores the expected overhead
and side area of the crowns at full density. The renderer weights the
prototype bounds by each stand's recipe, then filters between cells.
A 40 by 40 block island uses 1280 by 1280 texels, or 3.125 MiB. Larger
worlds average neighbouring cells within each block to stay within
2048 by 2048. Without a species grid the renderer uses the mean tree
dimensions and allocates no texture. In both cases the live green
channel controls how much forest covers the ground. Clearing density
does not require changing the species recipe.

### Snow on branches

The scanned island conifers have a curved mat of needles around the
centre of each large bough. A longer pocket of snow follows the bowed
limb and shorter lobes hang off the forks. Each pocket is a closed mesh
in both geometry tiers. [The tree builder](../tools/island_trees.py)
gives the two tiers the same attachments, wind response and retention.
Recook the trees and the octahedral atlas together when changing them.

The shader uses the world's snow line and each attachment's elevation.
The sheltered pockets fill first. At lower elevations the vertices shrink
to their attachment and the vertex shader rejects a fully melted pocket.
During import, [the canopy partition](../engine/include/Engine/Placement/canopy_indices.h)
orders a single static vegetation surface by permanent geometry, sheltered
loads, exposed loads and ground litter. Each placement bin draws the
shortest prefix safe for all its visible trees. The camera, cascades and
reflection make that choice independently from the same root heights,
including both meshes during a distance transition. A single snowy tree
can retain the entire load for its bin. A missing ground binding or an
unverified index order keeps the full draw. No extra draw is required.
The same deformation and coverage test apply to depth,
colour, shadows and the water reflection. The far octahedral atlas omits
the solid geometry and uses the captured normals and open-sky fraction
to approximate frost. Tree collision is unchanged.

For vegetation prototypes, alpha zero together with U strictly between
−24 and −8 marks a snow vertex. The texture coordinates carry the local
pivot X minus 16 and pivot Z. Vertex red encodes the square root of the
pivot height in metres divided by 48. Green gives wind flexibility and
blue gives retention. The ordinary needle surfaces use blue 17 and
alpha 128 in RGBA8 to identify the thin frost between pockets. Their
coverage comes from the atlas. Keep these tags intact through import.

At the base of each fir and pine the same vertex format carries a
closed drift with zero wind height and flexibility. The trunk stays
upright while the drift follows the hillside. In the full geometry
tier, [fallen twigs and cones](../tools/island_pine_litter.py) have
blue 29, alpha 128 and a common XZ anchor per piece encoded in red
and green over ±4 m. The smaller tier and octahedral atlas omit them.
Fallen material settles below the surface at the edges of the camera
window and as snow thins. The [root treatment](../tools/island_winter_bark.py)
projects grooves and lichen across seams in the scan, fading into the
existing bark wrap before the join. Where the ground opens up between
trees, [the granite placement rule](../tools/island_snowstones.py)
groups exposed stones on the snowy slope. It excludes the descent,
roads, open water and bare channels.

The GPU resolves placed tree heights against the current terrain in
one compute pass per flight. The colour, depth, shadow and reflected
draws share the result, including the edge of a stitched patch. Each
resident slot uses four bytes per candidate per flight for heights.

On worlds with powder textures and tracks, one additional row of the
same dispatch fills a 96 × 96 grid in the tail of that buffer. It costs
37 KiB plus 16 bytes per flight, shared by every canopy tile. This
includes a 16 × 16 table of local crown cover for shading the banks with
the same canopy lighting as the snowpack. Each height sample corresponds to a fine bed vertex at 1/2048 of the world block
size. For a kilometre block that is 48.8 cm spacing. Fallen pieces
follow a single triangle in the grid, using the same diagonal as the
terrain. The drift samples a height per vertex. The calculation includes
the base bed, contact bumps, tracks, wind crust and the powder height
texture. It approximates the mixed snow line by omitting the underlying
rock and grass relief, road grading and river gravel. The window fades
inside the radius of fully displaced terrain on the island.

### Alternative canopy from layered cards

With the `bark_brown_02` PNG set, [the canopy builder](../tools/island_bark.py)
measures the lower stems in the two central slices of each tree. It replaces
the crossed lower cards with tapered trunks and keeps the layered crowns.
The top three quarters of the shared 4096-square atlas hold the 48 active
slices at 512 pixels each. The cooker fits leaf silhouettes and normal
variation to the scan, retaining the background of dense boughs. The
bottom quarter holds eight bark strips. Each strip wraps its 480-pixel
circumference into two 16-pixel gutters. An optional `ground/turf/moss`
set adds moss around the root shoulders using its height, colour, normal,
occlusion and roughness maps. The six-sided trunk has three uneven
buttresses and a buried heel. The tree fits in 59 source vertices and
60 triangles before tangent generation.
Wood has no leaf transmission or seasonal tint. Each species still occupies
one GPU placement bin. The placement draws currently use the same mesh at
every distance, including directional shadows and planar reflections.
The main camera thins the leaf layer between 1.25 and 0.44 metres of view
depth. The depth, material and lit passes share the same UV-based cutoff.
Directional shadows retain the full canopy.

To add windthrow, put the extra `Aset_wood_branch_*`, `Aset_wood_log_*`,
`Aset_wood_stump_*` and `Aset_qkduW_*` LOD4 scans in `verified/thicket/`.
Run the optional conversion before `forest_descent.py`. Use an empty model
directory for the second input so it only imports these scans.
For LOD3 windthrow and woodland boulders, put the scans in the same
directory and run the main Blender import with `verified` as its input.
It preserves the `thicket` subdirectory in the prototype cache.

```powershell
blender --background --factory-startup --disable-autoexec --python tools/island_prototypes.py -- <folder>/verified/thicket <folder>/empty <folder>/prototypes/thicket
```

Broken trunks, downed timber and loose branches each use an independent
placement stream under closed crowns. The tool rolls fallen wood onto
its thin side, points the bark grain along the limb and tilts it with the bed.
The tool samples the tilted log and stump vertices against the ground to
keep bark above and below the 14 cm relief range wherever thickness allows.
The local root height controls bark darkening. Small fern and sorrel groups
grow outside the root flare on suitable soil. Litter uses the same raised
leaf edges for displacement, parallax, cavity and tangent-space normals.
The lower layer contains half-sized weathered leaves. The cooker rotates
their normal map with the leaves and blends all five maps by height.
These are static scenery instances. They do not create extra physics bodies.

On the forest floor and nearby opaque props, a shadow from the sun
cascades admits a small diffuse contribution through the crowns. The
current frame's terrain patches supply canopy cover. This approximation
fades from 256 to 512 m and only affects the mesh skylight fallback.
Covered mesh pixels still use their selected GI source.

After a camera cut, nearby patches can use the resident height atlas
while their detailed pages stream in. These patches use the root paint
coordinates until their own paint becomes available. The explicit
`RootPaint` flag distinguishes them from ordinary 17-sample patches.
When checking a cut, compare ground shape on the first frame separately
from the next few frames of shadow and material updates.

Some lowland scans are open on one side. Before cooking, copy the original
prototype cache to a separate working directory. Run the following command
to replace exposed shells in the working copy. Keep the original cache
for repeatable builds.

```powershell
blender --background --factory-startup --disable-autoexec --python-exit-code 1 --python tools/island_rock.py -- <original>/prototypes <folder>/prototypes
```

The tool welds UV seams, reconstructs the missing side, voxelizes the
volume and applies box UVs to the result. It leaves regular buried bases
and alpine atlas meshes alone. Optional `prototypes/surf/Aset_rock_*.npz`
variants use the lichen material at a quarter of eligible coastal sites.
At those sites the height above or below the ocean is less than 35% of
the instance size. Other sites keep their original prototype selection.

Add a matching two-clump side-by-side
colour and opacity pair as `ground/wild_albedo.jpg` and
`ground/wild_opacity.jpg` to layer scanned stems over two tufts. Include
`ground/wild_credits.txt` to identify the local atlas in the generated credits.
Keep the roots in the bottom fifth of each half. Connected stems follow
their own roots even when they arch into the neighbouring half.

The expanded grass atlas expects all three additional RGBA sheets
(`forest.png`, `verge.png`, `wetland.png`) under `ground/`. Each sheet
contains four 512-pixel cells. Given those sheets, a river network and
`ground/gravel`, the cooker also writes a pair of bank material maps and
a 2048-square R16 water elevation map. The terrain and river shaders share
the gravel projection above and below the waterline. The optional
`riverBankBoost` graph input raises the density of solid procedural
meshes near the edge. Stems use the local water level to avoid the channel.
On the ocean shore, the same gravel maps continue into the shallow
refracted bed. The dry sand channel suppresses gravel on dunes. Plant
cards thin out in the wash while the solid scatter remains visible.
The near mesh samples gravel displacement at the grid spacing. Inland
shelves follow the local river elevation. The water shader reconstructs
the nearby bed using the same grid diagonal for its line of broken foam.
Raised mesh heights contribute to distant sunlight visibility as the
last directional shadow cascade fades. Inside the cascades the terrain
still casts heightfield shadows and meshes cast their own silhouettes.

In the expanded atlas an optional `ground/grassland.png` overrides just
the meadow cells. Provide an 8-bit RGBA sheet of four isolated plants.
In reading order these are a tall seed head, low green tussock, flowers
and a second seed head. Each plant needs a connected silhouette over
one percent of the source area with its centre in a separate quadrant.
Stems can cross a quadrant boundary. The cooker centres the base of each
silhouette on the shared root of the two crossed cards and filters
premultiplied colours. Short leaves surround occasional taller stems.
Flowers favour open pasture and stay out of dry heath and forest.
Neither the number of cards nor the atlas resolution changes.

The optional `ground/pasture_scans.png` takes precedence over that
meadow sheet. Use `island_understory.py --meadow-billboards` with the
three separate directories containing the rbEla, rbdoo and qmBrl
billboard pairs, in that order. Keep the 4K albedo and opacity files
from each archive together. The names repeat between archives.
The resulting 1024 × 1024 RGBA sheet holds two seed heads, low grass
and a dandelion. Both crossed cards draw the same type of plant and
share a root on the displaced terrain triangle.

### Wave-cut beaches

The island cooker finds the connected exterior sea before grading the
lower beach. The cut fades out near rock, woodland and protected water
courses. A 135 m buffer keeps it off the rolling-ball route. Above the
wash, grass clumps follow raised sand. Between 12 cm and 4.4 m above the
water, the shader sorts coarser fragments into broken bands. Both the
wet material and the GPU scatter use the same height and noise fields.

`GpuMeshInstances.shoreBoost` controls extra rigid mesh density at the
bands. Zero leaves the scatter alone. The engine rounds the gain to
quarter steps from 0 to 32. The expanded island uses 28 with a base
density of 0.005. The per-batch candidate count includes the larger of
the sea and river gains. The tide response yields to the river at a mouth.
The sea gain drops out of the candidate count beyond the vertical reach
of the scatter. The world still needs a painted mask and a mesh.

`Shoreline` and `FoamRibbon` use a local indexed surface over the ocean.
Each GPU contour segment shares its edge positions with its neighbours.
Two crests can share a strip. They travel towards the beach and rise up
to 60 cm above the 2.5 cm ribbon offset. The lifted part of
the wave fades from 74 to 165 m. A separate narrow fringe of foam follows
the wash. The overlay skips depth writes and separate motion vectors.
When a `WaveSpray` emitter and foam ribbons coexist, spray follows the
strongest painted ribbon at each crossing. The emitter samples the
incoming face, including the local bed and foam breakup. The spray
keeps its authored cone and dimensions. Muting all the ribbons mutes
the paired spray. Without any ribbons it falls back to sampling the
ocean contour alone. The river height atlas rejects known inland water
where available. Isolated depressions at sea level can still emit.

On the painted beach, the wet sand reflects a strip of sky through a thin
film. The film fades out by about 90 cm above sea level, varies with the
local bed and breaks around raised gravel. Damp sand reaches farther up
the bank. A steep face exposes darker rock, with inclined fractures and
less loose gravel. The river mask protects the stream bed at a mouth.

For scanned rocks and stranded logs, place one LOD0 mesh per file in
`verified/strand/painted`. Keep each matching set of albedo, OpenGL LOD0
normal and roughness JPGs together under `scans/<id>/`. Run the Blender
prototype step with a separate staging directory. Supply the original
scan JSON records as `metadata/<id>.json` to check metric dimensions.

```sh
python tools/island_wayside.py --shore --source <folder>/staging/strand/painted --scans <folder>/scans --measurements <folder>/metadata --library <folder>
```

With measurements enabled, the stager checks the identifier and all three
dimensions before replacing the imported unit scale. It splits disconnected
rocks after calibration. Each part keeps the same material and its own
physical size. The stager rejects stale pieces from an earlier split. Use a
fresh library when changing the topology of a source. The placer selects
`Aset_rock_` scans by size and treats other strand assets as stranded timber.
Large exposures may also use granite walls from `bank/painted`.

### Lake margins

For glacial lakes, stage the verified LOD0 sources in `verified/lake/`
before the Blender prototype step. Granite, aggregate and branch
meshes use the `Aset_rock_granite_`, `Aset_rock_aggregate_` and
`Aset_wood_branch_` prefixes. Small `Sctr_rock_granite_` scans supply
the silhouettes of stones in shared gravel patches. Run
`island_rock.py` with a separate output directory to close exposed scan
backs. Put the checked prototypes in `prototypes/lake/`. The close
meshes go through the standard import with meshlets and LODs enabled.

The optional ground plants use the rbdoo and rciix mesh variants.
Prefix their `Var*_LOD0.fbx` names with `BankTuft_` and `Plantain_`
respectively before conversion. Use
`island_understory.author_mesh_materials` on their original mesh
atlases with the corresponding pairs `BankTuft=qheqG` and
`Plantain=rbkie`. The output goes under `sources/`. The mesh UVs
and the billboard UVs are different.

The scatter follows the intersection of the water plane and the near
terrain, checked against the local ribbon. A site is keyed by its
terrain edge and the plant or rock family. Editing one cove leaves other
shores in place. Ground plants prefer gentle banks above the high water
mark, away from sand. Gravel patches can cross the waterline. Each
patch fits a plane to the actual chip centres and skips steps with over
8.6 cm of height variation relative to that plane. Small gravel uses
burial only. Skirts remain exclusive to large rock contacts.

For a weather ecotope, optional `openSunScatterScale` sets the sun
contribution to fog in open areas. It blends back to `sunScatterScale`
as the painted tree probability rises from 0.025 to 0.32. Omitting it
keeps the normal scattering value at all canopy densities.

The Highlands cook with an asset library adds
[ambient effect palettes](world_effects.md#ambient-effect-palettes).
The sample binds dune dust to heath, summer seed to three meadow tiles,
and drifting snow to two exposed ridge tiles. Scanned forest prototypes
also enable falling leaves. Existing project tile tables, asset palette
bindings and graph overrides take precedence. Edit the registered
procedural assets to tune rates and responses. The cook follows their
GUIDs and includes only referenced graphs. The local wind speed controls
emission even at a fixed camera, so compare several seconds at a time.

On `GpuMeshInstances` with an inline mesh, the optional
`shapeVariation` input ranges from zero to one. Zero preserves the
authored shape. Higher values compress local Y and Z, shear the top
and embed part of the base. At full strength the deepest offset is
8.2 cm times the instance scale. Centre a rock on the ground plane
and leave some of its volume below the plane. Keep this at zero for
upright or dimensioned objects. The seed belongs to the scatter site,
so moving the camera does not change the shape. The draw still uses
the original vertex table and candidate budget.

`GpuMeshInstances` keeps the same sites when you change the colour,
scale or shape of grass and stones. By default, a negative `siteSeed`
selects a stream from the producer and renderer node IDs. Specify a
whole number from 0 to 16777215 to pin a pattern across graphs. Give
independent layers different seeds. Density still controls how many
sites survive.

For loose stones, set `roadDeposit` on the same renderer. Zero leaves
the normal rock distribution intact. At one, the outer edges of graded
wheel tracks can use the full local density. These smaller stones pick
up the brown colour of the soil and sit on the current terrain triangle.
The existing slope, altitude and ecotope limits still apply. The shader
reuses the road atlas and site candidates. The setting has no effect on
grass cards or surfaces without marked wheel tracks.

For the extended grass set, an optional `ground/turf` directory adds
three ground scans. Give each of `wild`, `thatch` and `moss` a square
`Albedo.jpg`, `Normal.jpg` (OpenGL convention), `AO.jpg`,
`Roughness.jpg` and `Displacement.jpg`. Use at least 512 pixels per
side and include the sources in `ground/turf/credits.txt`. The cooker
mixes their heights with rocky ground and keeps colour, normal, occlusion
and roughness in the existing meadow texture pair. Omit the directory
to retain the original soil mix.

The optional square `ground/turf/forbs.png` is a top-down albedo of
low wildflowers and clover across a 2.8 m patch. Supply at least
1024 pixels per side. The cooker blends its edges into the scanned
moss, adds shallow relief under the petals, and derives the lip normals
from the combined height. It uses the same material slots and mip chain.

On the near grid, clusters of taller grass favour raised turf. Shorter
leaves grow at their margins. Displacement and sprite placement share the
same field, and all roots interpolate the actual refined triangles.
The shore slope distinguishes sea cliffs from flat pasture at the same
altitude. The same sprite budget covers both.

For larger rocks, tree stumps and logs, put verified `Aset_rock_granite_*_LOD3`,
`Aset_wood_stump_*_LOD3` and `Aset_wood_log_*_LOD3` source meshes
in `scans/thicket` before running `island_prototypes.py` in Blender.
The optional `prototypes/thicket` cache feeds the timber and granite rules.
Windthrow stays in the shaded understory. Trains of granite follow the
open pasture and upper lake shores. Each rock is tested against canopy
density, sand, slope, water, snow and the protected route at its final
position. Its mossy foot rests below grade, with no skirt. These meshes
go through the normal scene LOD and meshlet build.

Small granite scans in `ground/turf/stones/Aset_rock_granite_*.npz`
also supply fine gravel in the exposed gaps. Use the same normalized
prototype cache as for the bank scans. Rebuild the graph with
`island_ground_assets.py -- <library> --scree-only` in Blender to use
the first sorted scan for the larger chip. Blender reduces just the
inline scatter mesh to fit the 32-triangle procedural limit. The regular
scene import still builds its own LODs and meshlets from source geometry.
Keep the generated graph in the local library with the scans.
For detail meshes with a terrain material, the graph compiler blends
normals at shared indices where adjacent faces meet at less than 60°.
Split indices preserve sharp edges. The terrain shader projects the
material's colour, roughness, normal and occlusion onto those meshes.

The optional `prototypes/ford/Aset_rock_granite_*.npz` scans have two
roles. The island cook groups the larger stones along the flow in wet,
gently sloping shallows. It rasterizes their top surfaces into the two
existing gravel textures for the smallest pebbles. The height, slope,
mineral tint, roughness and cavity maps share one wrapped footprint.
Meshoptimizer builds LODs and meshlets for the actual rocks. If the
library also has branch scans under `prototypes/thicket/`, the cook
places a separate layer of washed wood on gently sloping shelves above
the local waterline. The branch and stone patterns have independent
random seeds. Project assets stay local to the scan library.

On steep reaches the cook raises ribs of bedrock relative to the actual
TRV1 triangles, leaving a winding chute open. A grade of 9% starts the
transition and 16.2% gives the full relief. The optional volcanic scans
in `prototypes/rapid/Aset_rock_volcanic_*.npz` form groups of broken rock
on the ribs. The outer bank test keeps stems and stranded branches off
these islands. Thin granite shelves come from a separate optional set
at `prototypes/ledge/Aset_rock_granite_*.npz`. Each cross section looks
for the highest exposed part of a rib before placing the shelf and its
broken edges. A thicker base carries the underside into the bedrock on
convex ridges. A monotone vertical remap preserves the crown and UV
seams. The cook checks open boundaries at both ends and three points
along each edge. If a shelf would overhang the bed at a cut edge, the
shelf sinks until the highest of those samples has 22 cm of cover.

To use the original granite material on a shelf, put its single-surface
`Aset_rock_granite_*_LOD0.fbx` in `verified/ledge/painted` before the Blender
step. Keep each scan's Albedo, Roughness and OpenGL Normal_LOD0 JPEGs
in one `scans/<id>` directory, with a matching prefix and resolution.
The Cavity map is optional. Use a separate staging folder for the Blender
output so a missing channel fails before the shelf enters the library.

```powershell
blender --background --factory-startup --disable-autoexec --python tools/island_prototypes.py -- <folder>/verified <folder>/sources <folder>/staging
python tools/island_wayside.py --ledges --source <folder>/staging/ledge/painted --scans <folder>/scans --library <folder>
```

The staging step preserves the UV islands and normalizes filtered tangent
normals. Colour and normals use 2048 × 2048 maps. Roughness uses 1024 × 1024.
A matched scan takes the same slot as its projected equivalent, so
upgrading one source keeps the other rock choices stable. Meshoptimizer
builds the runtime LODs and meshlets from the new top level.

A low rock exposed to spray uses a darker, smoother material variant.
The cook tests the final pivot and four tilted flanks against the actual
river triangles. A gap under 1.15 m at any sample selects the wet finish
for that instance. This approximates the splash zone over the entire
rock. The two finishes reference the same three textures. Both the
granite shelves and the volcanic fragments use this test.

For smaller river stones, put single-surface `Aset_rock_*_S_*_LOD0.fbx`
scans in `verified/wash/painted` before the same Blender step. Keep the
matching textures in `scans/<id>`. The staging step records each scan's
longest dimension in metres so placement can prefer similar-sized rocks.
Use the same library as the ledges.

```powershell
python tools/island_wayside.py --cobbles --source <folder>/staging/wash/painted --scans <folder>/scans --library <folder>
```

These stones use 1024 × 1024 colour and normal maps and 512 × 512
roughness. The site coordinates determine the choice and size of each
stone. Enlargement stops at 1.86 times the measured size. Small shoal
rocks and lakeshore fragments settle against the local bed without a
skirt. The placement rule lists the wet and dry variants actually used
by its own instances. A stone may be wet throughout the lake and still
appear dry along a river.

Along a fast reach, an exposed stone can shelter a short trail of
gravel. The cook measures the water slope from four neighbours on the
river triangles. It skips still pools and sites without continuous
water samples. The coarser fragments sit next to the stone and the
smaller chips spread out downstream. Each deposit uses one transform
from a set of twelve shared meshes. The cook checks the bed at each
chip centre and rejects steep cuts, sand and the rolling course.

On the rapid inlets, a dry rib between two wet arms has a second shore
facing away from the main channel. The cook follows this crossing with
smaller slabs and broken rock. Gravel collects at the foot and on the
opposite bank. High, shallow pockets can support a tuft. The quiet lake
reaches keep their original bed and meadow response.

At steep bends, a heightfield alone leaves a smooth mound between
the wet arms. The cook fits jointed bedrock to this mound. Each shelf
follows the local slope and sinks around its outer edges and beneath
the active channel. Fracture spacing stays in metres across differently
sized shelves. UVs follow the drop over the lip to limit stretching.

On the banks above the rapids, the first groups of grass and heather
occupy benches 1.85 to 5.3 m above the local water, with a grade below
0.82. The cook thins close neighbours within these groups. Farther up
the bank, taller grass reaches 14 m above the water and patchy shrubs
reach 16 m. The cook excludes sand, the descent corridor and large rock
footprints. The river grass uses the meadow atlas with darker lower leaves
and taller, pale seed heads. Lake tufts keep their original colour.

On steep reaches the surface blends the ground scan and moss back in
above the splash zone. Relief on nearby gravel reaches 5.6 cm and fades
to 3.2 cm with the projected footprint. The shared material function
applies the same relief in the colour and normal passes.

For the wayside scans, put each converted LOD0 mesh under
`<folder>/staging/wayside/painted`. Keep one Albedo JPEG per scan in
`<folder>/scans/<id>`. The OpenGL Normal_LOD0, Roughness, Cavity and
Displacement maps must share its full prefix, including the resolution.
If Normal_LOD0 is missing, the tool derives a normal from the available
height or colour data. Use a separate input directory for the ledges.

```powershell
python tools/island_wayside.py --source <folder>/staging/wayside --scans <folder>/scans --library <folder>
```

With the wayside scan set staged, the cook uses matched volcanic and
granite atlases on bank blocks at least 4 m across beside grades of 9%
or more. The nearest reach decides eligibility, including level reaches
where two stretches meet. The scan choice is stable at a given location.

For exposed rock beside a path, add a `crag` entry to its `landmarks`
array. A row such as `["crag", 37, -9, 7, 0.8, -0.4, "jointed_rock"]`
places a seven-metre-wide outcrop on the left at station 37 m. The
height ratio of 0.8 gives a nominal 5.6 m of exposed rock. The last
number rotates the strike by -0.4 radians relative to the path.
Supply a tiling material in the library under the final key. A mesh
atlas with unrelated UV islands would repeat seams across the face.
The generator seats the base on the sampled bed, cuts the cap and adds
weathering to large faces. The cook uses the same importer, meshlet
and LOD paths as the other static rock meshes. Inside a tight bend,
a landmark too close to either stretch of trail is skipped.

For matching smaller outcrops, run the Blender step on a separate set
in `verified/bank/painted`. Keep the original LOD0 UVs, native normal,
albedo and roughness together. Stage the resulting meshes with

```powershell
python tools/island_wayside.py --banks --source <folder>/staging/bank/painted --scans <folder>/scans --library <folder>
```

A bank stone under 4 m receives the detailed version only when its
original scan name matches up to the LOD suffix. This leaves the large
outcrops and lake sites stable. The cook uses the signed triangle areas
to turn a side opening toward the slope. It then samples the open edges
against the final ground and buries them before generating any contacts.
Small and medium bank scans use 1024 × 1024 colour and normal maps
with 512 × 512 roughness. Larger scans use 2048 × 2048 and 1024 × 1024
respectively. Use site dimensions for uncalibrated OBJ scans.

On open slopes above the rapids, the cook draws from the granite
`X` scans for bedrock ribs and the `M` scans for loose blocks. The
shape follows the local slope. Neighbouring ribs share a fracture
direction. A thin cliff scan can have a cut edge nearly as high as its
crest after rotation. Roll this edge into the slope before seating
the instance. Check both the buried boundary and the exposed crown.
Checking the boundary alone can leave a whole ledge underground.
These small meshes keep their own UVs and need no terrain skirts.

The fast inlets above the lakes also have their own gravel clusters.
Their buried bases and stone tints are independent of the shore and road
gravel. Finer chips use the GPU scatter on the current terrain surface.
The [world effects graph](world_effects.md) emits lit spray at nearby
crests without placing individual emitters in the scene.

For large mesh instances, a pivot can be tens of metres from the
visible rock face. The texture streamer compares the pivot distance
with the distance to the near side of the transformed bounding sphere,
in radii. It keeps the closer demand per material. The CPU caches
the transformed bounds and refreshes changed slots before GPU
publication. This preserves close detail without a global mip bias.

The automatic sea reflection can skip a capture behind a continuous
ridge above the camera. A bounded walk checks terrain blocks across the
view, including the shoreline filter margin. The capture stays active
when a possible sea surface, the map edge or the search limit is reached.
Explicit reflection planes and the water draws are unchanged.

Nearby rapids share a grid of 192 quads across the stream and 64 along
it in the terrain index buffer. On a 330 m wide river, vertices across
the flow are about 1.72 m apart.
The depth and colour passes select the same contiguous runs. The grid
subdivides the original ribbon triangles along their existing diagonal.
Wave displacement falls off from 78 to 160 m, inside the 180 m selection
margin. The shader uses the same crest shape for foam, with an upstream
height sample to extend wakes beyond shallow ledges. This approximates a
flowing surface. Physics and waterline masks use the undisturbed level,
and individual wave motion is excluded from motion vectors.

Parallax and normal maps retain finer features between vertices.
At the waterline the fine mesh can rise up to 14 cm. The displacement
stays positive there so a block culled as dry cannot open a hole. Open
coastal banks use the verge sprites. Sheltered inlets retain marsh
vegetation, and steeper slopes exclude upright sedges.

With a scan library, [the dune pass](../tools/island_dunes.py) shapes
exposed sand in the source heightfield before the ground is quantized.
It preserves the rolling course and river clearings. The bed stays
unchanged within two metres of sea level. The wind bends the main crests
at a nominal wavelength of 74 m. Smaller ridges use the refined mesh
and a 3.2 m tile with matched normal, displacement and roughness.
For short shadow rays, the shader interpolates the four bed heights
in floating point. A single R16 step on this island is about 7.8 cm,
enough to shadow a 15 cm ray at sunset.

Use the Blender prototype converter with separate input folders for
two optional groups. Write stone scans to `prototypes/strand/shelf/`
and log scans to `prototypes/strand/wrack/`. Check exposed stone backs
with the repair command above before populating. Buried shelves favour
troughs. Logs follow the tide line near ocean cells connected to the
map boundary. The exposed headlands also have clusters of shorter
stranded logs and fragments behind angular storm blocks. Check both
ends of a long log against the sand and tree masks. Neither group
needs skirts.

Near sea level the beach graph uses pairs of rounded stones. One lane
keeps the original sparse placement. Extra candidates on sandy cells
intersect the high tide contour of their parent terrain triangle.
The correction includes the local height of the bumpy bed. Scatter
then evaluates the same displaced fine triangle as the ground, including
wheel ruts and footprints. The gravel texture carries the line beyond
the mesh fade. A shallow coat on the lower sand reflects the sky
through gaps between exposed grains. For the extended plant atlas,
the default island scatter graph adds a small heath weight to enable
dry tufts. The two-clump grass scan also supplies a windblown verge sprite.
Existing graph edits take precedence.

For a drier grass silhouette, the Blender ground asset script renders
two clumps of marram to `ground/marram.png`. The optional 1024 × 512
RGBA sheet replaces the two upper verge cells in the expanded atlas.
The lower cells keep the scanned tuft and flower. Both new clumps share
the existing crossed cards and coverage-preserving mip chain. Dry leaves
curve along the ground at the base of each clump. Their ribbon width is
measured across the local tangent so horizontal leaves stay visible.
Use `--marram-only` after the library path to refresh this sheet while
leaving meadow sprites and the scatter graph intact. The dry
heath mask excludes the flower, meadow, fern and wetland cells.
On dry sand, the displaced mesh and the grass shader use the same
two noise fields. Wind deposits sand around the roots and taller
tufts favour those pockets. The cards narrow towards the ground.
For the two marram variants the foot is buried by 3.6% of plant
height and the wind-bent leaf skirt follows the slope. On the raised
sand, small crests use the same wind direction as the coarse dune
relief. Their steeper lee edge fades before the base wave as distance
increases. The beach scatter graph reuses its masked sites above
the storm berm for patches of small, pale stones between hummocks.
Both settings depend on the painted heath, and wet sand keeps the
separate tidal bars. Setting `shoreBoost` to zero disables both
tidal and dry stone deposits from this rule.
Neither the number of candidate sites nor the draw count increases.

The island with the scarp material uses `DUNE_OUTCROPS` in
`island_dunes.py` to expose bedrock on the two ridges above Windward
Strand. The cook tests the slope and altitude against sea level, then
samples the exposed footprint at 35 points. The existing headland mesh
uses the terrain itself to bury the edges. Its surface height also
filters buried shoreline props.

Add wind-exposed dune stone by placing selected
`Aset_rock_*.npz` scans in `prototypes/strand/pavement/`. The cooker uses
the same surface in two ways. With the shelf set present, the windward
side of a shelf can collect half-buried companion rocks. The tool samples
the rotated mesh against the sloping terrain and skips fragments too thin
to stay embedded as the fine ground displaces. This placement stream
uses the heath ecotope and leaves the parent shapes and locations intact.
No companion rock gets a contact skirt.

For smaller fragments the cooker projects each stone's upper surface
into the troughs of the sand material. The five material channels share
the same footprints. Two overlapping sets of wind ripples split and
merge in the 3.2 m tile. The generated height gradients wrap at both
edges. A low crest can cover part of a stone even across a tile seam.
The packed textures use the existing terrain material slots. In the
lit pass four taps along the projected sunlight estimate how much of
the direct beam reaches the parallax hit. They cover 6.25 to 50 mm
and fade with the sand layer, wetness, rock and snow.

For scanned sand, supply three tileable square material sets under
`ground/sand`. Use a pale sand about 88 cm wide in `crest`, a coarser
one-metre patch in `lag` and a 25 cm patch in `fines`. Each needs
`Albedo.jpg`, `Normal.jpg` (OpenGL), `Roughness.jpg`, `Displacement.jpg`
and `AO.jpg`. Record provenance in `ground/sand/credits.txt`. The cook
filters these to 4, 3 and 13 complete repeats respectively across
3.2 m. The grains collect in irregular patches below wind crests.
The grain layers share the existing sand textures and mips. Omit
the sand directory to use the original ripples alone.

To retain the ripple shape and add finer mineral and shell detail,
start with a TSF6 pack whose sand is still 1024 pixels wide. Generate
the two 2048-pixel maps before the next surface cook.

```powershell
python tools/island_sand_detail.py --surfaces terrain/surfaces.bin --sand ground/sand --output ground/detail/sand_03.npz
```

The next cook picks up this pair from the same material library.
The new pair costs 24 MiB more before mips and 32 MiB more with mips.
Keep the original input around to regenerate it. Wetness comes from
the water level, terrain shape and weather at runtime.

For broken granite around sea cliffs, convert a separate LOD4 granite
scan with the prototype tool into `prototypes/fracture/`. The first
`Aset_rock_granite_*.npz` in sorted order supplies eight pieces. The
cooker instances 16 shared patches around the sloping cross sections
of coastal boulders. It tests each fragment centre against sand, sea,
the descent route and the fitted ground plane. Small fragments have
no skirts. A change to this optional library leaves parent boulders
and their variants in place.

The [Windward Strand headlands](highlands_biomes.md#windward-strand)
use the shelf or wrack set with the jointed material in `sources/scarp`.
Edit `WINDWARD_HEADLANDS` to move an exposure or change its size.
At cook time, the headlands share a height query that follows the
shorter diagonal of each rock quad and keeps the upper face wherever
outcrops overlap. The query also checks older props. A stone or log
buried by more than 14 cm at every vertex drops out of the placement list.

Painted shore scans supply the larger fallen blocks. The cook prefers
volcanic rock. It checks each open rim against the sloping beach, then
retains a block only if part of the crest clears the displaced ground
and the adjoining wall. The smaller fragments reuse the dry scree
patches from the lake gravel set. They follow stretches of exposed
rock where the merged surface crosses the sand. The cook fits each
patch to its underlying slope and leaves gaps between the deposits.
Each deposit gives larger pieces priority and leaves space around
their centres. The spacing pass skips pieces that were already ruled
out, so they cannot suppress a third piece farther down the beach.
These checks run during placement and add no per-frame height queries.

The strand uses a separate colour map for each washed log. The cook
removes the green cast from mossy inland bark and softens highlights
on pale fibres. The dry crown and damp base share the normal map and
roughness of the woodland scan. Reusing the same timber along a road
preserves the original colour there.

The `cliff_side` displacement PNG enables the coastal basalt material.
Supply the complete PNG sets from step 2 for both `cliff_side` and
`lichen_rock`. A single mask blends colour, roughness and normal detail
into a 2048-square material. The terrain overview stores a coarse sky
visibility estimate on low slopes from eight directions at four scales.

The planar terrain pass reads the painted overview and attenuates
sunlight under clouds. It estimates the distance from the reflected
terrain to the receiver using the oblique near plane. The water pass
handles the remaining distance from the receiver to the eye. Rough
seas spread the existing seven mirror samples across both screen axes.

With the default 3 cm thickness, terrain contact shadows limit their
projected step to one visibility texel near the eye. Short rays accumulate blocked length relative to the contact
thickness, so four taps through a single thin stalk no longer imply an
opaque shadow. Depth gathers that straddle a cutout receive less weight
when the four depths depart from a plane. The regular opaque scene path
retains its fixed world-space step.

For larger plants, increasing `TOURMALINE_CONTACT_SHADOWS_THICKNESS`
from 0.055 to 0.16 m gradually enables a wider terrain footprint.
Near the camera this path tests each of the four existing depth taps
separately before averaging coverage. A stem stays translucent while
overlapping blades can cast a denser shadow. The maximum stride grows
to 2.4 visibility texels and returns to the thin setting between 8 and
16 m of view depth. The depth ceiling still uses the configured value.
Only visible cutouts can contribute to these short screen-space shadows.

Each crossed grass sprite replaces roughly six individual blade sites.
The draw already accounts for that reduction. The vertex shader packs
the remaining sites into a continuous sequence and jitters its sparse
prefix more strongly to break up rows. Distance changes the number of
batches, keeping the surviving roots fixed on the current terrain mesh.

### Graded roads and clearings

Pass `--roads path/to/network.json` to `tools/forest_descent.py` with
`--library` and the waterways enabled. Roads are part of the cooked
terrain. Playback uses the ordinary package without additional flags.
On the 40 km island each point is a world-space XYZ triple in metres,
including the designed height. A short example follows.

```json
{
  "routes": [
    {
      "width": 5.4,
      "wheelTracks": 0.9,
      "points": [[-7744, 544, -4109], [-7729, 543, -4103], [-7700, 541, -4088]]
    }
  ],
  "pads": [
    {"center": [-7695, 541.3, -4085], "radius": 10.6}
  ]
}
```

Open splines use the uniform Catmull-Rom basis from
`Engine/Asset/spline.h`. Width is the full travelled width (2 to 12 m).
Set `wheelTracks` between 0 for a footpath and 1 for two worn wheel
paths. Clearings have a radius of 2 to 30 m. Give intersecting paths
compatible grades. The author supplies the route and controls vertical
clearance over water. The cooker rejects routes through the protected
descent corridor. Check the actual finished grade on the terrain.
The contact mesh, bump field and grade at a junction can all differ
from a spline's centreline.

For a trail camp, set `campYawDeg` on a pad at least 9.5 m in radius.
Zero faces the entrance towards +Z. Positive angles turn towards +X.
Align this axis with the arriving trail. The central 3.6 m stays clear of
camp meshes. Check intersecting roads and the final ground height at the
tent before baking. Omit the heading to leave the pad empty.

The camp tool fits its props to the near terrain, adds a broken margin of
heath, rock and grass and reuses the ordinary road atlas for worn soil.
The canvas, bedrolls, timber and hearth are static meshes. They contribute
to static reflections and have no gameplay or fire simulation. The optional
`sources/qklp2op` directory supplies birch boards with the same `Diffuse.png`,
`nor_gl.png` and `Rough.png` channels as the other prepared scan materials.
Without it the tool reuses the camp's bark material.

Earthworks change the source heightfield before its final quantisation.
The same route clears canopy and static dressing. TSF5 extends the
riparian surface data with one 1024 px soil tile and a sparse RG8 atlas.
The first 192 rows index 64 m world pages. Each 64 by 64 texel page
includes a one-texel guard band and stores distance to the centreline
and wheel wear. The same address lookup drives the surface, cutout
cover and near relief. The planar mirror uses a simpler averaged colour.
A missing page preserves the original surface. To replace the default
soil, supply tileable `Albedo.jpg`, `Cavity.jpg` and `Roughness.jpg` in
`ground/road/` in the scan library. `source.txt` records attribution.
The cooker derives a wrapped fine normal from cavity and luminance.

### Rock scale and texture density

Use a measured scan close to the intended size. A 23 cm stone enlarged to
4.72 m can still have enough source pixels for a distant shot. The rounding
of its edges and spacing of its cracks give away its original size. Check
the raw extent against the vendor measurements before normalizing the mesh,
especially when the FBX unit declaration and measured bounds disagree.

For a large broken face, use a [metric rock sheet](rock_sheet.md).
Set its repeat distance from the scan before tracing runoff or placing
chips at the base. Check at least one steep side and one flat ledge.

After population, inspect the island glTF from a survey camera. Supply the
same world-space eye and vertical field of view used for the capture.

```powershell
python tools/island_texels.py "$world/content/models/Island/Island.gltf" --eye -527.27 664.34 -10086.43 --vfov 67 --radius 35
```

The audit reads the flat island exporter layout and both texture axes. For
each triangle it reports the weakest direction in texels per metre, weighted
by the area of the triangle after scaling. A 4:1 stretch flags a face for
inspection. Check the tenth percentile as well as the median. Back faces
and buried faces count by default. Pass `--terrain "$world/terrain"` to
skip triangles with all three corners at or below the near terrain.
This estimates exposed area. An intervening rock or a back face may
still hide a triangle. The nearest vertex range gives an approximate
central screen demand and can overestimate the distance to large faces.

At a 67 degree vertical field of view the centre of a 2880 by 1620 frame
needs about 1224 pixels per metre divided by depth in metres. At 2 m, 5 m
and 20 m that gives roughly 612, 245 and 61 pixels per metre respectively.
Use the actual render height with `--render-height` for other settings.
This is a sampling guide for the 3840 by 2160 presentation target on PS5
and PS5 Pro. Timing and actual scaler behaviour require device captures.

Allow for streaming. Every level dropped halves the available linear density.
Inspect a cold entry and a settled shot with `TOURMALINE_TEXSTREAM_TRACE`
enabled. A 2048 px image resident at 512 px delivers one quarter of the
listed density. If the surface fails at walking distance, check UV waste,
scale and the normal map before allocating a larger atlas. Prefer separate
repeatable rock grain over a single enlarged atlas for long cliff faces.

### Scan LOD settings

For the scan library, set `TOURMALINE_SHADOW_LODBUDGET=0.5` when running
the demo to match the reflection bake. The standalone `Import` tool accepts
`--lod-ratios` (decreasing fractions of the original triangle count) and
`--lod-error` (a fraction of mesh extent). The island requests two additional
distant levels at 6.5% and 2.5% with a 0.045 simplification limit. Actual
triangle counts depend on seams and shape. The main view still selects by
projected error. The tighter shadow budget prevents a coarse caster from
darkening exposed facets on the full-resolution scan.

The offline scatter draws individual families before testing the masks.
It gives each accepted position a stable variant and node label keyed by
family and XZ, so a change to one lake does not reshuffle distant forests.
Changing the prototype palette can still change which model a site uses.
The first cook with position keys replaces the old sequential labels.
The scatter samples slope,
distance to the protected run, water level and the final strand weight at
each jittered plant position. The shoreline, tree line and valley masks
span tile boundaries. The canopy and ground-cover graphs still scatter
on the GPU. The CPU stages the larger rocks, driftwood, ferns, grass
accents and shrubs as instances of shared meshes. Their placement
collections register the assets in the intersected tiles.

Above the snow line, the optional alpine set seats outcrops across the
slope and places fragments along their flanks. Open wall scans receive
a tapered back. Snow cover is baked into the scan UVs from ledge normals,
surface relief and exposure. It stays fixed as the weather changes.
The ground shader handles wind-shaped drifts and tracks separately.
The optional cornice layer adds short fans of fractured stone to the
ends of outcrops at least 4 m across. Each fragment samples the local
slope and elevation independently. Its radius stays outside the 42 m
buffer around the descent. These small fragments use the same import,
LOD and meshlet pipeline as the rest of the island. With both cornice
families present, the cooker omits static chips and spalls shorter than
39 cm so the wind-shaped snow cannot swallow them or leave them floating.
Run `island_ground_assets.py -- <library> --scree-only` again in Blender
after preparing the prototypes. This extends the smaller paired stones
to the alpine ecotope. The GPU seats them on the displaced triangles
while keeping the larger ground scatter below the snow.

The cooker intersects each placed rock with the static near terrain after
rotation, scaling and burial. Below the snow line,
only exposed rocks with a buried section at least 12 m across get a
three-ring contact mesh following the local heightfield. The cooker
splits edges longer than six metres and offsets the outer rim along the
outward edge normals. The rim penetrates the terrain. Texture coordinates
follow the 3D perimeter and the slope across the ring. An integer repeat
count closes the seam. Contacts share a stone material and batch by
kilometre tile. They are static visual geometry and
do not modify rolling physics. The generated credits list local mesh
identifiers separately from the replacement materials.

The GPU reflection sweep includes static dressing, terrain, water and
procedural vegetation. For rendered RCF2 inputs the cooker fingerprints
the face data and the whole scene once. CPU-traced captures still record
the one-metre cells reached by rays. Re-render the source faces after
terrain, weather or placement changes. Use `--skip-probes` for iteration.

The island bake covers 23 stations along the descent. Add a
`reflectionProbes` array to the source `zones.json` for locations away
from the course. Each row gives the world position in metres and the
outer radius, including the fade. Place the centre above the ground
and clear of geometry. The combined limit is 64 probes. Each probe
uses the same ten sun positions and 128 × 128 faces.

```json
{"reflectionProbes": [{"position": [-7695, 545, -4085], "radius": 120}]}
```

### World Machine erosion on a graded island

Make a seed from the same **base** and **roads** as the woodland cook.
The seed includes the three carved catchments and road grades. The export
writes its temporary water mesh outside the source project. Skip the roads
argument in both commands for an island without roads.

```powershell
python tools/island_erosion.py --base <SnowDescent> --roads <routes.json> --out <Seed.png>
```

Connect **File Input → Erosion → Height Output** in World Machine. Map the
seed over 40 × 40 km and keep linear, full-range 16-bit heights and the same
row order. The source covers −512 to 4608 m. A 5120 m vertical span with
the same normalised zero and no automatic rescaling preserves that mapping.
Export a 4096 × 4096 grayscale PNG to a separate file. Professional users
can automate the graph with a [World Machine build script](https://help.world-machine.com/topic/world-machine-professional-edition-addendum/).
Keep both heightfields alongside the local project. Reusing the same
eroded output keeps unrelated slopes stable. Even a small change to
the seed can alter drainage outside the edited area. The west inlet's
local side channel is sculpted by `island_waters.finish_bed` after the
erosion transfer. Edits to that final cut alone need no new export.

For a first pass around the western lake, restrict the result to a 3300 m
radius. Repeat `--erosion-region X Z RADIUS` to include additional catchments
from the same build. The cook combines the circles before feathering their
outer boundary. A gully crossing an overlap therefore gets one cut without
a seam between regions. Omit the option for the whole island.

```powershell
python tools/forest_descent.py --base <SnowDescent> --forest <ForestCanopy> --bin out/build/x64-Release --library <folder> --roads <routes.json> --wm-erosion <Seed.png> <Eroded.png> --erosion-region -7600 -3330 3300 --out <HighlandsEroded>
```

The cook checks the seed against the graded bed sample for sample. It uses
a coarse correlation check to catch flipped or unrelated exports. This
check cannot establish which graph produced the file. Re-export both files
after changing banks, cuts or the source terrain.

The filter removes long-distance height changes from the erosion delta. It
keeps 51% of the detail below the 52 m smoothing scale and 16% of the band
between the 52 m and 192 m scales, then smoothly limits the change to 14 m.
It leaves the road and river exclusion masks, a 135 m buffer around the
descent and the lowest 12 m above sea level untouched. The transition starts
two height samples beyond those protected areas and fades in over 130 m.
Canopy slopes, ground contacts, small dune and meadow shapes and the probe
bake all use the revised terrain. Erosion runs during authoring only.

### Clear air over inland water

On the scanned island the lake basins have local clearings in the haze.
The generator takes the level sections of each river and writes
`weather.clearAirZones` into `world.effects`. A project can supply its own
array or set it to `[]` to keep uniform visibility. Each ellipsoid uses
a world-space centre and three positive radii in metres.

```json
{
  "center": [-7760, 494, -3190],
  "radii": [1688, 400, 959],
  "fogScale": 0.128,
  "aerialScale": 0.026
}
```

`fogScale` multiplies the camera's ecotope volumetric fog density.
`aerialScale` multiplies distant atmospheric optical depth. Both are in
[0, 1]. Each reaches its authored value within 68% of the radius and
blends smoothly to one at the boundary. Overlapping zones take the lower
value for each control. A heavy storm restores the full haze. The world
distance, temperature lapse rate, and height scale stay unchanged.
A probe samples the zone at its own position.

### Western lake outcrops

The western escarpment combines a ribbon of eroded ground with a series
of broken shoulders. The larger spurs follow the grade of the valley wall.
Their foot and crest already run below the sampled terrain, so only their
intersection with the ground seeds the rockfall. Extra gravel skirts on
these spurs create a pale line across the cliff. Large isolated scan
meshes still get their fitted skirts.

For the additional rock surface, stage one matching set of
`*_Albedo.jpg`, `*_Normal.jpg`, `*_AO.jpg` and `*_Roughness.jpg` under
`sources/scarp` in the local library. Use a square, tileable, one-metre
scan with OpenGL normals. The material cooker builds a 32 m repeat
containing the metre-scale detail, wider fractures, weathered colour and
cavity shading. Missing sets fall back to the existing rock materials when
the directory is absent. The mesh goes through the same LOD and meshlet
cook as the other placements.

### Human scale reference for island studies

For a separate reference build, pass `--scale-reference markers.json`
to `tools/forest_descent.py`. Use a fresh output directory and
`--skip-probes` for these shots. Each row orients a 1.78 m cutout toward
a planned camera. Positions are world X and Z in metres.

```json
[{"footXZ": [-7668.565, -3904.002], "cameraXZ": [-7667.63, -3908.28]}]
```

The unlit cutout has a thin inner keyline for dark backgrounds. It casts
no shadow and receives no contact shadow. It remains depth tested.
The two triangles stand upright on the near terrain, with the pivot
between the soles. Pick dry ground away from vegetation. If the soles
differ in height by more than 6 cm, the cook tries progressively larger
turns in both directions up to 22.5 degrees. It rejects the position if
no stance meets the limit. The pose stays fixed when the camera moves. Capture the marked view before
making an AI study. Use the same camera without the option to compare
the result against the playable map. The reflection sweep excludes the
reference cards.
