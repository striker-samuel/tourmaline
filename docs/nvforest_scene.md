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
The 1,024 world masks map rock and road to heath, wetness to wetland,
and the combined planting signal to density. The remaining weight is meadow.
Tourmaline supplies the ground materials and relief. Sun, fog and exposure
approximate the morning view.

Placement is deterministic and follows the three source density fields.
Large trees cover the map. The medium, small and groundcover radii are
680, 195 and 80 metres around the original camera. The converter groups
masked cards into spatial meshes, with extra depth slices within 100 metres.
Pines within 60 metres use simplified wood meshes and individually oriented
twig cards. Rocks, grass, fallen branches, ferns, nettles and sprouts near
the entry use source glTF geometry.

These distances are fixed at import. Moving the camera or painting density
does not regenerate the forest. Close views away from the entry can reveal
flat silhouettes. The project omits the aircraft, audio, animation, dynamic
lights and the sample's custom renderer.
