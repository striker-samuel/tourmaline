# GPU-scene task/mesh raster path

[WorldRenderer](../engine/src/Renderer/WorldRenderer.cpp) uses task and
mesh shaders for eligible GPU-scene geometry on devices supporting both
features. This path defaults on. Indexed draws cover the native geometry
outside the meshlet range.

Set `TOURMALINE_GPU_SCENE_TASK_MESH=0` to opt out. The separate
`TOURMALINE_GPU_SCENE_INDEXED_MESHLETS=1` option takes precedence and
requests indexed meshlet compaction. Leave that option unset for a
whole-submesh comparison. See [geometry path selection](gpu_scene_geometry_paths.md#4-path-selection-and-engagement)
for the full selection table.

When the renderer attempts task/mesh preparation on supported hardware,
a failed eligibility check or failed `Prepare` reports
`[GpuSceneTaskMesh] FATAL` and aborts. Check the reported condition
before retrying. Unsupported devices use indexed rasterization.

## Dispatch model

After GPU instance culling, LOD selection, and submesh work generation:

1. Resolve the per-flight geometry alias and meshlet range. The CPU
   checks geometry compatibility, residency and program availability.
   A submesh with more than 1,024 meshlets can span multiple groups.
2. Split each work item's meshlet range into groups of at most 32.
   Each group carries the original work slot, first cluster, cluster
   count and raster PSO class.
3. `gpu_scene_task_group_count.cs.hlsl` ranks rows within their 256-row
   blocks. `gpu_scene_task_dispatch.cs.hlsl` scans the block totals, writes
   four (first, count) pairs and emits four 12-byte
   `VkDrawMeshTasksIndirectCommandEXT` commands using the device's limits.
4. `gpu_scene_task_group_scatter.cs.hlsl` expands each work row directly
   into its range. Each indirect draw indexes one class in the shared
   group table. A partial final grid row never reaches the next class.
   One task group reads up to 32
   clusters, validates persistent instance slot + generation and geometry
   residency, and runs conservative camera-relative sphere/frustum and
   optional cone culling. Its workgroup payload contains surviving cluster
   IDs and original work-slot identity.
5. `DispatchMesh(survivors, 1, 1, payload)` in the HLSL amplification
   shader, then let each mesh workgroup decode one
   cluster, pull shared vertices/indices, transform into the relative view,
   and emit triangles with the existing fragment-shader varying ABI.
6. Keep masked/double-sided PSO distinctions and separate indexed fallback.
   Reuse the same visibility-view freeze semantics and ensure optional
   Hi-Z agrees with the current depth pyramid.

## Important constraints

- Task shader culling eliminates mesh shader invocations for rejected
  clusters, **not** the initial task-stage scheduling cost.
- A task shader does not dynamically create global Vulkan draw commands.
  The dedicated compute dispatch-args shader generates them beforehand.
- The [task shader](../engine/shaders/gpu_scene_meshlet.task.hlsl) uses
  `WavePrefixCountBits` and `WaveActiveCountBits` to compact survivors.
  The group synchronizes payload writes before calling `DispatchMesh`
  uniformly with the survivor count.
- The [mesh shader](../engine/shaders/gpu_scene_meshlet.mesh.hlsl) pulls
  unique vertices and decodes local triangle indices. Its
  [output limits](../engine/shaders/gpu_scene_task_mesh.hlsli) are
  **64 vertices and 96 triangles per meshlet**.
- A task group must never cross a material/PSO or instance work boundary.
- The old indexed-compact path's 1,024-meshlet-per-registration gate is
  not a limit for task work: a 4,096-meshlet submesh requires 128 task
  groups. Enforce a total task-group capacity and check 64-bit prefix
  arithmetic instead of dropping large valid registrations.
- [`TaskMeshRuntime::Prepare`](../engine/include/Engine/Renderer/gpu_scene_task_mesh_runtime.h)
  sizes the group buffer from `workCapacity * ceil(worstMeshlets / 32)`.
  It uses a smaller nonzero per-instance bound when available. The final
  bound must lie between 1 and 16,777,216 groups.

## Runtime integration

The default producer counts, scans and scatters groups. The
[atomic append option](gpu_scene_geometry_paths.md#5-candidate-e--wave-aggregated-atomic-append-taskmesh)
replaces those steps. Both paths generate indirect arguments on the GPU.
The stable producer gives each class a contiguous span in work order.
The append path uses a shared unsorted span, so every active class
visits the full list and filters its groups in the task shader.

The depth, G-buffer and Main passes consume the prepared graphics data.
When task/mesh temporal visibility is ready, the seed and remainder
phases build the current survivor set for Main. Indexed whole-submesh
commands exclude geometry below the task/mesh boundary to prevent
duplicate draws.

### Diagnosing a slow camera path

For an A/B test of task/mesh visibility use
`TOURMALINE_GPU_SCENE_TASK_TEMPORAL=0`. The similarly named
`TOURMALINE_GPU_SCENE_TEMPORAL` controls the indexed path. Check
`[TaskMeshDiag]` at frame 30 for both readiness and activation, then
look for the seed and remainder in the GPU pass trace. A task/mesh
label alone confirms the draw backend, not temporal visibility.

In a six-launch diagnostic on the Highlands forest view, disabling
task/mesh temporal visibility raised repeat Lit loop p95 from 9.81
to 29.14 ms. GPU p95 rose from 7.21 to 25.98 ms. At the sampled frames
of the first launch, Main averaged 0.92 versus 11.19 ms, motion
vectors 0.19 versus 4.11 ms and combined task depth 0.58 versus 4.99
ms. The RTX 5070 Ti rendered a 1147 × 860 viewport. The first launch
of each configuration used the shared cache and had a loop p95 of
9.67 and 29.21 ms respectively. Repeat results are the median of the
other two launches. Frame 30 of the earlier slow 4K forest runs had
the temporal path active. Keep that comparison separate from this
deliberate opt-out.

### Switching between editing and Lit views

Main can initialize while a cheap preview has motion vectors disabled.
The mesh motion program initializes on the first frame with the task and
motion fragment stages available. A task frame uses the mesh motion pass
for meshlets and indexed motion only for a native suffix. If only indexed
motion is available, the renderer keeps the complete indexed stream for
the view. A suffix-only draw would lose motion on meshlets. With no
batched motion program, the direct fallback still covers the full view.

To inspect the raw RG16F velocity image, set `TOURMALINE_MOTION_DUMP`
to a writable file before launch. The graph releases a written target
for transfer after its consumers. The renderer downloads it at the next
frame boundary and flushes the last pending image at shutdown. Unlit
frames without motion skip the dump. This diagnostic overwrites the
file and stalls the GPU, so keep it off for timing. For pixel comparisons,
use the same camera pose, prior pose and temporal jitter phase.

On the private Highlands scene (405,535 source nodes, RTX 5070 Ti),
the editor started in Unlit and entered Lit from a low forest camera.
The 1920 × 1080 editor window had a 1147 × 860 Lit viewport. Both
procedural task paths were enabled. The old path selected indexed
motion even with all visible work in the task stream. A separate GPU
trace measured 0.645 ms for motion before and 0.189 ms after.

The table reports frame p95 in milliseconds from 299 settled Lit
frames per launch, without tracing, validation or image downloads.
Each route alternated six launches in A, B, B, A, A, B order with
the same Vulkan cache. Repeats show the median of the final two runs
of each build. The moving camera travelled about 12 m.

| Camera | First launch before / after | Repeat before / after | Repeat GPU before / after |
| --- | ---: | ---: | ---: |
| Fixed | 10.55 / 10.20 | 10.52 / 10.21 | 7.86 / 7.44 |
| Moving | 10.61 / 10.26 | 10.82 / 10.27 | 7.57 / 7.08 |

In a separate synchronization validation run, the final moving frame
matched the always-Lit reference byte for byte across 986,420 RG16F
pixels. Hiding the motion mesh shader in a test build selected full
indexed motion and produced the same image.

## Sorted transparency

The default `TOURMALINE_TRANSPARENCY=gpu_sorted` uses a single compute
pipeline to cull, compact and sort compatible StandardLit blends. A stable
radix sort visits all 32 bits of squared camera distance in eight passes.
Equal keys keep source order. The last pass emits indexed commands and
instance references for one counted draw with the existing lit shaders.
The CPU uploads source bounds on revision changes and supplies resident
LOD overrides for multi-level meshes each frame.

For mixed single- and double-sided glass, the two-sided pipeline uses a
flat flag to discard single-sided back faces. Different blend equations,
write masks or other raster state, multi-surface meshes or unavailable
counted draws route the entire list through the CPU. Set
`TOURMALINE_TRANSPARENCY=sorted_indirect` for CPU sorting with adjacent
compatible draws batched, or `direct` for reference submission.
`TOURMALINE_BLEND_AUDIT=1` synchronously checks the emitted GPU commands
against the CPU at frame 60. Leave it unset for timing runs.

To compare glass and alpha-blended decals with the underlying surface,
capture the same view with `TOURMALINE_BLENDED_GEOMETRY=0`. This sets
the initial state of the debug panel's **Hide transparent** control.
Opaque and masked meshes stay visible. The switch leaves particles and
water alone. The `transparent gpu` timing in Main covers scene draws
for the sorted, bucket and direct paths. It excludes the separate sort
dispatches. A counted draw can have zero survivors.

## Directional shadow depth

The flat GPU Scene PCF path compacts eligible shadow draws into existing
depth pipeline bins when counted indirect draws are available. The draw
builder also clears its counters. Each cascade can reuse a rendered atlas
tile while its projection, receiver tests, camera, caster revisions,
texture bindings and atlas resources still match. Changes redraw the
affected tiles. Skinned, placement, interleaved, shadow Hi-Z and EVSM
paths bypass reuse. Set `TOURMALINE_SHADOW_CACHE=0` to force fresh depth.
The `[CascadeDepth]` trace reports reuse and validity as cascade bit masks.

## Validation checklist

- Compare the reflected HLSL layout with the
  [C++ ABI](../engine/include/Engine/Renderer/gpu_scene_task_mesh_abi.h).
  The 64-byte prefix starts at byte 0 and the 48-byte tail at byte 192.
- Run `gpu_scene_task_mesh_tests` and the standard renderer tests.
  On mesh-capable hardware, `placement_gpu_tests` compares the actual
  class ranges, indirect commands and group records with the CPU plan.
  It covers short tails, 4096 blocks, missing geometry, empty classes,
  the append producer and rejection on insufficient grid or buffer capacity.
- Capture depth/G-buffer/Main pixel parity against the whole-submesh
  indexed reference, including opaque, masked, double-sided and
  alpha-to-coverage material variants.
- Exercise both 32- and 64-lane subgroup hardware; culling-freeze,
  camera-origin precision, large (1,025+/4,096) meshlet submeshes,
  mesh stream republish, and invalid LOD residency.
- Exercise capacity overflow and invalid task/mesh inputs. Confirm the
  diagnostic identifies the failed check. Verify the separately selected
  indexed paths for missing or duplicate draws.
- Capture Vulkan synchronization and task/mesh validation with GPU tools,
  then benchmark against indexed draws on the grid and Sponza scenes.

## Initial reference tests

The [CPU oracle](../engine/include/Engine/Renderer/gpu_scene_task_mesh.h)
covers 32/33/1,025/4,096 boundaries, class separation, work-slot identity,
whole-submesh fallback in the reference model and all-or-nothing overflow.
GPU image parity and performance require separate measurements.

## Forest measurements, 29 December 2026

The [Highlands walk and flight](rt_placement_hulls.md#tree-root-culling-29-december-2026)
used the same cook, LODs, camera paths and foliage settings before and after
the GPU Scene change. The walk used one vegetation coverage pass, the
flight two. Both used procedural task/mesh for solid trees. Three GPU
Scene raster classes were active. The old producer sent the whole task
list to each of those classes on every draw.

The RTX 5070 Ti rendered 2880 × 1620 with linear scaling to 3840 × 2160,
AA and DLSS off, immediate presentation in a hidden window, live DDGI,
ray-traced sunlight, SSR and volumetric fog. Each variant ran five times
in alternating order with the shared Vulkan cache. Each run measured 356
frames after ten warmup frames. GPU statistics use the last 300 of 354
retired samples. Times below are in milliseconds. Repeats show the
median of the four remaining per-run statistics.

| Route | Task list | First loop p50 / p95 | First GPU p50 / p95 | Repeat loop p50 / p95 / p99 | Repeat GPU p50 / p95 |
| --- | --- | --- | --- | --- | --- |
| Walk | Whole | 21.99 / 23.17 | 19.03 / 19.44 | 21.94 / 23.20 / 23.92 | 19.00 / 19.43 |
| Walk | By class | 20.29 / 21.41 | 17.31 / 17.82 | 20.20 / 21.43 / 21.96 | 17.22 / 17.64 |
| Flight | Whole | 17.02 / 18.03 | 14.12 / 14.98 | 16.94 / 18.19 / 18.64 | 14.10 / 15.10 |
| Flight | By class | 15.70 / 16.83 | 12.97 / 13.70 | 15.64 / 16.82 / 17.19 | 12.93 / 13.60 |

| Repeat GPU medians | Raster build | Seed | Mesh depth | Motion | Main | All five per frame |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Walk, whole | 0.236 | 0.654 | 0.904 | 0.628 | 2.517 | 4.941 |
| Walk, by class | 0.211 | 0.254 | 0.424 | 0.224 | 2.121 | 3.234 |
| Flight, whole | 0.207 | 0.520 | 0.720 | 0.492 | 2.431 | 4.357 |
| Flight, by class | 0.186 | 0.212 | 0.343 | 0.186 | 2.176 | 3.094 |

Startup frame one falls outside the measured interval. The first run and
repeat median were 467 / 449 ms and 570 / 454 ms for the whole and
partitioned walks, 471 / 434 ms and 432 / 452 ms for the flights. Earlier
diagnostics had already used the shared cache. These are warm launches.
Neither route achieved the 8 ms target. The walking route still spends
5.21 ms in the four shadow cascades.

At flight frames 75, 210 and 340 the largest absolute RGB channel change
was 1/255. Walk frame 32 also peaked at 1/255. Frames 191 and 344 each
had one pixel above 4/255, both at 5/255. Six comparisons can detect
large omissions but do not prove parity for every camera or device.
