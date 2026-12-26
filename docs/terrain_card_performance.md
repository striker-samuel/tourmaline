# Terrain shading and distant canopy depth on Forest Descent

The reference is `1a04bf47a`, the full-coverage [submission build](placement_submission.md).
Both arms used every painted tile, the same CPU and GPU culling, and the same
**0.45 render pixel** projected-height threshold. No placement radius, shadow
step count, material resolution or LOD rule changed.

## What changed

- Terrain uses one red gather for each height-pyramid query. The chosen
  level covers at most two rows and two columns. Masking the second row
  and column independently gives the same maximum as four individual
  loads, even at the boundary between two packed levels.
- The main terrain material issues groups of eight independent sun taps
  for a single height field. Each group still passes the original
  conservative segment test. Visibility is a minimum, so full shadow
  remains absorbing and out-of-bounds samples contribute one. Distance
  along the ray is monotone. Partial groups and the crossfade between
  ground and caster heights retain the scalar loop.
- A filtered-out grain band contributes zero value and zero gradient.
  On scanned terrain the original pigment blend had zero weight after
  the relief calculation. Only the fallback now computes the additional
  palette, wind and sand colors. Both paths still normalize the normal.
- Placement depth writes two G-buffer targets. For a complete octahedral
  vegetation atlas, byte 220 in the placement push constants identifies
  the card draw. The shader uses the draw's uniform material, applies
  the shared circle and transition mask and alpha test, then samples the
  detail and normal maps. It keeps the same seasonal tint, snow, roughness,
  metallic factor and material key. Meshes and incomplete materials keep
  the generic path.

## Release benchmark

