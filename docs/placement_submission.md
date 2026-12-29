# CPU and GPU canopy submission on Forest Descent

This follows [resident canopy culling](placement_resident_canopy.md).
The original HEAD for this comparison is `0c1ef857a`. The full-coverage
reference is `5719eae42`, the local merge of the PR 453 work into master.

## CPU and GPU responsibilities

The merged path streamed tiles on the CPU and did visibility on the GPU.
It already used two counted indirect calls per view and draw stage, one
for meshes and one for cards. On this flight that means two for each of
depth, main, four sun cascades and reflection. A long per-tile CPU draw
loop was no longer the bottleneck. A parallel rewrite of the final bin
scan did not improve the flight and was dropped.

- **Before ground lookup**, the CPU computes a visibility mask per resident
  tile. For each plane, it maximizes the plane equation over the expanded
  XZ rectangle, leaving Y free. Any visible point must have a Y satisfying
  all six inequalities. An empty height interval proves rejection even
  when terrain LOD moves a root. Vertical planes with no Y term need
  only the support test. A guard covers roundoff. Uncertain bounds pass.
- **At dispatch**, ground lookup takes the union of surviving views. The
  camera and auxiliary batches get independent compact row tables with
  explicit references to those ground rows. One workgroup runs per
  surviving tile and view. The packer consults the row mask so an omitted
  view cannot reuse an old command. An empty table submits no draws.
  Each flight owns its own tables. The ordinary render loop reads no
  visibility data back to the CPU.
- **On the GPU**, the source heights, actual root extrema and scaled
  prototype bounds still determine the tight frustum and terrain depth
  tests. Inside tiles can skip redundant instance plane tests. Beyond
  521 m horizontal separation every quantized fade has ended, including
  the maximum scale and phase. A strided per-lane visibility mask removes
  per-instance atomic ORs. Early crown coverage rejection avoids fetching
  material detail for discarded depth fragments.
- **In the render graph**, groups of 32 physical tile slices share
  backing storage and dependencies. For 512 slots this takes the instance
  and count buffer total from 1,024 to 32. The 471 occupied slots remain
  independently addressable. This reduces the number of resources while
  preserving the configured resident capacity.
- **In the water reflection**, draw terrain and opaque meshes first.
  Build a current-frame reversed-Z MIN pyramid from that depth, then
  render placements into the same color and depth targets with load
  operations. Sun views never query this pyramid. Unavailable depth falls
  back to the original single capture. The order of exact equal-depth
  mesh and tree ties can change. Planar timing sums the separate passes
  and all pyramid levels to exclude intervening unrelated work.

For a bounding sphere of radius r and clip center c, the displacement
of projected component i is bounded by

```text
r * length(row_i.xyz - (c_i / c_w) * row_w.xyz) / (c_w - r * length(row_w.xyz))
```

This follows by subtracting the projected center before bounding the
numerator. It retains the correlation of depth and W in oblique views.
If the denominator is unsafe, the tree survives the test. The mirror
has one sample per pixel, so its guarded rectangle can omit texels with
no covered sample center. The depth test visits every overlapped texel
of the chosen mip. The projected tree-height test stays strictly below
**0.45 render pixels** for camera and reflection. Shadows keep their
own caster policy.

## Test conditions

The island came from `Z:\TOURMALINE\RELEASES\island\ForestDescent-gi.pak`.
The local copy has SHA-256
`6e05dd579ff79c3df69203b4846b4cbb067ddffabf3bd40f170a9c95b8bb20d4`.
The 40 km square contains 1,600 generation tiles. All 471 potentially
painted tiles published with 3,208,870 trees. A diagnostic run retired
all 471 GPU scatter dispatches. The normal timer pool can report only
192 scatter timestamps. Every full flight logged zero fallback,
a 0.450 cutoff and positive GPU timestamps for all four canopy cull and
pack passes. The stock executable uses its original 64-slot window,
activating 56 tiles initially. It predates the new canopy environment
variables and ignores them. Both use the island geometry threshold.

The host was a Ryzen 9 7900X, 32 GiB and RTX 5070 Ti (621.47). Ninja
Release used MSVC 14.52 and optimized DXC. Vulkan ran uncapped with
immediate present, SMAA T2x and bilinear tonemap scaling from
2880 x 1620 to 3840 x 2160 at 0.75 per axis. DLSS, GI, volumetrics
and SDSM were off. Sky lighting, analytic fog, screen-space reflections,
ambient occlusion, contact shadows and ordinary cascades stayed enabled.

