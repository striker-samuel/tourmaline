# Placement field qualification on Windows

This report records the ordinary heightfield pilot at `c6d1b307b`. Its island
measurements used the original canopy shader and a separate single-prototype
control. See the [subsequent canopy qualification](placement_canopy_qualification.md)
for the actual eight-species path, a newer HEAD and tests with volumetrics off.

The production interpreter stays enabled by default. PR 453 provides CPU replay,
a field scheduler and an opt-in single-mask pilot. The pilot has an independent
shader module so its extra branches and arithmetic carry no shader cost on the
default path. All 286 SPIR-V files from the pinned HEAD build match their candidate
counterparts byte for byte.

## Reproduce the comparison

Use two clean checkouts with identical submodules, build type, shader options and
driver. The reference for this run was `afbfe3992593dec69bb072711a570f9f0b8d66f7`.
The candidate incorporates PR head `353f2971552cf9ebb6c33015c87363e3b0a7c968`
and that reference. The following PowerShell commands assume the reference is
a sibling checkout called `head453`. Use Python 3.11 or newer and a developer
shell with MSVC and Ninja.
Keep the same shared pipeline cache across both trees. No pass preloads are needed.

```powershell
$bin = "out/build/x64-Release"
$head = "../head453/$bin"
$env:TOURMALINE_PIPELINE_CACHE_DIR = (New-Item -ItemType Directory -Force out/cache).FullName
cmake -S ../head453 -B $head -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake -S . -B $bin -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build $head --target App Benchmark
cmake --build $bin --target App Benchmark PlacementFieldPlanTests PlacementReplayTests PlacementTests PlacementGpuTests
ctest --test-dir $bin -C Release -R '^placement_(field_plan_|replay_|gpu_)?tests$' --output-on-failure
Push-Location $bin
./PlacementGpuTests.exe --strict-replay
Pop-Location
```

The island data is external. Place the two released paks under `out/island` on
the local machine. The tests use a read-only mapping. These are the files used
here, identified by SHA-256 after copying from the release share.

| Pak | Verified SMPA pages | SHA-256 |
| --- | ---: | --- |
| ForestDescent-recooked.pak | 7,901 | `564ced99b6348811e0d20884fbd4cc81ef87129c139df885e7369f5cbee9808e` |
| ForestDescent-gi.pak | 8,325 | `6e05dd579ff79c3df69203b4846b4cbb067ddffabf3bd40f170a9c95b8bb20d4` |

```powershell
python tools/tourinfo.py validate out/island/ForestDescent-recooked.pak --deep --json
python tools/tourinfo.py validate out/island/ForestDescent-gi.pak --deep --json
python tools/placement_field_bench.py --exe "$bin/PlacementGpuTests.exe" `
    --head-build $head --repeat 5 --output out/perf/fields `
    --island out/island/ForestDescent-gi.pak

$pins = @("--env", "TOURMALINE_BENCH_OUTPUT=3840x2160",
          "--env", "TOURMALINE_RENDER_SCALE=0.75",
          "--env", "TOURMALINE_PIPELINE_CACHE_DIR=$env:TOURMALINE_PIPELINE_CACHE_DIR")
foreach ($case in "island-release", "island-flight") {
    $casePins = $pins
    if ($case -eq "island-flight") { $casePins += @("--env", "TOURMALINE_VOLUMETRIC=0") }
    foreach ($arm in "head", "candidate") {
        $build = if ($arm -eq "head") { $head } else { $bin }
        python tools/perf_harness.py bench --scenario $case --content-dir out/island `
            --exe "$build/Benchmark.exe" --repeat 5 --output "out/perf/$case-$arm" @casePins
        if ($LASTEXITCODE) { throw "Invalid benchmark for $case $arm" }
    }
    python tools/perf_harness.py compare --baseline "out/perf/$case-head/result.json" `
        --candidate "out/perf/$case-candidate/result.json" --max-regression 2
}
```

Omit `--island` to run only the synthetic field cases. The benchmark rejects a
missing timestamp, invalid readback, changing work count or unclean telemetry.
On Windows use a shell with the Windows PowerShell performance counters available.
Use a fresh output directory for each series. Keep failed series separate. Only compare successful series with identical
settings. A mode pin changes the settings and must be analyzed separately.