The [same island package](placement_submission.md#test-conditions) ran
on a Ryzen 9 7900X and RTX 5070 Ti. The camera flew at 200 m/s for 600
frames per repetition. The 2880×1620 render was scaled to 3840×2160
by the bilinear tonemap path with SMAA T2x. DLSS, GI, volumetrics and
SDSM were off. Full heightfield shadows, PCF, SSAO, SSR and contact
shadows remained on. Vulkan used immediate presentation and a shared
pipeline cache. Both builds had a separate harness warmup.

| Five-run statistic | HEAD | Optimized |
| --- | ---: | ---: |
| Median average frame | 15.8236 ms | 15.1435 ms |
| FPS from that median | 63.20 | 66.03 |
| Median run p95 | 18.2102 ms | 17.4313 ms |
| Median run p99 | 19.2790 ms | 18.1179 ms |
| Median frames over 16.67 ms | 165 / 600 | 86 / 600 |

The change was **−4.30% frame time, +4.49% FPS**. The first measured
flights after warmup were 16.3033 and 15.1435 ms. The next four were
17.6051, 15.8236, 15.7398, 15.6888 ms on HEAD and 15.4334, 15.1108,
15.7517, 14.6948 ms on the candidate. The ranges overlap. The result
describes this flight and does not guarantee a 60 FPS floor.

## GPU diagnostics

A separate instrumented executable measured the same route in the order
HEAD, candidate, candidate, HEAD. Both arms used the same executable with
their respective Release shader packages. Timestamps bracketed the ground
draws in Main and the two draw groups in PlacementDepth. These timings
are means over 1,200 retired frames per build. The subgroups are included
in the pass totals.

| GPU interval | HEAD, ms | Optimized, ms | Change |
| --- | ---: | ---: | ---: |
| Main | 5.457 | 4.837 | −11.4% |
| Ground within Main | 3.305 | 2.696 | −18.4% |
| PlacementDepth | 1.226 | 1.122 | −8.5% |
| Distant cards within PlacementDepth | 1.058 | 0.951 | −10.1% |

All four flights published 471 of 471 painted tiles and retired 471 GPU
scatter jobs with zero fallback. At each of ten 60-frame checkpoints,
the camera, four light cascades and reflection matched on tile, draw,
instance and triangle counts and the reported rejection counters.
The CPU root, group and page counts also matched. At frame 60 the
camera submitted 820 draws and 378,612 instances, or 923,744 triangles.
At frame 420 it submitted 612 draws and 266,137 instances, or
1,230,160 triangles as the flight crossed into more detailed meshes.

## Pixel checks

Each capture ran from a fresh process with the same pins, seed, camera
and motion. Each used a fresh 3840×2160 output. Decode the PNG and sum
the absolute RGB channel deltas at each pixel with stride 1. The table
uses a strict threshold of **greater than 6** on that sum. The peak column
is the largest absolute difference in any one 8-bit channel.

| Frame | First pair above 6 | First pair peak | Above 6 in all nine cross-build pairs |
| --- | ---: | ---: | ---: |
| 65 | 4 | 9 | 0 |
| 280 | 0 | 2 | 0 |
| 400 | 4 | 11 | 4 |
| 585 | 8 | 29 | 8 |

The first pairs had 16 above-threshold pixels across 33,177,600 checked.
One exceeded 16 in any channel. The three captures per build and frame
allow a separate check for persistence. The last column counts a pixel
only if **every** pairing of those three HEAD and three candidate captures
exceeds the threshold at that location. Twelve pixels persisted
in the two later views. At frame 65 even unchanged HEAD produced a four-pixel change on one repeat.
The comparisons do not establish bit identity or cover all viewpoints.

A separate readback build copied the 2880×1620 camera depth and both
RGBA8 G-buffers at renderer frames 65, 66, 280, 281, 400, 401, 585 and
586. These synchronized diagnostic copies are excluded from all timings.
The first HEAD and candidate flights matched every depth byte and every
material key across 37,324,800 pixel positions. In a second pair, one
depth value and one material key changed at frame 65. The HEAD repeat
also changed at that frame. Both candidate depth and material-key runs
matched the first HEAD flight. There was no repeatable coverage loss in
these checks.

G-buffer shading values can differ. The two differing crown pixels in
the first pair at frame 280 also changed when repeating the identical
candidate, and matched HEAD on the second pair. Different isolated crown
pixels varied at frames 65 and 281 on that repeat. Decoding the octahedral
normal bytes showed no persistent normal error above five degrees across
the paired readbacks. Small lighting differences remain visible to the
pixel test.

Two disposable shader packages confirmed that the optimized code executes.
Discarding only the new octahedral G-buffer branch changed 3,168,272
pixels above the threshold at frame 65. Returning zero visibility only
inside the eight-tap branch changed 1,869,906 pixels. Neither modification
is present in the Release package or the benchmark runs.

## Reproduce

Use the same scenario catalog and island for both revisions. Build
`Benchmark` and `App` with Ninja Release. Stage each package with its
matching executable, DLLs and freshly packed
`content/paks/engine-shaders.pak` beside the executable. Use the same
shared pipeline cache for every command. With a fresh pair of output
directories and the two staged builds, run

```powershell
$cache = (Resolve-Path out/cache).Path
foreach ($arm in @('release','tc-final')) {
    python tools/perf_harness.py bench --scenario island-canopy-stress --content-dir out/island --exe "out/package-$arm/Benchmark.exe" --repeat 5 --output "out/perf/replay-$arm" --env "TOURMALINE_PIPELINE_CACHE_DIR=$cache" --env TOURMALINE_CANOPY_FULL=1
}
python tools/perf_harness.py compare --baseline out/perf/replay-release/result.json --candidate out/perf/replay-tc-final/result.json
```

For captures use the same environment with `TOURMALINE_PLACEMENT_DIAG=1`,
`--app-arg=--no-dlss` and `--app-arg=--bench_move=200` in
`tools/tourcapture.py`. Request five more frames than the capture frame.
Run `tools/pixel_compare.py` with `--stride 1 --threshold 6`. The harness
comparison uses only uninstrumented runs.