Each measured process used ten warmup frames and 600 measured frames
at 200 m/s. All flights ended at (7695.164, 362.338, 5886.929) with
17 terrain detail uploads. The Vulkan pipeline cache stayed shared and
enabled throughout. No pass or scene preloads were added. Separate
12-frame priming runs are recorded below. They used an existing cache
and do not measure a cold driver cache.

## Whole-flight timing

FPS is 1,000 divided by the median of per-run average milliseconds.
P95 is the median of the runs' per-frame 95th percentiles. Prime shows
the separate short launch. CPU and GPU are the engine timing fields,
which can overlap. They exclude part of the end-to-end loop.

| Build | Runs | Prime ms | Median ms | Mean ms | FPS | P95 ms | CPU ms | GPU ms |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Stock, original radius | 5 | 15.461 | 15.687 | 15.957 | 63.75 | 18.313 | 4.613 | 14.464 |
| Merged, full | 5 | 16.474 | 17.155 | 17.450 | 58.29 | 19.534 | 6.017 | 16.496 |
| Candidate, CPU filter off | 3 | 15.255 | 15.828 | 16.266 | 63.18 | 18.298 | 4.083 | 14.233 |
| Candidate, CPU filter on | 5 | 15.022 | 15.609 | 16.171 | 64.07 | 18.106 | 3.959 | 14.118 |

At equal coverage this is **9.91% higher median FPS** and 9.01% less
frame time than the merge. The CPU filter alone measured +1.4% on the
same executable, with three GPU-only runs versus five runs with CPU
filtering. That small difference is uncertain. Initial placement
activation took 360.8 ms versus 7.5 ms for stock. Activation occurs
before the measured flight.

| Build | All run averages in ms, in order |
| --- | --- |
| Stock, original radius | 15.6092, 17.1398, 15.6878, 15.6621, 15.6873 |
| Merged, full | 17.0823, 17.1551, 17.1421, 18.4080, 17.4605 |
| Candidate, CPU filter off | 15.8277, 15.7902, 17.1812 |
| Candidate, CPU filter on | 15.5772, 17.0144, 17.0659, 15.6087, 15.5876 |

The candidate led stock by 0.50% in the grouped medians, while its mean
frame time was higher. A separate six-pair check alternated stock first
and full first after the Release rebuild. Shader packages matched the
grouped runs byte for byte. The grouped and rebuilt executables have
different code hashes after formatting and rebuilding. The final
Benchmark code section matches the alternating build exactly.

| Pair | First run | Stock ms | Full ms | Full minus stock ms |
| --- | --- | ---: | ---: | ---: |
| 1 | stock first | 15.6333 | 15.8641 | +0.2308 |
| 2 | full first | 17.1355 | 15.8888 | -1.2467 |
| 3 | stock first | 17.0772 | 15.8817 | -1.1955 |
| 4 | full first | 15.6645 | 15.8076 | +0.1431 |
| 5 | stock first | 15.6767 | 15.8672 | +0.1905 |
| 6 | full first | 15.6820 | 17.1539 | +1.4719 |

Stock had a 15.679 ms median (63.78 FPS), full had 15.874 ms (62.99 FPS).
Full won two pairs. Its mean paired difference was -0.068 ms, with a
descriptive paired t interval of -1.14 to +1.01 ms at 95%. This interval
assumes independent, approximately normal differences. The sample is
small and both executables have occasional slower runs. The data support
a gain over the merged renderer at equal coverage. They do not prove a
repeatable win over stock.

One excluded experiment preserved the ordered suffix of 24,964 cell
requests and stably merged the small unsorted prefix. It passed the
ordering tests and lowered the median update phase from 0.667 to
0.288 ms. Its five-run median was 17.075 ms (58.57 FPS). The timings
do not establish causation, but there was no measured whole-frame
benefit. The evidence bundle includes that patch and the runs with CPU
filtering on and off separately. The candidate retains the original
streaming sort.

## Remaining costs

The CPU filter reduced the tile and view pairs at frame 60 from 2,826
to 676. It resolved ground for 342 of 471 tiles. At frame 600 those
counts were 615 and 306. The render graph recorded 76 compute passes
per frame including 11 mirror pyramid levels, versus 65 at the merge
and 316.8 on stock. The median reported heap compilation time fell
from 0.925 to 0.092 ms against the merge. Median combined mirror GPU
time fell from 1.463 to 0.760 ms.

In separate diagnostic captures, the median of 20 samples of placement
depth fell from 1.650 to 1.108 ms and ground lookup from 0.268 to
0.200 ms. The main pass still cost 5.35 ms and includes non-placement
work. The CPU spent about 0.45 ms recording opaque mirror geometry.
Individual pass timestamps can overlap and vary with scheduling.
They cannot be summed into an FPS estimate.