## Correctness evidence

- The plan validates the whole graph, including unreachable instructions.
  Tests include 1,000 randomized DAGs, repeated operands, live slot reuse,
  malformed inputs and scalar, instruction and external view limits.
  Another 1,000 seeded graphs cover all 18 opcodes. They compare the actual
  CPU evaluators bit for bit over 32,000 samples with reused scratch space.
- CPU tests compare both evaluators on an owned snapshot for grid, mesh, point,
  heightfield and spline inputs. They cover slope choice, spacing, edits,
  destruction of the source data and shuffled readbacks. An independently
  encoded golden fixes the full stable ID and transform. A 131,073-point yaw
  sweep compares against double-precision trigonometry.
- The strict Vulkan test checked all four field modes, including transform
  bytes, against the CPU snapshot. Forced diagnostic flags produced the expected
  different readbacks for height, normal and mask. The fixture also exercises
  a live rule edit, an oversized edit that must retain the previous tile,
  a harvested channel change and the canopy fallback.
- The island field fixture uses the actual height and density window at the
  release camera, tile (9, 0, 6), width 1,000 m, harvested paint channel 1.
  The first failing comparison after fixing the mask coordinates was byte 240,
  the Y position of survivor four. GPU division at a non-power-of-two pitch
  shifted the bilinear footprint. The field module now corrects the quotient
  with a fused residual. The strict test includes non-power-of-two spacing
  without requiring the external assets.
- The original module keeps native rotation math. Its comparison requires
  exact candidate, low ID and prototype equality and uses the existing
  transform tolerance. All four experimental arms require exact PLR1 bytes
  against `Rotation::FieldShader`, including reconstructed full IDs.
  This device result does not certify other drivers or arbitrary rule graphs.

The Release suite passed 166 of 166 tests and the separate strict device
run passed all 325 checks. The standalone plan and replay tests also passed
under GCC 14.2 on Ubuntu 24.04 with AddressSanitizer, UndefinedBehaviorSanitizer
and float-cast overflow checks. All eight text integrity tests passed.
The Python tooling run discovered 549 tests with five skips. Follow-up runs
passed all five using WSL for POSIX permissions, symlinks and the C++ detector,
the Ninja HlodBake target for the native grid test, and Numba 0.61.2 with
llvmlite 0.44.0 for the sliced canopy raster test.

## Device and build

Windows x64, Ryzen 9 7900X, GeForce RTX 5070 Ti, NVIDIA 621.47. Release builds
used Ninja and MSVC 14.52.37025. DXC 1.9.0.5399 (a107ba613) from Vulkan SDK
1.4.357.0 compiled `cs_6_7` with `-spirv -fspv-target-env=vulkan1.3
-fvk-use-dx-layout -O3 -Qstrip_debug`. SPIR-V validation used Vulkan 1.3 and
scalar block layout. No manual clock changes or GPU profiler were used.

| Shader | Bytes | SHA-256 |
| --- | ---: | --- |
| HEAD and release default | 78,948 | `003e09d70ffa8415081f67f337957e3fb70a8d017272a09dc143b4f47144f1b2` |
| Field pilot | 59,920 | `ade0dbd56b5b0111da5bbd7a2914be194979efa1594268cf8a11b49b12c4119d` |

## Workload boundaries

The island has 405,676 scene nodes, eight canopy species and 36,864 candidate
cells per tile. The GI flight activated 56 tiles on initial fill and published
64 of 64 slots. The canopy needs stand selection, tint, crown heights and
packed root grades. Requesting combined mode in the frame-90 capture logged
64 fallback dispatches and zero field dispatches. Timing the full island
therefore checks for regressions in the shared runtime. To measure a field
optimization directly, the isolated test applies a single-prototype mask rule
to the harvested island window. It retains the terrain, density, tile size,
seed and candidate budget. It does not simulate the canopy extras.

## Pixel comparisons

