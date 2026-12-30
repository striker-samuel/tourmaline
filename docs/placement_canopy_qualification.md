# Island canopy qualification

For the later resident renderer, see [full-island culling and frame timings](placement_resident_canopy.md).

The opt-in `combined` placement mode now evaluates the Forest Descent canopy.
Its density test uses the same jittered cell and quantization as the original
shader. Rejected cells skip terrain height and normal sampling. Survivors run
the original species, scale, yaw, root grade, tint and crown code. Clearing a
rejected cell still clears its old crown when that buffer is present.

## What ran

The comparison uses Windows x64 Release builds with Ninja, MSVC 14.52,
Vulkan SDK 1.4.357.0 and optimized DXC shaders on a Ryzen 9 7900X, 32 GiB,
GeForce RTX 5070 Ti and driver 621.47. HEAD was
`0c1ef857a206225721ca3037e6fcbbcc31e72714` in a separate worktree.
All 286 HEAD shader binaries matched their candidate equivalents byte for
byte. Both builds loaded the same pipeline cache. The two
[release packages and hashes](placement_field_qualification.md#reproduce-the-comparison)
come from `Z:\TOURMALINE\RELEASES\island`. All full-renderer runs used
2880 by 1620 internally and 3840 by 2160 output, bilinear tonemap scaling,
SMAA T2x, DLSS disabled and the volumetric pass off. Analytic fog remained.

Use `TOURMALINE_PLACEMENT_FIELDS=combined` before launch. To restore the
original GPU shader, remove the setting or use `baseline` and restart.
The two partial modes still use
the original canopy shader. The specialized shader requires one ecotope mask
instruction on plane zero of the harvested single-channel tile, a 192 by 192
lattice, one to eight species, sufficient capacity and no spline or minimum
spacing. The renderer harvests the tree density in green into plane zero.
Stands come from the separate packed stand grid. Other field graphs keep
their existing eligibility rules.

## Correctness

The real-data test loads the cooked terrain and stand collections, then
uses the runtime's normal tile activation and publication. Its 64 one-km
tiles cover x indices 5 through 12 and z indices 3 through 10. This is the
first full window of the flight. The test compares three outputs per tile
using the same resolved GPU inputs.

1. The original HEAD module, verified identical to the candidate baseline.
2. The specialized module in the timed batches.
3. The live runtime's own output from 64 completed `PlacementCanopyMask`
   passes, checked against GPU timestamps. A fallback fails the test.

The test sorts each multiset of 56-byte records, ignoring only the atomic
append order. It compares all bytes, including position, packed root grade,
quaternion, scale, species, low ID and the tint word. Low IDs alone can
collide. An overflow, a missing timestamp or an unmatched record fails the run.
Both releases gave 251,213 identical trees from 2,359,296 candidates,
all eight species, 32 tiles with stands, 251,202 painted trees and
251,213 nonzero root grades.

The pre-fix four-plane CPU gameplay query disagreed with the two
matching GPU shaders on 15 IDs in this window. A single division and a
multiply by a previously rounded reciprocal can fall on opposite sides of
a density bin. Both the shared cell calculation and the canopy mask lookup
now round the reciprocal first. This changes CPU canopy collision and
anchor queries even in baseline mode. Ordinary heightfield sampling is
unchanged.

The test independently harvests all four planes for `QueryCanopy`. After
the fix, the CPU count, low IDs, XZ positions, species and scale matched
all 251,213 rendered trees exactly in both packages. Matching uses position
as well as low ID. The maximum absolute difference in buried root height
was 0.000366211 m. The test allows less than 0.0005 m there because the
native GPU height interpolation can contract floating point operations.
GPU-to-GPU height equality is still byte exact. The check covers this
device and window. It does not certify every driver or the full island.

Separate device fixtures cover weighted and unpainted species, crown
stamping and clearing, edited masks, lattice and spacing eligibility and
rollback after an incompatible graph edit. The real flight runs with
volumetrics off and never relies on crown writes to prove dispatch.

### Packaged pixel comparisons

Each build ran from a separate staging directory with its benchmark
executable, DLLs and `engine-shaders.pak`. All 12 capture logs confirm the
engine package was mounted without loose shaders. The specialized shader
ran on every candidate launch. Both builds used the same scene pins.
Each cell below counts pixels with any changed RGB channel out of
8,294,400. Each pair compares captures from the same repetition.

| View | HEAD vs combined | Second pair | HEAD vs itself | Combined vs itself |
| --- | ---: | ---: | ---: | ---: |
| GI flight, frame 90 | 143 | 111 | 102 | 150 |
| GI flight, frame 570 | 203 | 256 | 14,508 | 14,469 |
| Recooked, frame 90 | 2 | 7 | 2 | 7 |

No paired difference exceeded one 8-bit channel level. At frame 570
both same-build comparisons had 11 pixels exceeding one level with a
maximum of three, at exactly the same coordinates. Comparing the first
HEAD capture with the second candidate capture also reproduces these
11 pixels. This indicates run-to-run variation in the final image. The
instance-record test above is independent of that variation.

## Scatter timing

The comparison uses eight distinct tiles per GPU timestamp and one arm per
frame, alternating arm order across pairs. Each process cycles through the
window 25 times after the first timed pair. Output slots are separate for
each arm and tile. Readback, terrain harvest and upload are outside the GPU
interval. The first pair is reported separately. It follows live activation
of the specialized module and is not a cold-cache measurement.

Five paired processes give 1,000 steady batches per arm per pak. The table
uses the median of the five per-process means. The p95 and p99 columns are
percentiles of batch durations divided by eight. Intervals use 5,000
bootstrap resamples of whole paired processes with seed 453.

All times below are microseconds per tile. The first timing column
uses the median of the five first batches.

| Pak | Shader | First | Steady | p95 | p99 | Worst |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| GI | HEAD | 3.736 | 3.480 | 4.052 | 4.128 | 4.220 |
| GI | Canopy | 1.224 | 1.194 | 1.384 | 1.436 | 1.476 |
| Recooked | HEAD | 3.628 | 3.411 | 3.956 | 4.200 | 4.372 |
| Recooked | Canopy | 1.228 | 1.174 | 1.396 | 1.440 | 1.460 |

Scatter time fell 65.70% on GI (95% interval 64.94% to 66.28%) and
65.57% on recooked (65.16% to 65.59%). On GI, eight newly resident tiles
saved about 18 microseconds of isolated scatter work. The flight only
activated three such groups after the initial fill. Persistent canopy
drawing, culling and shadows still run every frame.

## Frame timing

Each camera used five pairs of independent 600-frame launches. The candidate
ran first on odd pairs and HEAD first on even pairs. Each invocation included
an unmeasured priming launch. The harness received the same environment for
both builds. HEAD warned about the unknown placement setting and loaded its
original shader. The candidate loaded the specialized shader. The logs show
the following pipeline identities on this build.

| Module | SPIR-V bytes | Runtime hash |
| --- | ---: | --- |
| HEAD | 78,948 | `0xb711351af1f08225` |
| Combined canopy | 42,248 | `0x2968a0aed3de1a6d` |

On every measured candidate flight the GPU completed 56 initial canopy
dispatches and three groups of eight during movement. Each stationary run
completed 56. This accounts for all 680 recorded dispatches, with zero
fallbacks. No measured HEAD log reported a specialized dispatch. Each
launch reported eight canopy species and 36,864 candidates per tile.

Times in milliseconds show HEAD / combined. Average is the median of
the five run means. P95 and p99 are medians of the five per-run values.
Worst is the maximum across the five launches. Priming is the median of
the separate 12-frame launches using the shared cache.

| View | Average | P95 | P99 | Worst | Priming |
| --- | ---: | ---: | ---: | ---: | ---: |
| GI flight | 16.4586 / 16.5296 | 19.0287 / 19.0035 | 19.9957 / 19.7427 | 72.1984 / 26.0059 | 15.3808 / 15.5865 |
| Recooked launch | 13.1642 / 12.9983 | 14.7679 / 14.4074 | 15.4573 / 15.0760 | 17.1531 / 17.3446 | 13.8038 / 14.7742 |

Positive changes mean slower frames. Intervals use the paired bootstrap
described above.

* GI flight frame time changed by +0.43% (95% interval -0.52% to +1.36%).
* Recooked launch frame time changed by -1.26% (95% interval -5.28% to +3.55%).

| View | Build | Pair 1 | Pair 2 | Pair 3 | Pair 4 | Pair 5 |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| GI flight | HEAD | 16.3883 | 16.2880 | 16.4586 | 16.5430 | 16.6196 |
| GI flight | Canopy | 16.5296 | 16.3902 | 16.3738 | 16.7672 | 16.5454 |
| Recooked launch | HEAD | 13.1642 | 13.6850 | 13.1451 | 13.0689 | 13.4097 |
| Recooked launch | Canopy | 13.0462 | 12.9983 | 12.9453 | 13.5327 | 12.7023 |

The following medians distinguish the GPU frame time from the CPU work
needed to prepare the first 56 tiles. The activation log ends at CPU
recording. It does not measure when the results become visible on screen.

| View | GPU frame | CPU harvest | CPU activation |
| --- | ---: | ---: | ---: |
| GI flight | 16.8708 / 16.6199 | 4.9930 / 5.0930 | 7.0490 / 6.8950 |
| Recooked launch | 12.6238 / 12.6288 | 5.1270 / 4.3070 | 6.9200 / 6.1600 |

A 72.1984 ms HEAD frame in flight pair three was retained in the data.
The stationary camera's 12-frame priming average was 7.03% slower
(95% interval +0.99% to +7.98%). Priming is separate from the steady
measurement. The data do not isolate its cause.

## Release decision

Keep the shader opt-in. The scatter saving is repeatable on this GPU.
Neither camera demonstrates a sustained frame-time gain, and the five
startup samples per camera cannot establish the proposed p95 activation
improvement. The stationary interval also allows a regression over 2%.
Optimizing resident canopy drawing or culling would be a separate task.

## Release checks

The Ninja Release build and all 166 CTest cases passed, including the
architecture checks. Standalone placement runs passed 564 CPU checks
and 331 strict GPU checks. Vulkan 1.3 SPIR-V validation passed for the
original, ordinary field and specialized canopy modules. All eight text
integrity tests passed. Of 552 Python tooling tests, 549 passed on Windows
and the three platform-dependent cases passed under Ubuntu WSL.

## Reproduction

Use a separate HEAD worktree at `../canopy-head` with the same submodules,
Ninja Release configuration and shader flags. Run from the candidate tree
with Python 3.11 or newer. Put the two local paks under `out/island`.

```powershell
$bin = "out/build/x64-Release"
$head = "../canopy-head/$bin"
$env:TOURMALINE_PIPELINE_CACHE_DIR = (New-Item -ItemType Directory -Force out/cache).FullName
$env:TOURMALINE_VOLUMETRIC = "0"
cmake --build $head --target Benchmark App
cmake --build $bin --target Benchmark App PlacementGpuTests
Push-Location $bin
./PlacementGpuTests.exe --strict-replay
Pop-Location
foreach ($pak in "gi", "recooked") {
    python tools/placement_field_bench.py --exe "$bin/PlacementGpuTests.exe" `
        --head-build $head --canopy "out/island/ForestDescent-$pak.pak" `
        --repeat 5 --output "out/perf/canopy-gpu-$pak"
    if ($LASTEXITCODE) { throw "Invalid canopy run for $pak" }
}

$pins = @("--env", "TOURMALINE_BENCH_OUTPUT=3840x2160",
          "--env", "TOURMALINE_RENDER_SCALE=0.75",
          "--env", "TOURMALINE_PIPELINE_CACHE_DIR=$env:TOURMALINE_PIPELINE_CACHE_DIR",
          "--env", "TOURMALINE_VOLUMETRIC=0",
          "--env", "TOURMALINE_PLACEMENT_FIELDS=combined",
          "--env", "TOURMALINE_RNG_SEED=453")
foreach ($case in "flight", "release") {
    foreach ($pair in 1..5) {
        $order = if ($pair % 2) { "pr","head" } else { "head","pr" }
        foreach ($arm in $order) {
            $build = if ($arm -eq "head") { $head } else { $bin }
            $dir = "out/perf/can-final-$case-$pair-$arm-1"
            python tools/perf_harness.py bench --scenario "island-$case" --content-dir out/island `
                --exe "$build/Benchmark.exe" --repeat 1 --output $dir @pins
            if ($LASTEXITCODE) { throw "Invalid benchmark in $dir" }
            Select-String -Path "$dir/bench-01.log" -Pattern "PlacementFields|spirvBytes=42248|spirvBytes=78948|VOL=off|render extent"
        }
    }
}
```

Check each `result.json` for clean telemetry and identical effective settings.
Match the sum of `canopy GPU retired` counts to `dispatched`, require
`fallback=0 flags=0xe0 canopy=1` and verify the actual module. For captures,
use the [flight recipe](placement_field_qualification.md#capture-the-flight-with-volumetrics-disabled)
with this HEAD build, seed 453 and the same scenario pins. Stage each
executable with its DLLs and engine shader pak in an empty directory,
without a loose shader tree. Set
`--frames` to the capture frame plus five. For the stationary camera switch
to `island-release` and omit the movement argument.
