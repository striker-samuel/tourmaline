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
3. By default, generate dense task-group records with
   `gpu_scene_task_group_count.cs.hlsl`, the three-stage prefix scan
   and `gpu_scene_task_group_scatter.cs.hlsl`.
4. Generate four 12-byte `VkDrawMeshTasksIndirectCommandEXT` commands
   using `gpu_scene_task_dispatch.cs.hlsl`, with device-supported x/y
   dimensions and a matching flattened group ID in the task shader.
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
The four raster classes share the group stream and reject groups of
other classes in the task shader.

The depth, G-buffer and Main passes consume the prepared graphics data.
When task/mesh temporal visibility is ready, the seed and remainder
phases build the current survivor set for Main. Indexed whole-submesh
commands exclude geometry below the task/mesh boundary to prevent
duplicate draws.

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