The GI scene exceeded the snapshot metadata size limit. Fresh `tourcapture`
images from the Benchmark host cover all 8,294,400 RGB pixels at frame 90
of a 95-frame flight. Compare to the first HEAD launch within each setting.
Each comparison used the same camera and a new process. The off setting
logged `VOL=off` and the analytic fog fallback. The original lighting and
streaming pins stayed in place.

| Volumetrics | HEAD repeat | Default candidate | Combined requested | Largest channel delta |
| --- | ---: | ---: | ---: | ---: |
| On | 18 | 14 | 21 | 1/255 |
| Off | 126 | 94 | 142 | 1/255 |

These counts include every pixel where any channel changed. The image
hashes differ. Each comparison passed a one-level threshold. The canopy
fallback makes this a visual check of the shipping path. The byte-exact
placement test above exercises the pilot directly.

### Capture the flight with volumetrics disabled

```powershell
$flight = (Get-Content benchmarks/scenarios.json -Raw | ConvertFrom-Json).scenarios |
    Where-Object id -eq "island-flight"
$assets = (Resolve-Path out/island).Path
$capturePins = $pins + @("--env", "TOURMALINE_CONTENT_DIR=$assets", "--env", "TOURMALINE_VOLUMETRIC=0")
foreach ($entry in $flight.environment.PSObject.Properties) {
    if ($entry.Name -ne "TOURMALINE_VOLUMETRIC") {
        $capturePins += @("--env", ($entry.Name + "=" + $entry.Value))
    }
}
foreach ($arm in "head", "head-repeat", "candidate", "combined") {
    $build = if ($arm.StartsWith("head")) { $head } else { $bin }
    $mode = @()
    if ($arm -eq "combined") { $mode += @("--env", "TOURMALINE_PLACEMENT_FIELDS=combined") }
    python tools/tourcapture.py --exe "$build/Benchmark.exe" --pak "$assets/ForestDescent-gi.pak" `
        --frames 95 --capture-frame 90 --app-arg=--no-dlss --app-arg=--bench_move=200 `
        @capturePins @mode --output "out/perf/capture-$arm" --json
    if ($LASTEXITCODE) { throw "Flight capture failed for $arm" }
}
```

The repository's `pixel_compare.py --stride 1 --threshold 0` counts all changed
pixels. Its threshold uses the sum of absolute RGB changes. For the per-channel
limit above, take the maximum of the three absolute differences per pixel.

### Active field dispatch and rollback

BistroTerrain40 uses a painted building mask, a single prototype, 320
candidates per tile and a 75 m spacing rule. Capture frame 90 of 95 with
the same output, render scale, shared cache and DLSS setting. Use the
`bistro-terrain-40km-flight` scenario with volumetrics and AA off. The
camera starts at (0, 125, 300) looking along negative Z at 300 m/s.

| Mode | Dispatch flags | Changed vs HEAD | Above one level | Largest channel delta |
| --- | --- | ---: | ---: | ---: |
| HEAD repeat | Original | 115 | 0 | 1/255 |
| Candidate default | Original | 145 | 0 | 1/255 |
| Explicit baseline after combined | Original | 197 | 0 | 1/255 |
| Schedule | 0x60 | 1,913 | 240 | 25/255 |
| Direct | 0x80 | 1,938 | 240 | 25/255 |
| Combined | 0xe0 | 1,873 | 240 | 25/255 |
| Combined repeat | 0xe0 | 1,950 | 240 | 25/255 |

Every field launch reported eight dispatches and zero fallbacks. The same
240 pixel locations exceeded one level in all four launches. Against combined
mode, schedule, direct and a combined repeat changed 72, 111 and 123 pixels
respectively, all within one level. The difference from HEAD is common to
the field module, which changes rotation and terrain arithmetic. The images
alone cannot attribute the difference to an individual operation.

## Isolated field timings

The shader test runs one arm per frame, rotating the order. Each GPU timestamp
brackets eight independent dispatches with separate writable buffers. Divide
by eight to estimate throughput per tile. The input is reused. These timings
exclude CPU setup, counter clears, readback and pipeline creation. After
retirement the test checks the pass name, every output slot, IDs, count,
overflow and transforms. Negative controls check that each flag changes an
intentionally incompatible rule. No external shader debugger was used.

