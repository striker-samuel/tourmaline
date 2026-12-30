# GPUScene hierarchical geometry LOD: phase 1 reference selector

This PR adds a device-free HLOD node ABI, validation and selection oracle.
It does **not** hook raster ownership, change the existing GPUScene LOD
shader, or claim a complete production HLOD implementation.

## Selection invariants
- Single rooted forward-only tree; contiguous child ranges, no repeated
  children/orphans, max depth 64, monotonically nonincreasing geometric error.
- Mesh-local conservative bounds/error; transform the camera to mesh local
  coordinates and pass a conservative instance scale.
- Select a resident parent when its projected error is within pixel budget;
  otherwise descend; if any descendant is unavailable, roll back the complete
  child result and use a resident parent proxy.
- No resident covering proxy => MissingGeometry and no partial output.
- Capacity and invalid topology/view also produce no output.
- Logical geometry IDs must later resolve to flight-safe physical pages.

## Remaining production integration
1. Cook parent proxy meshes and a hierarchy with verified geometric coverage.
2. Publish generational node records and per-flight geometry-page residency.
3. Add compute traversal between GPUScene instance culling and submesh work
   generation, producing selected meshlet jobs with material/PSO identity.
4. Bind selected jobs to existing GPUScene task/mesh raster and indexed
   fallback; preserve no-double-draw ownership and temporal/Hi-Z behavior.
5. Add real Vulkan screenshots, missing-page tests, sparse refinement,
   shadow-view tests, synchronization and GPU perf comparisons.

The CPU tests are a reference oracle only, not proof of GPU parity.

## Packed Bistro benchmark

The original offline benchmark fixes detail around the world origin at cook time.
The CPU reference selector above remains independent. Moving far away from
the origin exposes simplified geometry up close.

### Layout

`tools/tour_grid.py --layout bistro` uses the Bistro glTF's original pivot and
metre scale. A square tile repeats along **(154, −55)** and **(55, 154)** in XZ.
Positive yaw turns about the source's Y axis.

| Row, column | X (m) | Z (m) | Yaw |
| --- | ---: | ---: | ---: |
| 0, 0 | 0 | 0 | 0° |
| 0, 1 | 77 | −38 | 270° |
| 1, 0 | 38 | 77 | 90° |
| 1, 1 | 115 | 39 | 180° |

The four footprints share 26,741 m², or 6,685.25 m² per block. This fits
15.75% more blocks per unit area than the earlier 7,738 m² tile.
The original source counts once at the origin. Explicit row and column
counts must both be even. Rectangular mode retains its extra root and spacing.

The fit was computed offline. The source AABB spans about 109.06 × 115.28 m
in XZ, with a half-diagonal of 79.35 m. To allow for its irregular shoreline,
we projected the transformed source triangles and exterior onto a 0.25 m grid.
We repeated the projection for triangles reaching above 1.5 m. We varied starting
orientation, offset and yaw order in squares initially about 2.3124 or π times
the longer side. We relaxed the points and basis against the overlap fields of
adjacent repeats, then searched nearby integer coordinates. The generator
replays the fitted tile exactly, with no numerical solver or random seed at cook time.

The sum of pairwise intersections per block was 116.9 m² (2.32% of its sampled
footprint) and 3.1 m² (0.10%) on the upper mask. These are projected overlaps
for the original block and regular exterior. Small intersections are deliberate.
Check seams again after changing the source. These figures do not certify
collision clearance, road connectivity or the coarser distant mesh.

### Workloads

`--span-km 30` includes pivots in [−15000, 15000) metres on each world axis.
Meshes can extend past the crop. Both 30 km scenes have 134,647 blocks in a
900 km² square. A 100 m radius keeps five complete blocks, including the root.

| Scenario | Project | Individual exteriors | Distant 4 × 4 groups | Mesh slots |
| --- | --- | ---: | ---: | ---: |
| `bistro-tight32` | BistroTight32 | 1,019 | 0 | 15,564 |
| `bistro-30km` | Bistro30km | 134,642 | 0 | 149,187 |
| `bistro-30km-grouped` | Bistro30kmFar | 5,506 | 8,071 | 28,122 |

The individual exterior has 7,872 triangles. The grouped workload uses a
second bake with 174 triangles per block. One shared mesh includes 16 rotated
copies (2,784 triangles). Only complete groups with **every** pivot more than
2,200 m from the origin qualify. Partial groups at the crop or radius stay
individual. The 129,136 grouped blocks retain their positions and rotations.
This changes both draw granularity and triangle count.