At frame 60, camera submissions went from 456,267 to 378,612 instances
and mirror submissions from 1,537,047 to 587,781. The mirror rejected
616,620 trees by size on both paths. The four shadow instance counts
remained 89, 166, 597 and 29,558. These are submitted instances, including
LOD overlap. The camera rejected 97 complete tiles by terrain depth.
The mirror savings here came from per-tree tests, with no whole mirror
tile rejected by depth.

## Correctness checks

The comparison uses the merged full-coverage build as the visual
reference. Stock draws a different population. With CPU culling on and
off, **all 54** retired draw, instance and triangle count triples matched
in the camera, reflection and four cascades at frames 60 through 540 in
steps of 60. The diagnostic checked the packed commands against the
nonempty raw bins, including the two material counts.

A separate instrumented executable downloaded every visible instance
at frames 60 and 540. For every tile, view and prototype bin, it wrote
the logical slot, draw geometry, count and the sorted list of stable ID
low bits, source candidate indices and LOD fade bits. The 4,260 draw
records and 1,753,032 instance entries per configuration matched
**byte for byte** with CPU filtering on and off across all six views
at both frames. The check normalizes physical row numbers and
parallel append order. It does not compare the order of fragments or
the intermediate temporal buffers.

The pixel comparison decoded every one of the 8,294,400 pixels per frame.
The threshold is the sum of absolute RGB changes per pixel. The maximum
is a single channel on a 0 to 255 scale.

| Comparison | Frame | Changed at all | RGB sum above 6 | Max channel |
| --- | ---: | ---: | ---: | ---: |
| Merged full vs optimized full | 65 | 12,238 | 25 | 18 |
| Merged full vs optimized full | 280 | 387 | 0 | 1 |
| Merged full vs optimized full | 585 | 14,085 | 8 | 29 |
| CPU culling off vs on | 65 | 12,188 | 4 | 9 |
| CPU culling off vs on | 585 | 14,103 | 8 | 29 |
| Repeat after rebuild | 585 | 320 | 0 | 1 |

These images differ. Counts and selected-frame comparisons cannot
establish pixel equality or rule out every camera-dependent artifact.
GPU tests include a previously populated mirror slice skipped in the
next flight, an empty camera, page offsets, a synthetic ridge visible
to shadow casters but occluding the mirror, near-plane crossings and
the projected-height boundary. A separate deterministic CPU check
sampled 288,000 perspective bounds, 12,000 single-sample intervals,
12,000 intersecting columns and all 114,944 scale and phase endpoints.

The rebuilt Ninja Release passed 166 CTest targets, including the
architecture guards. The placement suite passed 574 CPU and 350 strict
GPU checks. All 290 staged SPIR-V modules validated for Vulkan 1.3 with scalar block layout. All eight
text-integrity tests passed. Python tooling ran 552 tests with five
skips. Separate HLOD bake and MSVC memory detector tests covered two
of those skips. POSIX permissions, symlink support and Numba remained
unavailable in that run.

## Reproduce

Use the `island-canopy-stress` scenario in this worktree for all builds.
Build the `Benchmark` target explicitly with Ninja Release and shader debug
off. Stage each executable with its matching DLLs and engine shader pak.
The evidence bundle records input and binary hashes. It excludes game
content and executable files.

```powershell
$cache = (Resolve-Path out/cache).Path
python tools/perf_harness.py bench --scenario island-canopy-stress --content-dir out/island --exe out/package-broad/Benchmark.exe --repeat 5 --output out/perf/retest --env "TOURMALINE_PIPELINE_CACHE_DIR=$cache" --env TOURMALINE_CANOPY_FULL=1
```

In this worktree, `out/replay-submission.ps1` runs the stock, merge,
GPU-only and final cases. `-Paired -Repeat 6` alternates which executable
runs first. Use `-SortExperiment` only to replay the excluded
streaming experiment. Every run writes to a new directory. The script checks flags,
coverage, GPU pass timestamps, camera endpoint and terrain uploads.
The regular harness compares the two full-coverage cases with matching
settings. The script reports stock separately because its radius differs.

`TOURMALINE_CANOPY_CPU_CULL=0` disables the new CPU view filter and keeps
GPU culling. The default requests all painted tiles within the
[device budget](gpu_placement.md#canopy-residency-and-visibility). Use `TOURMALINE_CANOPY_FULL=0` to
reproduce the earlier camera radius.
Set `TOURMALINE_PLACEMENT_DIAG=1` only for correctness captures.
The extended readback in the bundle builds a separate instrumented
executable from the same Ninja commands. It is excluded from FPS runs.