Five launches per workload each contributed 200 timed batches per arm after
one separately recorded batch. All 21 load checks passed. The table shows
medians of five run means in microseconds per tile. HEAD uses the original
module. The zero-flags control uses the field module's replay arithmetic and
the interpreter. The last three columns activate independent optimizations in
that same module.

| Case | Candidates | Accepted | HEAD | Zero flags | Schedule | Direct | Combined |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Island window | 36,864 | 2,272 | 3.607 | 3.374 | 2.665 | 2.999 | 2.235 |
| Sparse | 65,536 | 8,030 | 9.501 | 10.314 | 5.061 | 10.384 | 4.696 |
| Dense | 65,536 | 57,219 | 14.990 | 15.369 | 11.937 | 16.200 | 13.143 |
| Small | 320 | 36 | 0.135 | 0.133 | 0.133 | 0.133 | 0.133 |

Savings compare combined mode to HEAD. Intervals use 5,000 bootstrap
resamples of the five paired runs. The first-batch column is a median with
the shared pipeline cache enabled. P99 uses 1,000 batch observations.
All time columns below are in microseconds per dispatch, HEAD / combined.

| Case | First batch | P99 | Savings | 95% interval | Savings vs schedule |
| --- | ---: | ---: | ---: | ---: | ---: |
| Island window | 3.676 / 2.232 | 3.672 / 2.324 | 38.05% | 37.54 to 38.08% | 16.15% |
| Sparse | 9.672 / 4.728 | 9.760 / 4.784 | 50.58% | 50.04 to 50.62% | 7.23% |
| Dense | 15.364 / 13.200 | 15.272 / 13.412 | 12.32% | 11.71 to 12.45% | -10.11% |
| Small | 0.156 / 0.132 | 0.148 / 0.140 | 1.60% | -1.00 to 2.65% | 0.09% |

On the island window combined saved 33.76% relative to the zero-flags
control. Schedule alone won on dense inputs. The small case shows no clear
benefit. The CPU measurements include sorting and PLR1 encoding from the
same captured layer, with 10 alternating trials per backend per launch.

| Case | Reference ms | Scheduled ms | Savings |
| --- | ---: | ---: | ---: |
| Island window | 6.5161 | 4.0443 | 37.93% |
| Sparse | 12.6372 | 7.7611 | 38.59% |
| Dense | 23.1177 | 18.1593 | 21.45% |
| Small | 0.0636 | 0.0354 | 44.35% |

## Full island frame times

Both builds used 2880x1620 rendering and 3840x2160 output, bilinear scaling
at tonemap, SMAA T2x, DLSS disabled and immediate presentation. Each cell
shows HEAD / default candidate in milliseconds. There were five launches of
600 measured frames per build per row. The harness compares the median of
the five averages. P95 and p99 are medians of the five per-run percentiles.
Worst is the largest individual frame. Priming is the separate 12-frame
launch with the shared cache enabled. Positive change means slower.

| Camera | Volumetrics | Priming | Average | Change | P95 | P99 | Worst |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| GI flight | Off | 15.2389 / 15.6269 | 16.9792 / 16.9020 | -0.45% | 19.5308 / 19.3822 | 20.1106 / 20.1192 | 21.8567 / 21.4698 |
| Fixed, consecutive builds | On | 15.0415 / 14.6015 | 13.6896 / 14.4301 | +5.41% | 15.7182 / 15.9686 | 16.5556 / 16.4910 | 20.2515 / 19.0152 |
| Fixed, alternating builds | On | 15.0165 / 14.7905 | 13.6416 / 14.1981 | +4.08% | 15.4160 / 16.0607 | 16.2104 / 16.8080 | 17.5867 / 24.7747 |
| Fixed, alternating builds | Off | 13.7319 / 14.2650 | 13.0018 / 13.4853 | +3.72% | 14.6272 / 15.2275 | 15.2319 / 15.7439 | 18.4447 / 36.4576 |

