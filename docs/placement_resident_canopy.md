# Resident canopy on Forest Descent

For the subsequent CPU culling, water reflection and streaming changes,
see [CPU and GPU canopy submission](placement_submission.md).

This continues the [scatter qualification](placement_canopy_qualification.md).
The timings below include culling, drawing and the rest of each rendered
frame. All runs used the Forest Descent release from
`Z:\TOURMALINE\RELEASES\island\ForestDescent-gi.pak` with **GI, volumetrics
and SDSM off**. The suffix identifies the source package.

## Runtime settings

- The batched canopy defaults to all painted generation tiles, up to 512
  slots (128 on devices with up to 8 GiB of local memory). Set
  `TOURMALINE_CANOPY_FULL=1` to override the memory tier. Above the
  resident limit, the nearest painted tiles have priority. Fog samples a
  local window of crown heights with 16-bit slot IDs. Set `TOURMALINE_CANOPY_FULL=0` to reproduce the earlier
  camera window. See [current residency rules](gpu_placement.md#canopy-residency-and-visibility).
- `TOURMALINE_CANOPY_BATCH=1` is the default for canopies with three LODs
  and sufficient counted indirect draw capacity. Zero selects the original
  camera and shadow chains at the regular radius. Other placement layers
  retain their previous path.
- `TOURMALINE_CANOPY_MIN_PIXELS=0.45` is the projected-height cutoff.
  Zero disables size rejection. The camera and water reflection use their
  own internal target sizes. Shadow casters keep their existing size policy.
- SDSM defaults to false in both the renderer and render quality configuration.
  The live UI switch and `TOURMALINE_SDSM=1` still enable it. Independent
  consumers of depth statistics such as DDGI can request them separately.
- `TOURMALINE_PLACEMENT_FIELDS=combined` enables the specialized scatter
  measured here. Its selector is independent of resident culling.
- `TOURMALINE_PLACEMENT_DIAG=1` enables extended GPU pass timings and
  checks the retired indirect streams every 60 frames. Leave it off for FPS.

## Coverage and culling

The stress run enumerated all 1,600 one-kilometer tiles in the 40 km
square. It read canopy density on the generation lattice with the same
halo as scatter. Only a completely zero sampling window is skipped.
All **471** potentially occupied tiles published. They contained **3,208,870**
live placements, with no overflow. A camera move does not evict them.
A changed terrain revision triggers a new survey.

Each tile caches its minimum and maximum source elevations. The root
pass extends that interval using the actual selected terrain triangles
in the current flight. This covers source samples and roots displaced by
terrain LOD, including negative elevations. For a prototype sphere with
local center `c` and radius `r`, any rotated point in it is at most
`maxScale * (length(c) + r)` from the pivot. The maximum over species
expands all axes of the tile box. Frustum rejection requires a whole box
outside a plane. The camera projects the eight corners of a box with
positive clip w and tests the guarded rectangle and nearest reversed-Z
depth against the current terrain MIN pyramid. Near-plane intersections
and invalid projections stay eligible. The per-tree tests still run on
survivors. Shadow and mirror views never reuse the main camera's pyramid.

On yaw-only canopy, the scaled high-detail mesh's actual bottom and top
are projected at the resolved root. Half the target dimensions convert
the NDC difference to pixels. The Euclidean length must be strictly below
the cutoff to reject the tree. Both sides of a fade use the same test.
Invalid size, zero height and near-plane intersections bypass the cutoff.

One group handles each tile and view. A second dispatch compacts nonempty
draws in resident-row and prototype order into solid and octahedral streams.
The bottom 20 bits of firstInstance hold an offset into at most five
slices of 131,072 indices. Higher bits select the flight's table row.
Culling, packing and drawing declare dependencies on the table and
the backing buffers for every device address. No visibility readback
is needed for normal rendering.

## Frame timing

On the supplied Ryzen 9 7900X, 32 GiB and RTX 5070 Ti (621.47), each
case ran five 600-frame flights at 200 m/s. Ninja Release used MSVC
14.52 and optimized DXC shaders. The internal resolution was 2880 x 1620
and output was 3840 x 2160 with scale 0.75, bilinear tonemap scaling,
SMAA T2x, DLSS off and uncapped immediate presentation. Sky lighting
and analytic fog remained. The shared Vulkan cache was enabled for every
run. The harness ran its separate 12-frame prime per executable and
configuration. The table excludes those primes. Each FPS value is 1000
divided by the median of five average frame times. P95 is the median
of per-run loop percentiles.

| Radius and implementation | Frame ms | FPS | P95 ms | CPU ms | GPU ms |
| --- | ---: | ---: | ---: | ---: | ---: |
| Stock HEAD | 15.982 | 62.57 | 18.57 | 4.68 | 14.76 |
| Stock radius, final | 15.035 | 66.51 | 17.64 | 3.44 | 13.74 |
| Full grid, HEAD with coverage changes | 28.066 | 35.63 | 31.15 | 18.02 | 25.45 |
| Full grid, batching before height tests | 18.087 | 55.29 | 20.52 | 6.27 | 17.15 |
| Full grid, final | 17.704 | 56.49 | 20.08 | 6.05 | 16.37 |

HEAD is `0c1ef857a206225721ca3037e6fcbbcc31e72714`. Stock starts with 56
tiles in a 64-slot window and activates 24 more during the flight.
The full-coverage control uses the same generation grid and expanded
radius as the candidate. A detached HEAD build needed higher resource
limits because the original per-tile allocations exhausted the 4,096
physical handles per shard and 8,192 logical handles. Its original
per-tree shaders, culling chain and indirect submission remained intact.
The final renderer uses the original pool limits. No pool changes ship.

At equal full coverage the speedup was **58.5% in FPS** (36.9% less frame
time). All five candidate averages were faster than all five control
averages. Compute passes fell from 1,946 to 65 per frame. Median graph
recording fell from 4.420 ms to 1.006 ms. The batch-only experiment
preceded the height tests. With the new tests the additional observed
gain was 2.2% and the reflection pass fell from 1.873 to 1.521 ms.
This smaller change is close to run-to-run variation. GPU timestamps
can overlap and were never added to estimate frame time.

At the original window size the final build gained 6.3% in FPS. Full
coverage costs 9.7% in FPS compared with the smaller stock HEAD workload. Initial tile activation also costs about 353 ms
versus 9.5 ms on stock HEAD. This is a startup measurement outside
the timed window. Initial activation for the new stock-radius path took
16.2 ms. The shared cache was already populated. Unmeasured 12-frame
primes averaged 15.15 and 14.21 ms for stock HEAD and the new local
window, and 28.39 and 17.28 ms for the full control and new full grid.
All four final arms reached the same end position and reported 17 terrain detail
uploads. The two matched pairs also agreed on the main scene's
task/mesh triangle totals.

## Verification

The strict GPU tests include a real camera and mirror, two resident
rows in a three-slot allocation, four cascades, material changes and
empty draws after a populated frame. A synthetic orthographic view
makes one world meter exactly one pixel. The CPU and GPU kept the
same 196 of 387 trees at the threshold. A one-texel near ridge rejected
both tiles. A sky sample retained both. A near-plane crossing retained
all 387 trees. A separating vertical plane rejected both tiles.

At retired frame 60 the original and batched implementations before
tile and size rejection had identical per-view draw ranges, triangle
counts, sorted identity and LOD fade hashes for all six views. The
instrumented final shader then showed the following differences.

- With size rejection disabled, all shadow and mirror hashes still
  matched. The camera submitted 456,267 instances instead of 456,373.
  The guarded tile box could prove occlusion of 106 additional
  instances that the independent sphere tests retained. This changes
  submitted work. It does not imply 106 visible trees vanished.
- The camera rejected 148 tiles by frustum and 97 by terrain depth
  before visiting 1,756,732 instances. None of the surviving camera
  candidates at this pose fell below 0.45 pixels. In the lower-resolution
  mirror, 616,620 did, reducing the submitted count from 2,153,667
  to 1,537,047. Shadow counts remained unchanged.
- Diagnostic readbacks checked every nonempty compacted command and
  both draw counts against their raw bins in all active views. Each
  timed candidate run also logged positive retired GPU timestamps for
  `CanopyCull`, `CanopyPack`, `CanopyAuxCull` and `CanopyAuxPack`.
  All 471 combined scatter dispatches retired in the extended diagnostic
  run. Normal timing has a 192-pass timestamp limit, so only the first
  192 scatter stamps are available there. Dispatch totals and fallback
  counts are recorded independently.

Fresh captures used all 8,294,400 output pixels. `tools/pixel_compare.py`
ran with stride 1. Its threshold is the **sum** of absolute R, G and B
differences at each pixel. Max channel is the largest individual channel
difference in the entire frame on the 0 to 255 scale.

| Pair | Frame | Changed at all | Sum above 6 | Max channel |
| --- | ---: | ---: | ---: | ---: |
| Full control vs final | 65 | 12,251 | 25 | 19 |
| Full control vs final | 280 | 356 | 0 | 1 |
| Stock HEAD vs final at original radius | 65 | 161 | 23 | 21 |
| Final repeated | 65 | 140 | 0 | 1 |
| Full control vs final with size gate off | 65 | 161 | 4 | 5 |
| Size gate off vs 0.45 | 65 | 12,270 | 27 | 21 |

These are measured differences. The size cutoff deliberately removes
subpixel geometry and exact pixel equality is not claimed. A preliminary
capture missing terrain detail and reflection work was excluded. Its
cause was not established. All retained captures passed explicit checks
for terrain detail, the reflection pass and resolved lighting. The default
startup logged SDSM off with no fitted range. A separate opt-in check
logged the adaptive split range and valid depth statistics.

The focused suites passed 568 CPU checks and 344 strict GPU checks.
All six changed SPIR-V modules validated against Vulkan 1.3.
All 166 CTest targets and eight text-integrity tests passed. The tools
suite ran 552 tests with three skips for POSIX permissions, symlink
availability and GCC/Clang detection. The skipped memory detector test
also passed when compiled directly with MSVC.

## Reproduce

Use two isolated Ninja Release builds with the same compiler, DXC
options and Vulkan pipeline cache. Build `Benchmark` explicitly. Keep
each executable with its matching `engine-shaders.pak` and runtime DLLs.
The stress scenario pins the camera, velocity, frame count, GI, volume,
SDSM, output, render scale, placement and shading settings.

```powershell
$cache = (Resolve-Path out/cache).Path
python tools/perf_harness.py bench --scenario island-canopy-stress --content-dir out/island --exe out/package-hull-pr/Benchmark.exe --repeat 5 --output out/perf/replay-full --env "TOURMALINE_PIPELINE_CACHE_DIR=$cache"
```

The local replay script in the evidence bundle expects to live in
`out/replay-resident.ps1`. Run it with `-Coverage full` or `-Coverage local`
on this machine. It uses the staged executables and writes a new report
directory for each comparison.

For the stock-radius comparison, set `TOURMALINE_CANOPY_FULL=0` on both
executables. For the coverage control, apply `resident-head-control.patch`
from the evidence bundle to a clean detached copy of HEAD. Check both
`painted=471` and `published=471 required=471` in the logs. Stock HEAD
ignores the new environment settings and cannot serve as a full-coverage
control by itself. Compare matching reports with
`python tools/perf_harness.py compare --baseline OLD/result.json --candidate NEW/result.json`.
The original timing runs used `island-flight` plus explicit pins. Use the
same scenario ID on both sides when replaying.

The diagnostic patches in the evidence bundle add a readback for the
fixed six-view, 24-bin stress scene. Apply only to the matching checkout
and use a separate executable. The hashes sort visible IDs within each
bin and include candidate index and incoming/outgoing fade bits. They
are independent of append order. Never use these runs as timing samples.