`bistro-30km-overhead` reuses Bistro30kmFar with the camera 40.4 km above
the center to stress the entire square at once. The normal benchmark looks
toward the horizon from 67 m. Keep these timing series separate.

Keep the historical `bistro-grid32-tile` cook for its original six detailed
blocks, 1,018 individual exteriors and (134, 114) repeat. The older
`bistro-grid32-overlook` uses a full-detail rectangular grid.

### Reproduce

Use an existing project with the static Bistro glTF, external buffers and
KTX2 textures. Start at the repository root with a Ninja Release tree.
Substitute the source project directory. Use fresh stems for the two bakes.

```powershell
$build = "out/build/x64-Release"
$p = "path/to/Bistro"
$source = "content/models/bistro_static/bistro_static"
$proxy = "content/models/BistroShell/BistroShell"
$coarse = "content/models/BistroCoarse/BistroCoarse"
cmake --build $build --target Benchmark Project Cook Pak HlodBake Import
& "$build/Import.exe" "$p/$source.gltf"
& "$build/HlodBake.exe" "$p/$source.gltf" "$p/$proxy.gltf" 8000 512
& "$build/HlodBake.exe" "$p/$source.gltf" "$p/$coarse.gltf" 240 256
```

Choose one workload. For the grouped scene use the following settings.

```powershell
$name = "Bistro30kmFar"
$id = "bistro-30km-grouped"
$layout = @("--span-km", "30", "--far-radius", "2200", "--far-source", "$coarse.gltf")
```

For `Bistro30km` use `$id = "bistro-30km"` and `$layout = @("--span-km", "30")`.
For `BistroTight32` use `$id = "bistro-tight32"` and
`$layout = @("--columns", "32", "--rows", "32")`. Set `$name` to match the
project in the table. Use a fresh output directory for each benchmark.