To reproduce the alternating runs, use `island-release` with `--repeat 1`
in a fresh directory per build and pair. Run candidate first for odd pairs,
HEAD first for even pairs. Add `--env TOURMALINE_VOLUMETRIC=0` to both
commands for the second series. Each process group includes its own priming
launch. The individual 600-frame averages in milliseconds are below.

| Volumetrics | Build | Pair 1 | Pair 2 | Pair 3 | Pair 4 | Pair 5 |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| On | HEAD | 13.5971 | 13.6077 | 13.6506 | 13.6416 | 14.3168 |
| On | Candidate | 13.8519 | 13.7219 | 14.5689 | 15.4219 | 14.1981 |
| Off | HEAD | 13.4365 | 13.4515 | 12.7888 | 13.0018 | 12.6795 |
| Off | Candidate | 13.9681 | 13.4477 | 12.8014 | 13.9333 | 13.4853 |

The GI flight stayed inside the 2% frame time gate. Its five initial 56-tile
activation events per build had median CPU totals of 6.693 and 6.081 ms
respectively for 18,530,268 source bytes. This sample cannot establish p95
activation latency. Streaming changed the resident tile window during flight.

The original fixed-camera comparison exceeded the 2% gate. Reversing the
launch order on alternate pairs still gave +4.08% with volumetrics on.
The paired 95% bootstrap interval was -0.83% to +13.05%. The log shows a
single initial activation with 56 tiles and no regeneration during the
stationary window. Both builds reported 3,183,822 drawn triangles and 287
compute passes per frame there. PlacementCull recorded 0.05 ms in both
alternating medians. CPU pass setup moved from 1.915 to 2.024 ms in this
series and from 2.017 to 1.991 ms in the earlier one. These counters do
not isolate the cause of the slower wall time.

With volumetrics off the fixed-camera median exceeded the gate again.
The paired interval was -0.03% to +7.16%. Candidate runs 1 and 4 had
individual frames of 36.46 and 34.14 ms. Preflight and postflight telemetry
were clean for every included run. Both frames remain in the results.

One longer diagnostic per build used `--frames 1800` with
`TOURMALINE_VOLUMETRIC=0`, `TOURMALINE_RNG_SEED=453` and
`TOURMALINE_HITCH_LOG=16.67`. Both ran with a saved pipeline cache.
No measured frame exceeded the logging threshold. Maximum loop times were
16.4386 and 15.8323 ms, with mean frame times of 12.8594 and 12.9114 ms.
This instrumented check could not reproduce or attribute the earlier hitches.

### Longer fixed-camera check without volumetrics

A separate uninstrumented series used `--frames 1800` with
`TOURMALINE_RNG_SEED=453`, the same cache and the same alternating order.
The gameplay seed is separate from the canopy graph seed, which stays fixed
in all tests. These are averages in milliseconds over 9,000 measured frames
per build, grouped by launch.

| Build | Pair 1 | Pair 2 | Pair 3 | Pair 4 | Pair 5 |
| --- | ---: | ---: | ---: | ---: | ---: |
| HEAD | 12.8015 | 12.8486 | 13.7138 | 12.9802 | 13.1709 |
| Candidate | 12.9826 | 13.3261 | 12.9443 | 12.9524 | 12.8229 |

The median changed from 12.9802 to 12.9524 ms
(-0.21%, paired 95% interval -5.61% to +3.72%).
The median of per-run p95 values was 14.7352 / 14.6251 ms
and p99 was 15.5111 / 15.3549 ms.
Worst frames were 18.2235 / 18.2245 ms.
Separate priming runs had medians of 13.6276 / 13.9590 ms.

## Decision for the original pilot

Keep the existing shader enabled. To roll back a field experiment, remove
`TOURMALINE_PLACEMENT_FIELDS` or pin it to `baseline` and restart. In this revision the
canopy used the baseline shader in both builds. The island field window
clears the 10% scatter threshold, but p95 activation savings are unproven,
the resident performance gate is unresolved, and the active Bistro image
exceeds the one-level tolerance against HEAD. The results support an
opt-in experiment on this device. They do not support changing defaults,
expanding into canopy scatter or funding general shader generation.
