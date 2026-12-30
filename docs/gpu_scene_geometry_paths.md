# GPU-scene geometry pipeline

The renderer can issue CPU-selected draws directly or use GPU-scene
culling to generate indexed and task/mesh draws. This guide covers how
the renderer selects each path and the limits that apply. See also
[PSO prefix compaction](gpu_scene_pso_prefix_compaction.md) and
[barrier and HZB optimizations](gpu_scene_barrier_hzb_optimization.md).

## 1. At a glance

```text
 A. Direct rendering -> CPU selection and indexed draws

 GPU-scene raster
   CPU coarse selection (leaf frustum test, per leaf)
   -> GPU instance cull (per instance, frustum + Hi-Z)
   -> compact count/prefix/scatter (visible instances -> dense verdict stream)
   -> work select (persistent submesh/LOD resolution -> work records)
   -> work scan/scatter (work records -> dense work stream)
   -> B. whole-submesh indexed draws (eight bins)
      C. task/mesh for cooked meshlets, plus B for remaining geometry
      D. indexed meshlets (opt-in compaction)
```

The GPU-scene raster cutover is a **live member** `m_gpuSceneRasterEnabled`,
initialized once from `TOURMALINE_GPU_SCENE_RASTER` (only `=0` disables it)
and flippable at runtime via the `GPU_SCENE_TOGGLE` keybind — so a scene can
A/B GPU-scene vs direct without a relaunch.

### Repeated static geometry

The diagram above starts at a persistent spatial leaf. With `source -instance`,
the renderer traverses a separate spatial index of placements for Main and
the active directional cascades. It expands their union once on the GPU using
shared prototype transforms. Each view tests just its candidate ranges and
selects LODs independently. See [hierarchical instancing](gpu_scene_scene_prototype.md)
for the range layout. Expanded slots are transient, so the indexed
hierarchy path skips persistent-slot temporal occlusion. Keep this distinction
in mind when comparing the hierarchy with flat task/mesh rendering.

Flattening transforms into persistent instances preserves leaf and mesh
tests. It costs a resident instance per copy of each mesh. Identical native
index ranges share a revision-local geometry ID, keyed by first index, index
count and vertex offset. The task/mesh prefix retains its own IDs. Each
instance keeps its own transform, material, flags and bounds. Combining the
triangles into one mesh would instead give the combined geometry a single
visibility test. The shader table bound in `gpu_scene_geometry_limits.hlsli`
mirrors `kMaxRasterDrawGroups` separately from dispatch dimensions.

### Directional shadow commands

