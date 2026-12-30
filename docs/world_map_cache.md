# World Map relief on Forest Descent

With **C** open, the full island flight improved from **25.3 to 65.3 FPS**.
The median of three average frame times fell 61.2%. This measures the map
at its default fit, including the moving camera and live streaming overlays.

## Release measurements

The reference was master `9fa996fd2` and the candidate added only the map
cache. Both used the same shader package, shared Vulkan pipeline cache and
the island release `ForestDescent-gi.pak` on a Ryzen 9 7900X and RTX 5070 Ti.
Ninja Release, immediate present, SMAA T2x and bilinear tonemap scaling
from 2880 x 1620 to 3840 x 2160. GI, volumetrics, SDSM and DLSS were off.
All flights published 471/471 canopy tiles with 0.45 render pixels as
the height cutoff, 471 specialized dispatches and zero fallbacks.

| Measured interval | HEAD | Cached |
| --- | ---: | ---: |
| First measured flight, ms/frame | 39.0678 | 15.2011 |
| Repeat 1, ms/frame | 39.4945 | 16.3845 |
| Repeat 2, ms/frame | 39.4611 | 15.3172 |
| Repeat 3, ms/frame | 39.4572 | 15.2292 |
| Median repeat p95 loop, ms | 41.4222 | 17.5995 |
| Median repeat CPU UI phase, ms | 33.966 | 0.704 |

Each flight consists of 600 measured frames after warmup. The harness also
primes each series. First flight timings use the saved pipeline cache.
Run each build from the repo root with its own output directory.

```powershell
python tools/perf_harness.py bench --scenario island-canopy-stress --content-dir out/island --exe out/build/x64-Release/Benchmark.exe --repeat 3 --output out/perf/map --env TOURMALINE_WORLDMAP=1
```

## Correctness and cost

At fit, shading the water asked the 64-page mask cache for 1,276 page
loads every frame, decoding 319 MiB. The map now retains at most 161 x 161
heights and packed colors, about 203 KiB of samples. A warm fit uses no
mask page loads for relief. Opening the map and changing the sampled grid
still pay the first fill cost. In the isolated CPU replay the first fit
cost 38.28 ms on HEAD and 33.34 ms with the cache. Subsequent fit medians
were 36.36 and 0.65 ms.

The cache key includes the sampled rectangle, grid dimensions, terrain
bounds, elevation range, immutable source identities, revision, mask
layout, palette, water level and shading options. Unversioned grids and
editor paints continue to sample on every draw. Reprojection, contours,
cursor queries, camera, tile and all other overlays remain live.

Scene exports exclude ImGui. A separate CPU replay used the release pak,
App's map drawing code and 471 synthetic tile outlines. All 114 frames
matched the reference ImGui vertex and index buffer hashes. All twelve
frames with changing camera, pins and tile publication produced distinct
hashes. The replay included ecotopes, contours, water, pan, zoom, palette
edits and terrain invalidation. The native `world_map_canvas_tests` also
exercise resizing, source changes and the editable fallback.