```powershell
python tools/tour_grid.py --project-root $p --layout bistro @layout --name-prefix Bistro --source "$source.geometry" --proxy-source "$proxy.gltf" --detail-radius 100 --output "$p/content/scenes/$name.tour"
& "$build/Import.exe" "$p/${proxy}_$name.gltf"
if ($name -eq "Bistro30kmFar") {
    & "$build/Import.exe" "$p/${coarse}_$name.gltf"
}
$recipe = @"
recipe 1
project $name
entry content/scenes/$name.tour
bake gi off
bake cubemaps off
[pak world]
output $name.pak
scene content/scenes/$name.tour
"@
[IO.File]::WriteAllText("$p/$name.tourrecipe", $recipe + "`n", [Text.UTF8Encoding]::new($false))
& "$build/Project.exe" build --project $p --recipe "$p/$name.tourrecipe" --publish "out/perf/$name"
python tools/tourinfo.py validate "out/perf/$name/$name.tapp" --deep --json
python tools/perf_harness.py bench --scenario $id --exe "$build/Benchmark.exe" --repeat 5 --output "out/perf/$id-runs"
$env:HLOD_BAKE_EXE = (Resolve-Path "$build/HlodBake.exe").Path
python -m unittest discover -s tools/tests -p "test_tour_grid.py" -v
```

### Scope and checks

- The baker selects opaque triangles seen in six orthographic depth views,
  samples base color into a 3 × 2 atlas, and simplifies the union to a target
  triangle count. Oblique views, courtyards or windows may expose gaps.
  The result is unsuitable for gameplay occlusion or collision.
- Use rigid, indexed triangles and UV0 base color. External KTX2 textures use
  repeat sampling. Masked foliage, glass, lighting, texture transforms,
  normal maps and per-material BRDF detail are omitted. Inspect roof edges
  and frontages at the closest distance where the proxy is visible.
- Keep the regular batch with its sibling binary and atlas. The grouped
  batch embeds its mesh and uses its sibling atlas. The generator marks each
  batch `-resident` so unsplit assets stay in the owning page beyond the camera
  streamer's admission radius. Partitioned families still use their own pages.
- Check for one cooked scene, the expected mesh count and all four shadow
  cascades. An overhead view at 430 m catches accidentally deferred geometry.
  Frame times from captures and validation runs are diagnostic.

## Live Bistro detail and moving benchmarks

`bistro-30km-flight` uses the original fixed Bistro30kmFar cook.
`bistro-30km-live-flight` uses Bistro30kmLive. Both start at (0, 67, 0)
and fly straight down −Z at 300 m/s for 600 measured steps. The camera
stays at the start during warmup. Each measured step advances 5 m at
the benchmark's fixed 60 Hz simulation rate. Frame times use wall time.
The final eye should be (0, 67, −3000). The fixed version flies out of
its detailed area, so it does less work as the flight progresses.

### Game control

The frame thread can change the radius before rendering, including in
`app::GameBehaviour::onUpdate`. It defaults to 100 metres. For example,

```cpp
void onUpdate(app::Context& ctx, float) override {
    ctx.renderSettings().SetDetailRadius(driving ? 100.0f : 65.0f);
}
```

`ctx.renderer().Settings()` returns the same per-view settings.
`DetailRadius()` reads the value. Negative or nonfinite inputs return
false and leave the last setting intact. Zero disables optional full
geometry. Set the initial value with `TOURMALINE_DETAIL_RADIUS`.

The renderer passes the current world, final camera position and horizontal
radius to a host-supplied `WorldRenderer::SetDetailProvider` callback before
GPU scene publication. Return true after marking moved transforms so the
renderer updates globals and invalidates previous depth and shadow reuse.
Keep topology stable during this callback. A game can install its own
provider or use `app::bistro::LiveDetail{}` from `BistroLiveDetail.h` with
the matching cook. Without a provider, changing the setting has no effect
on geometry. The map streaming radius and ordinary per-mesh LOD pixel
budget are independent.

### Cook and replay

Use the two baked meshes from the recipe above. Set `$name = "Bistro30kmLive"`,
`$id = "bistro-30km-live-flight"`, and use the grouped `$layout` arguments.
Replace the generator and imports with these commands, then run the
same recipe creation, publish, validation and benchmark steps.

```powershell
python tools/tour_grid.py --project-root $p --layout bistro @layout --name-prefix Bistro --source "$source.geometry" --proxy-source "$proxy.gltf" --detail-pool 5 --output "$p/content/scenes/$name.tour"
& "$build/Import.exe" "$p/${proxy}_$name.gltf"
& "$build/Import.exe" "$p/${coarse}_$name.gltf"
```

For the live flight only, replace `--exe "$build/Benchmark.exe"` with
`--exe $islandHost --workdir $build` using the [external sample host](map_nodes.md#which-host-to-use).
The live scenario enables `TOURMALINE_BISTRO_LIVE_DETAIL=1`. Set this
pin when launching the live project directly. The pool contains repeated
full sources at the origin until the provider assigns them. Keep this
specialized adapter off for ordinary scenes. A smaller radius can be
tested with `--env TOURMALINE_DETAIL_RADIUS=65` on the same live scenario.

The 30 km live cook stores 5,511 individual proxy transforms including
the origin and 8,071 grouped proxies. Whole groups exchange places with
16 individual exteriors to keep the nearest complete groups detailed.
The cook's far radius sizes that pool. Partial groups at the map edge keep
their single proxies. Within the live radius the nearest five pivots can
receive full geometry. Others retain an exterior if the pool is full.
Stable assignments avoid moving every copy as distances reorder.

The provider binds each full copy as one fixed instance block. It keeps
a shared root pose per slot and expands the final pose once when a slot
changes. CPU consumers still see the resolved per-mesh transforms.
On the initial admission, the renderer orders new slots by block, then
keeps their generational handles and contiguous leaf-member ranges.
Each chunk holds at most 64 instances because one fused-cull lane walks
a whole leaf. Motion updates the existing rows and refits the chunk bounds
without spatial reclassification. Per-flight uploads still include changed
instance matrices. A topology or provider change rebuilds the assignments.

The implementation targets flattened, static, repeated Bistro geometry.
It binds the two shared proxy meshes and verifies repeats of the full
source transforms and meshes. It changes the resolved visual transforms
only. Collision, navigation, baked lighting and static spatial queries do
not follow these assignments. Use the fixed scene for those systems.
This workload exercises visible changes of representation with hard swaps.

Benchmark logs retain the historic start-to-start average. The additional
`[perf] loop ms` line reports measured poll-through-draw wall times using
nearest-rank p50, p95, p99, maximum and the number of frames exceeding
1,000/60 ms. Neither launch time nor warmup contributes to those percentiles.
