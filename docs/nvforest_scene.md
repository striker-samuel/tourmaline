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

To create a separate island, point the converter at a local rolling-ball
SnowDescent source project with its original 40 km terrain, 31 rolling
bodies, `zones.msgpack` and Descent.statemachine. Install `msgpack` with
`python -m pip install msgpack`. For an older source project, run
`python tools/level_zones.py out/perf/SnowDescent/zones.json` once to
create the binary map alongside the original. Choose an unused destination.

```powershell
python tools/forest_descent.py --base out/perf/SnowDescent --forest $project --out out/perf/ForestDescent --bin $bin
$island = (Resolve-Path out/perf/ForestDescent).Path
if (!$env:TOURMALINE_PIPELINE_CACHE_DIR) {
    $env:TOURMALINE_PIPELINE_CACHE_DIR = "$island/.pipeline-cache"
}
$env:TOURMALINE_FOREST_DESCENT = "$island/zones.msgpack"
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
./App.exe --pak "$island/ForestDescent.pak" --with=terrain --no-dlss
Pop-Location
```

Add `--descent-500` to the App command to stress the CPU on the same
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
above and start the interactive App with the following options.

```powershell
$env:TOURMALINE_DESCENT_START = "0"
$env:TOURMALINE_STATS_HUD = "1" # Start with the Ctrl+T overlay visible.
$env:TOURMALINE_SSR = "1"
$env:TOURMALINE_CONTACT_SHADOWS_STEPS = "24"
Push-Location $bin
./App.exe --pak "$island/ForestDescent.pak" --no-dlss --descent-500 --fullscreen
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

With terrain enabled, screen-space sun contacts march the terrain prepass
before procedural placement adds any vegetation to depth. Only the terrain
samples that visibility. Trees retain directional shadow maps. Hardware
sun rays and the contact debug view use their own full-scene paths.
