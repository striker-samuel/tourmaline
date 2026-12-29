# Grass and other terrain scatter

The default scatter radius is **320 m**. Folded ground cards use three
quarters of that distance, **240 m**. The viewer's **Scatter distance**
slider goes up to **384 m**. The canopy has its own LOD and range controls.

## Highlands meadow recipe

Run [the painter](../tools/island_meadow_paint.py) once on a **copy** of
the Highlands source terrain folder before cooking. It updates
`ecotopes.bin`, `ecotopes.placement` and the island surface graph in
`effects/`. Reuse the original source for the next experiment.

```powershell
python tools/island_meadow_paint.py .\DenseMeadow\content\terrain\Highlands --x -3992 --z 7008 --radius 220
```

The brush paints **Dense meadow** at full row weight in the center and
blends into the source at the edge. It skips existing paint, canopy and
holes. The row inherits placement rules from the base field. It resolves
to 229 parts field and 26 parts wetland. Short grass fills gaps between
taller crowns on moist open ground. `DampMeadowWeight` fades that response
continuously toward dry soil, marsh, forest and steep slopes. The same
weight carries grass colour into distant ground.

The surface graph raises the budget for **all field-weighted ground** to
64 root candidates per batch, up from 11 at 1x. Seed, blade scale and
shoreline settings stay authored. For the dense pasture, surviving fans
spread gradually between 20 and 115 m to represent the receding clumps.

| Highlands view | Eye (m) | Forward |
| --- | --- | --- |
| Grass level | -3992, 236.7, 7008 | 0.966, -0.165, -0.198 |
| Along the field | -3950, 229.6, 7100 | -0.300, 0.015, -0.954 |
| Over the slope | -4030, 278, 7170 | 0.180, -0.325, -0.928 |

## Coverage

Terrain grass, folded plants and the other scatter meshes retain their
full shape during the final fade. A stable site seed spreads the fade endpoints
across the last 10% of the range. Each fade starts at 65% of its endpoint
and combines with fractional batch density. The depth, G-buffer and lit
paths use one screen-space interleaved gradient threshold. There is no
frame-number input. This replaces the 16 thresholds of the old Bayer tile.

Finite-distance procedural placements such as `05_grass` use a second
technique. The GPU thins whole instances by stable ID in the last fifth
of the species range, measured to the near edge of the rotated bounding
sphere. The same test applies to the camera and auxiliary views. Unlimited
ranges, authored point clouds and canopy LOD selection are unchanged.

The island's finest scatter cells are 7.8125 m across. Their extra
vegetation batches dissolve out to about **134 m**, up from **78 m**.
Rigid sites retain their own density curve. A 12,288 batch limit allows
a full circle of the finest cells at 384 m with the extra near batches.
The submission puts cells within the folded plants' range first and
draws only that prefix for those plants. Each layer still uses one draw.
The finite budget can still truncate unusually dense grids.

## Historical Forest Descent checks at 176 m

The following captures and timings compared the 44 m and 176 m settings
on Forest Descent. They predate the Highlands recipe and 320 m default.

All cameras were placed 1.70 m above the CPU heightfield on
`ForestDescent-gi.pak` from the island release. Coordinates are X, Y, Z.
Directions face west with Y of -0.064, -0.062 and -0.11 respectively.

| View | Eye | Grass pixels past 44 m | Past 100 m | Farthest |
| --- | --- | ---: | ---: | ---: |
| Meadow, 44 m control | 7880, 348.6719, 5200 | 0 | 0 | 40.7 m |
| Meadow | 7880, 348.6719, 5200 | 2,261 | 981 | 163.7 m |
| Ridge | 9480, 436.8854, 5220 | 4,616 | 155 | 158.7 m |
| Shore | 9840, 107.1476, 5900 | 2,946 | 567 | 167.3 m |

An isolated diagnostic build captured reversed camera depth and the
inverse projection at frame 65. For each pose we compared just the grass
draw with all scatter disabled. For every pixel with nearer depth, we
unprojected the pixel center and measured distance to the eye. No pixel
became farther. The short control used the new shader with the old radius.
The actual maximum varies with the stand, terrain occlusion and dissolve.
The meadow submitted 557 batches, 250 for folded cards. Two complete
meadow reruns matched on all 4,665,600 depth samples. Grass-off HEAD and
candidate 4K screenshots had one pixel differing by more than four RGB
levels and none by more than five.

`TerrainBlocksTests` checks the cell budget. `PlacementGpuTests` compares
the GPU bins, survivor identities and indirect commands to a CPU mirror
with and without distance dithering. Strict GPU replay passed 379 checks.

### Release performance

Use the [same machine and full coverage settings](world_map_cache.md) as
the map test, at 2880 x 1620 internal and 3840 x 2160 output. The new
`island-meadow` scenario rotates at 30 degrees/s at the meadow eye for 360
measured frames. The map is closed. GI, volumetrics, SDSM and DLSS are off.
Both arms used the same saved Vulkan cache. Readbacks and captures are
separate from these timings.

| Run | HEAD 9fa996fd2, ms | Extended scatter, ms |
| --- | ---: | ---: |
| 1 | 16.8693 | 14.9890 |
| 2 | 16.4086 | 16.4549 |
| 3 | 17.0898 | 16.4376 |
| Median | 16.8693 | 16.4376 |
| Median p95 loop | 19.4337 | 18.7891 |

The median corresponds to **59.3 vs 60.8 FPS**. The overlapping run ranges
support comparable performance on this route. The fixed camera height
and turning view do not measure a walk through the entire island.

```powershell
python tools/perf_harness.py bench --scenario island-meadow --content-dir out/island --exe out/build/x64-Release/Benchmark.exe --repeat 3 --output out/perf/meadow
```

### Combined map flight

With both changes enabled, the 600-frame `island-canopy-stress` flight
with `TOURMALINE_WORLDMAP=1` took 14.9092, 14.7647 and 14.9375 ms per
frame. The median fell from 39.4611 ms on HEAD to **14.9092 ms** (25.3
to **67.1 FPS**), with a median UI phase of 0.686 ms and median p95
loop time of 17.4514 ms. This flight checks the combined build. The
[cache-only comparison](world_map_cache.md) isolates the map change.