The directional cascade builder maps the eight Main classes into the
three pipelines bound by `RecordGpuCascade`. Opaque classes 0, 1, 4 and 5
share the front-cull pipeline. Masked classes 2 and 6 use back culling.
Masked classes 3 and 7 disable culling. Each command retains its original
work slot in `firstInstance`. This reduces the reserved commands per
cascade from eight to three per work slot, including interleaved batches.
With `TOURMALINE_SHADOW_CASTERS_DIAG=1`, the hierarchy log reports emitted
commands and submitted triangles after detail selection. Both the flat
instance cull and the hierarchy path use
[receiver coverage](gpu_scene_scene_prototype.md#directional-shadow-receivers)
for PCF tiles. Planar reflections and EVSM keep the full light frusta.
Set `TOURMALINE_SHADOW_RECEIVER_CULL=0` to disable that test.

When a flat cascade exceeds one dispatch's capacity, the renderer splits
the selection at leaf boundaries and draws every batch in the same frame.
Each batch has its own indirect buffer and work offsets. The cascade uses
the direct path if any part fails validation or cannot be prepared.
In `[GpuSceneShadow]`, `splitMask` identifies cascades with extra batches.
Check `readyMask` and `overflowMask` for the final outcome. The initial
shared selection can overflow even when all four cascades succeed.

Directional shadow LOD selection measures error in shadow texels. A positive
finite orthographic density permits shadow-only levels even below one texel
per world unit. Main always excludes them.
`TOURMALINE_SHADOW_FAR_LOD_SCALE` scales the allowed error from the base
budget in cascade zero to the requested multiplier in the last cascade.
The interpolation weight is the squared normalized cascade index. The
default is 1. Values below 1 or invalid values leave the budget unchanged.
A larger budget only helps when a coarser resident level is available.
Benchmark exports preserve the receiver switch and the scale.

### Optional detail thresholds

Both settings default to zero and accept finite nonnegative numbers. They
operate during GPU work selection after individual mesh culling, on both
expanded and persistent instances. They do not reduce the expansion budget
or require new assets. Benchmark exports preserve positive values.

| Environment variable | Effect |
|---|---|
| `TOURMALINE_GPU_SCENE_MIN_PIXELS` | With LOD enabled, skip Main work below an estimated sphere diameter in render pixels. Uses the existing LOD distance to the sphere surface and vertical FOV. |
| `TOURMALINE_SHADOW_MIN_CASTER_TEXELS` | Skip directional shadow work below a sphere diameter in that cascade's texels. The radius threshold uses an upper bound on the light projection scale. Main visibility stays independent. |

These are quality controls. The Main estimate can differ from actual screen
coverage near the edges. Small details can disappear abruptly during motion,
and omitted casters can lighten interiors or cause changes at cascade splits.
Test a moving camera and interior views before choosing thresholds. Skinned,
forced-direct, forced-LOD0 and highlighted instances bypass these filters.
For a matched indexed comparison, set `TOURMALINE_GPU_SCENE_TASK_MESH=0`,
`TOURMALINE_GPU_SCENE_MESHLETS=0` and `TOURMALINE_GPU_SCENE_TEMPORAL=0` on
both layouts, then test the normal backend separately.

## 2. The shared cull chain

`RecordGpuSceneCullChain` (`WorldRenderer.cpp`) is the common prefix for every
GPU-scene publish path. Stage -> kernel -> outputs:

| # | kernel (shader) | output | dispatch | skipped when |
|---|---|---|---|---|
| 1 | `gpu_scene_instance_cull` | per-instance verdicts + optional fused group counts | `candidateCount/64` groups | — |
| 2 | `gpu_scene_compact_count` | per-group visible counts | `candidateCount/64` | `GpuSceneFusedCount()` (candidate B) |
| 3 | `gpu_scene_compact_prefix` | exclusive scan -> candidate offsets | 1 | — |
| 4 | `gpu_scene_compact_scatter` | dense compact verdict stream | `candidateCount/64` | — |
| 5 | `gpu_scene_work_select` | work records (persistent submesh/LOD) | `candidateCount/64` | — |
| 6a | `gpu_scene_work_prefix_block` | block sums | `workCapacity/256` | — |
| 6b | `gpu_scene_work_prefix_groups` | exclusive scan -> block bases | 1 | — |
| 6c | `gpu_scene_work_prefix_add` | offsets[i] += base | `workCapacity/256` | `GpuSceneFusedWorkAdd()` (candidate C) |
| 7 | `gpu_scene_work_scatter` | dense work stream (`work[i]`, `workOffsets`) | `workCapacity/256` | — |

Barriers between stages are `GpuSceneComputeDependency` — scoped compute
barriers under `TOURMALINE_GPU_SCENE_SCOPED_BARRIERS=1` (candidate A), else
global memory barriers.

GPU-scene paths B, C and D consume `work[i]` and `workOffsets[i]`.
`workOffsets[sceneCandidateCount]` is the exact GPU live count.

## 3. Publish paths

### A. Direct (legacy)

The CPU selects and records indexed draws directly when GPU-scene raster
is disabled or the view is ineligible. This path bypasses the GPU-scene
cull chain. The retired GfxFilter dispatch is separate from direct draws.

### B. GPU-scene indexed (8-bin whole-submesh)

The Vulkan-1.3 fallback that owns any mesh without cooked meshlet data (the
"native-suffix" subset), and the whole scene when neither task/mesh nor
meshlet-compact engages.

- Producer: `gpu_scene_raster_build` (`rasterProgram`, 1 dispatch,
  `ceil(commandCapacity/128)` groups) writes `VkDrawIndexedIndirectCommand`
  rows into `kRasterPipelineClassCount` **fixed-stride** bins.
- **8 bins**, not 4: `(doubleSided, masked, projectLit)` = `2*2*2` classes
  (`gpu_scene_raster.h`). Each bin is a contiguous `workCapacity`-sized range;
  `firstInstance` stays the original work slot, so the raster VS
  (`work[SV_InstanceID]`) and the temporal identity contract hold.
- Draw: `VkDrawIndexedIndirect` (not `*Count` — the bins are fixed-stride,
  the CPU knows the stride).

### C. GPU-scene task/mesh (canonical)

The default geometry path on mesh-shader hardware. It owns the meshlet subset;
the indexed path (B) still draws the native-suffix remainder via
`rasterPush.meshletBoundary`.

In a single-sample editor viewport, the task shader can reject a meshlet
when its projected sphere falls between pixel centers. It uses the current
raster projection and internal extent, including jitter and wind expansion.
The depth seed retests the current bounds. Main and motion can reuse the
current visibility mask. Skinned geometry, invalid bounds and bounds that
cross the eye plane bypass this test. Wireframe and profiles that allow
MSAA keep their original coverage rules. This optimization is independent
of the optional minimum-size threshold.

- Three dispatches produce the table. `task_group_count` computes a local
  rank and four totals per 256 work rows. `task_dispatch` converts those
  totals to absolute bases and fills the four indirect grids.
  `task_group_scatter` expands each row in place within its class.
- Every depth, color and motion consumer submits a separate indirect command
  per active class. Each command visits only its own range. The CPU never
  reads back the live counts. A zero count leaves the corresponding draw empty.
- Per-flight scratch uses four bytes per work row, 32 bytes for four
  ranges and 16 bytes per block. The group and history capacities are unchanged.
- Four raster classes (coverage/culling only: opaque / double-sided / masked /
  masked-double-sided). ProjectLit materials fail the task/mesh eligibility
  check. For failure handling and the indexed alternatives, see §4.

### D. GPU-scene indexed meshlets (opt-in)

A dense-candidate path: `meshlet_candidate_count/scatter` then the #301 PSO
prefix (`meshlet_pso_count` -> `pso_prefix_scan` -> `meshlet_pso_scatter`) into
4 per-class command bins consumed by `VkDrawIndexedIndirectCount` (the class
counts are read device-side from `classCounts`).

Set `TOURMALINE_GPU_SCENE_INDEXED_MESHLETS=1` to request this path.
It has its own `PrepareMeshletCompact` step and can use temporal visibility.
The renderer selects the compacted command stream when preparation succeeds.

## 4. Path selection and engagement

GPU-scene raster defaults on. A view needs eligible geometry, ready raster
and GI programs, and a supported view mode. Wireframe, ShaderLOD and the
separate validation mode disable production GPU-scene raster for that view.

For eligible work, [WorldRenderer](../engine/src/Renderer/WorldRenderer.cpp)
uses the following selection rules. The table assumes the meshlet compact
switch is at its default, enabled.

| Mesh shader support | Indexed meshlets requested | Task/mesh setting | Result |
|---|---|---|---|
| Yes | Yes | Any | Register cooked meshlets and try indexed meshlet compaction (D). |
| Yes | No | Unset or nonzero | Register cooked meshlets and prepare task/mesh (C). Whole-submesh draws (B) cover the native suffix. |
| Yes | No | `0` | Skip cooked meshlet registration and use whole-submesh draws (B). |
| No | Either | Any | Cooked meshlet registration is unavailable. Use whole-submesh draws (B). |

`GpuSceneCookedMeshletsWanted()` requires mesh shader support even for
the indexed meshlet option. Requesting indexed meshlets suppresses
task/mesh. Compaction also needs compatible geometry IDs, resident
indexed ranges, the compute programs, valid meshlet data and sufficient
capacity. If compaction is disabled or fails to prepare, ready indexed
raster work uses the eight whole-submesh bins.

**Task/mesh failure.** Once the renderer reaches task/mesh preparation
with the backend enabled on supported hardware, a failed eligibility
check or failed `Prepare` aborts the process. The diagnostic names the
failed condition, for example a missing program or incompatible geometry.

```text
[GpuSceneTaskMesh] FATAL: task/mesh path enabled but cannot engage: <reason>
  (opt out with TOURMALINE_GPU_SCENE_TASK_MESH=0)
```

For a whole-submesh baseline, set `TOURMALINE_GPU_SCENE_TASK_MESH=0`
and leave `TOURMALINE_GPU_SCENE_INDEXED_MESHLETS` unset. Setting
`TOURMALINE_GPU_SCENE_MESHLETS=0` alone only disables compaction.

## 5. Candidate E — wave-aggregated atomic append (task/mesh)

Set `TOURMALINE_GPU_SCENE_ATOMIC_APPEND=1` to test this alternative.
The default uses the stable prefix. Both paths use the same indirect fill
kernel and three dispatches, separated by two compute dependencies.

1. `task_group_clear` zeroes `ranges[0].y`.
2. `task_group_append` reserves space with one `InterlockedAdd` per active
   wave. Each row emits consecutive groups into the unsorted table.
3. `task_dispatch` receives zero blocks and broadcasts the final counter
   as a whole-table range to every class. Each task checks the actual class
   before accepting a group.

The original Bistro comparison measured 1,507,865 drawn triangles on both
paths with the earlier whole-table prefix. Those timings predate class ranges.
`PlacementGpuTests` now reads back the groups, ranges and commands from the
production compute chain on mesh-capable devices. It compares all fields
against `TaskMeshletPlan`, sorting the append output for the comparison.

## 6. Trade-offs

| Axis | Prefix (count/scan/scatter) | Atomic append (candidate E) |
|---|---|---|
| Task production | count, dispatch, scatter | clear, append, dispatch |
| Global atomics | none (block-local reductions) | one `InterlockedAdd` per active wave |
| Order determinism | fully deterministic (stable block scan) | non-deterministic across waves (stable within a row) |
| Scratch written | ranks and in-place block totals | counter word only |
| Contention | none | single shared counter word |
| Groups visited per active class | matching range only | entire table |

| Axis | Direct | GPU-scene (any publish path) |
|---|---|---|
| Cull authority | CPU | GPU (compute) |
| CPU load | high (per-draw record + submit) | low (coarse leaf selection only) |
| GPU load | draw-bound | cull + draw |
| Small-scene winner | direct (GPU-scene pays a fixed CPU orchestration tax) | — |
| Large-scene winner | — | GPU-scene (CPU cull is the bottleneck) |

The direct-vs-GPU-scene crossover is scene-size dependent: on the bistro the
direct path still wins end-to-end because the GPU-scene's CPU orchestration tax
outweighs its GPU cull savings; the candidates A/B/C/D/E all attack the **GPU**
side and do not by themselves move that crossover.

## 7. Limits

| Limit | Value | Where |
|---|---|---|
| Raster draw groups (meshes/geometry/aliases) | `kMaxRasterDrawGroups = 524288` | `gpu_scene_raster.h` |
| Raster pipeline classes (indexed) | `kRasterPipelineClassCount = 8` | `gpu_scene_raster.h` |
| PSO prefix classes (task/mesh + meshlet) | `kPsoPrefixClasses = 4` | `gpu_scene_pso_prefix.h` |
| Work rows | `GS_MAX_WORK = 1048576` | `gpu_scene_task_mesh.hlsli` |
| Dense candidate cap | `kMeshletCandidateLimit = 1048576` | `gpu_scene_meshlet_prefix.h` |
| Task-group worst-case bound | `MaxTaskGroups = 16777216` | `gpu_scene_task_mesh_runtime.h` |
| Clusters | `GS_MAX_CLUSTERS = 4194304` | `gpu_scene_task_mesh.hlsli` |
| Instances | `GS_MAX_INSTANCES = 4194304` | `gpu_scene_task_mesh.hlsli` |
| Geometry rows (task/mesh HLSL) | `GS_MAX_GEO = 524288` | `gpu_scene_geometry_limits.hlsli` |
| Cluster index words (static monoblock) | `GS_MAX_INDEX_WORDS = 2^29` (2048 MiB) | `gpu_scene_task_mesh.hlsli` |
| Vertices | `GS_MAX_VERTICES = 44739242` | `gpu_scene_task_mesh.hlsli` |
| Clusters per task group | `GS_TASK_THREADS = 32` | `gpu_scene_task_mesh.hlsli` |
| CPU cluster triangle capacity | `kMaxClusterTris = 128` | `gpu_scene_static.h` |
| Mesh shader outputs per meshlet | 64 vertices, 96 triangles | `gpu_scene_task_mesh.hlsli` |

Both [task-group count](../engine/shaders/gpu_scene_task_group_count.cs.hlsl)
and [scatter](../engine/shaders/gpu_scene_task_group_scatter.cs.hlsl) check
the shared [`GS_MAX_GEO`](../engine/shaders/gpu_scene_geometry_limits.hlsli)
limit of 524,288 rows and the supplied mesh count.

## Visibility and counted draws

**Quality → Geometry → Visibility and occlusion** and the **Debug** culling
controls share the same live policy. Resume frozen culling before changing
it. Exporting a benchmark saves these choices. Select a geometry backend
independently of the occlusion strategy.

- **Temporal** uses previous visibility to seed depth with current geometry.
  Task meshlets and indexed draws can opt in separately. Either consumer
  may require the scene pyramid, including an indexed suffix in a mixed scene.
- **Terrain only** builds a reversed-Z minimum pyramid after terrain depth,
  before placement depth. Task meshlets test against that pyramid once and
  write per-group masks for motion and main. Each raster class owns its
  writes even when append mode shares a dispatch window. There is no
  temporal seed, history clear or second scene pyramid. Indexed geometry
  and views without usable terrain depth retain frustum culling.
- **Frustum only** skips scene Hi-Z. Existing cone and sample tests remain
  independent. The terrain patch, placement and mirror controls apply in
  every scene mode. The shared terrain pyramid is built when a consumer
  requests it. Mirror culling requires its own projection. AO, SSR and SSGI
  can still require a pyramid of final camera depth.

The whole-submesh path keeps its sparse work table for compute. A GPU
count, scan and scatter preserve command order within each raster class
and keep the original firstInstance. Depth consumes packed seed and
remainder commands, then motion and main share the final packed list.
Without a temporal split the prepass can use that same final list.
Devices without counted indirect draws and bins above the device limit
use fixed-stride draws.

### Full-canopy island measurements

On an RTX 5070 Ti, the two ForestDescent-gi scenarios used 3840 × 2160
output, 2880 × 1620 internal, SMAA T2X with bilinear scaling, immediate
presentation and a shared pipeline cache. Both used SSAO and SSR with GI
and volumetrics off. The table shows the median frame p95 of three runs
per mode, in milliseconds.

| Scenario | Temporal | Terrain only | Terrain only range |
|---|---:|---:|---:|
| `island-canopy-stress` (600 frames) | 13.71 | 13.39 | 13.31–13.59 |
| `island-meadow` (360 frames) | 17.18 | 16.65 | 16.63–16.82 |

In a separate aerial run, disabling task Hi-Z increased the last main
draw from 1.06 million to 18.32 million task/mesh triangles. The scene
pyramid cost 0.074 ms on average, while main shading grew from 3.07 to
6.70 ms without task occlusion. Indexed temporal was allowed but inactive
in that comparison. Check the last-frame readout when testing a mixed
scene. Terrain only saves the seed and scene pyramid but can draw more
geometry behind buildings.

## 8. Environment toggles

| Variable | Path | Default | Effect |
|---|---|---|---|
| `TOURMALINE_GPU_SCENE_RASTER` | cutover | on | `=0` disables the GPU-scene cutover (direct path) |
| `TOURMALINE_GPU_SCENE_TASK_MESH` | task/mesh | on | `=0` opts out of task/mesh on supported devices |
| `TOURMALINE_GPU_SCENE_INDEXED_MESHLETS` | indexed meshlets | off | `=1` takes precedence over task/mesh and requests cooked meshlet registration |
| `TOURMALINE_GPU_SCENE_MESHLETS` | meshlet compaction | on | `=0` disables the compact path only |
| `TOURMALINE_GPU_SCENE_ATOMIC_APPEND` | candidate E | off | `=1` uses clear+append instead of count/scan/scatter |
| `TOURMALINE_GPU_SCENE_SCOPED_BARRIERS` | candidate A | off | `=1` scoped compute barriers |
| `TOURMALINE_GPU_SCENE_FUSED_COUNT` | candidate B | off | `=1` skip compact-count |
| `TOURMALINE_GPU_SCENE_FUSED_WORK_ADD` | candidate C | off | `=1` skip prefix-add |
| `TOURMALINE_HIZ` | visibility | on | Master gate for visibility pyramids. An explicit `TOURMALINE_CULLFLAGS` mask takes precedence. |
| `TOURMALINE_SCENE_VISIBILITY` | scene | temporal | `frustum`, `terrain` or `temporal` |
| `TOURMALINE_GPU_SCENE_TASK_TEMPORAL` | temporal | on | Task meshlet seed and replay. `TOURMALINE_TASK_NO_HIZ=1` disables task occlusion in either Hi-Z mode. |
| `TOURMALINE_GPU_SCENE_TEMPORAL` | temporal | on | Indexed occlusion, including indexed meshlets |
| `TOURMALINE_TERRAIN_HIZ` | terrain | on | Cull terrain patches |
| `TOURMALINE_PLACEMENT_HIZ` | placement | on | Cull placements against terrain depth |
| `TOURMALINE_MIRROR_HIZ` | mirror | on | Cull reflected canopy against reflected depth |
| `TOURMALINE_HIZ_SPD` | candidate D | off | `=1` single-dispatch SPD MIN pyramid (after verify) |
| `TOURMALINE_HIZ_SPD_VERIFY` | candidate D | off | `=1` compare SPD vs per-mip |

## 9. Validation gates

The merge criteria in `gpu_scene_barrier_hzb_optimization.md` apply: exact
integer/command parity for each opt-in candidate (verdicts, compact counts,
work offsets incl. sentinel, indirect command fields, PSO/class counts,
owner/generation), pixel identity where deterministic, and no missing geometry.
The standard deterministic parity pins are:

```
TOURMALINE_AO=off TOURMALINE_SSR=off TOURMALINE_SSGI=off TOURMALINE_DDGI=off
TOURMALINE_BLOOM_INTENSITY=0 TOURMALINE_VOLUMETRIC=off
TOURMALINE_GPU_SCENE_TEMPORAL=0 TOURMALINE_CONTACT_SHADOWS=off
TOURMALINE_GODRAYS=off
```
