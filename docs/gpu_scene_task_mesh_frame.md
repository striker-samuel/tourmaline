# GPU-scene task/mesh path — frame structure

A reference for the mesh-shader (task/amplification + mesh) rendering path: the
resources it owns, the passes it runs in order, and the cull hierarchy from
coarse spatial cull down to per-meshlet emission. Snapshot of the
`gpu-scene/world-partition-streaming-gpu-update` branch.

> **Historical branch snapshot.** The API and ownership notes below predate
> the #356/#358 indexed geometry cutover and the `tour::` namespace
> flattening. For current defaults and the explicit indexed meshlet
> selector, see [geometry path selection](gpu_scene_geometry_paths.md#4-path-selection-and-engagement).
> The [persistent geometry status](gpu_scene_persistent_geometry.md)
> covers the indexed cutover.

---

## 1. Overview

Static opaque world geometry is drawn GPU-driven. One path owns the *meshleted*
subset (single-surface, resident, filterable meshes) through `DrawMeshTasksIndirect`;
the *native-suffix* subset (multi-surface / non-meshleted / tombstoned) falls to the
indexed raster leg; `InstanceFlagForcedDirect` routes to the legacy CPU leg. The
three legs share one static vertex/index heap, one HZB, and one depth target.

Everything is **camera-relative**: positions are a `DoubleFloat3` (high/low) world
position minus a shared origin, so float32 view/projection math stays accurate at
large world coordinates.

---

## 2. Path selection

At admission (CPU), every static opaque draw item is classified *compatible*
(→ GPU-scene) or not. At dispatch, the mesh-shader path is engaged only when every
gate passes; failure is a loud abort, not a silent fallback:

```
taskReady = g_taskMeshOn && g_rasterMode && g_workReady && g_geoIds
         && g_noProjectLit && g_rangesResident && g_meshShader
         && g_main && g_gi && g_depth && (g_noMasked || g_maskedTwins)
         && g_gbuffer && g_compute
```

- `meshletBoundary = taskReady ? gfx.meshes.size() : 0` — the indexed draw-build
  skips transient ids below the boundary (owned by the mesh shader), leaving only
  the native-suffix subset.
- `dense meshlet` (`meshletCompactReady`) is the fallback when task/mesh is off;
  it does its own frustum+cone cull + PSO compaction into indexed commands.
- The raster temporal (`gpu_scene_raster_seed/hiz_cull/history`) is a separate
  instance-level chain gated on `!meshletCompactActive && rasterDrawActive`
  (its command cap is `4 * 1048576`).

---

## 3. Resources

### Static heaps (`smvk::staticVertexFmtHeap`)

| Buffer | Contents | Cap |
|---|---|---|
| `m_staticVertexPosBuffer` | positions, 3 words/vertex | 33.55M verts by default, shader limit 44.7M |
| `m_staticVertexShadingBuffer` | color / uv / normal / tangent, 4 words/vertex | 33.55M verts by default, shader limit 44.7M |
| `m_staticIndexBlock` / `m_staticIndexBuffer` | uint32 indices | 512 MiB by default, shader limit 2048 MiB |

### Static geometry (`tour::gfx::State : StaticGeometry`)

| CPU vector | GPU buffer | Contents |
|---|---|---|
| `clusters` | `clusterBuffer` | `ClusterConstants` (80 B): `indexOffset`,`triCount`,`vertexOffset`,`vertexCount`,`boundCenter`,`boundRadius`,`coneApex`,`coneCutoff`,`coneAxis`,`triangleOffset` |
| `meshes` | `meshesBuffer` | `Mesh {clusterStart, clusterCount}` (meshlet range per mesh) |
| `meshletVertices` | `meshletVertexBuffer` | unique vertex windows (global ids) |
| `meshletTriangles` | `meshletTriangleBuffer` | 3 packed u8 local ids per uint |
| `filterIndices` | (index heap) | cluster-ordered global vertex ids (indexed raster) |
| `indexedRanges` | — | native indexed ranges (whole submesh) |
| `meshBounds` | `meshBoundsBuffer` | per-mesh union bounds (currently vestigial/empty) |

### GPU-scene database (`m_gpuSceneDatabase`)

| Table | Row | Key fields |
|---|---|---|
| `instances` | `GpuSceneInstance` | `worldPosition` (DoubleFloat3), `basisX/Y/Z`, `localSphere` (xyz center, w radius), `refs` (mesh slot+gen, material, flags), `userData` |
| `meshes` | `GpuSceneMesh` | `firstLod`, `lodCount`, `residentMask`, `flags` |
| `lods` | `GpuSceneLod` | `firstSubmesh`, `submeshCount`, `simplifyError`, `flags` |
| `submeshes` | `GpuSceneSubmesh` | `geometryId`, `materialId`, `pipelineGroup`, `passMask` |
| `leaves` / `leafMembers` | spatial BVH | conservative full-chain bounds |

### Persistent geometry (`m_gpuScenePersistentGeometry`)

| Buffer | Contents |
|---|---|
| `geometry` | `IndexedGeometry {indexCount, firstIndex, vertexOffset, flags}` (stable descriptor slots) |
| `aliases` | transient `geometryId` → persistent slot |

### Work buffers (per-flight, `CandidateValidator`)

| Buffer | Contents |
|---|---|
| `workOutput` | `SceneSubmeshWork {identity, detail}` rows — `identity=(instanceSlot, generation, geometryId, materialId)`, `detail=(lod, submeshSlot, rasterClass, passMask)` |
| `workOffsets` | prefix scan; `workOffsets[candidateCount]` = total work rows |
| `workChoices` / `workCounts` | work-select intermediate |

### Task/mesh runtime (`TaskMeshRuntime`, per-flight)

| Buffer | Contents |
|---|---|
| `groups` | `TaskMeshGpuGroup {workSlot, firstCluster, clusterCount, rasterClass}` |
| `ranks` | first group within a work row's class and block, or `UINT_MAX` for rejected work |
| `offsets` | four (first, count) pairs, then one four-class prefix per 256 work rows |
| `indirect` | 4 × `TaskMeshIndirectCommand` (x,y,z) — one per raster class |
| `params` | `TaskMeshGpuParams` (240 B) — all the BDA + counts/flags |
| `history` | one visibility mask per task group (`historyCurrent` / `historyPrevious`) |

### View / HiZ

| Buffer | Contents |
|---|---|
| `cullView` (`m_gpuSceneMeshletViewBuffers`) | `MeshletCullViewData {origin, planes[6]}` |
| `rasterView` (`m_gpuSceneRasterView`) | `RasterViewData {relativeViewProjection, origin}` |
| `hizDepth` | seed-only depth target |
| `hiz` | reversed-Z MIN pyramid (`smvk::gfx::Hiz`) |

---

## 4. Frame passes (order)

CPU setup:

1. **Scene bounds + camera framing** (`WorldRenderer` ~2499). Authored camera wins;
   else open-world / interior / fit-view heuristic. `TOURMALINE_CAM_POS/FWD/YAW`
   pins override all.
2. **Admission** (~12130): classify each static opaque draw item `compatible`
   (→ GPU-scene) or not; produce `m_gpuSceneRasterCompatibleCount`, transparent
   counts, ProjectLit counts.
3. **Physical indexed ranges** (~10709): `RefreshGpuScenePhysicalIndexedRanges` maps
   world mesh/LOD → gfx mesh id (meshleted) or native suffix id (multi-surface /
   tombstoned).
4. **Persistent geometry** (~12103): `PersistentGeometryRegistry::Synchronize` +
   `PersistentIndexedGeometryPublisher::Publish` (geometry + alias tables).

GPU compute chain (work production):

5. **Instance cull** — `gpu_scene_instance_cull.cs.hlsl` / `gpu_scene_fused_cull.cs.hlsl`:
   per-instance frustum cull (leaf → member) → compact verdicts.
6. **Work select** — `gpu_scene_work_select.cs.hlsl`: per visible instance, select the
   coarsest in-budget resident LOD, count valid submeshes → choices + demand.
7. **Work prefix scan** — `gpu_scene_work_prefix_{block,groups,add}.cs.hlsl`.
8. **Work scatter** — `gpu_scene_work_scatter.cs.hlsl`: choices → `work` rows
   (instance × submesh, carrying `geometryId`).
9. **Raster draw build** — `gpu_scene_raster_work_drawbuild.cs.hlsl`: indexed
   commands for the native-suffix subset (`meshletBoundary` skips the meshleted ids).

GPU compute chain (task-group production):

10. **Count and rank** in `gpu_scene_task_group_count.cs.hlsl`. Each work
    row contributes `ceil(clusterCount/32)` to one of four raster classes.
    A 256-lane scan gives each row its local rank and writes the block totals.
11. **Scan blocks and fill commands** in `gpu_scene_task_dispatch.cs.hlsl`.
    A single group scans up to 4096 blocks, replaces their totals with
    absolute class bases and writes one indirect grid per class. An invalid
    grid or an excessive total disables all four draws together.
12. **Scatter** in `gpu_scene_task_group_scatter.cs.hlsl`. A lane expands a
    work row starting at its block's class base plus its rank. This preserves
    work order within each class, including submeshes above 1024 meshlets.
13. **Consume class ranges** in `gpu_scene_meshlet.task.hlsl`. The raster
    class selects a span. Each task rejects padding in the last grid row
    before using the absolute group index for both geometry and history.
    The [optional append path](gpu_scene_geometry_paths.md) shares one
    unsorted span across all classes and retains the class check.

Pre-Main (temporal seed / HiZ):

14. **Temporal clear** — clear the acquired flight's visibility masks.
15. **Seed** — `gpu_scene_meshlet.task.hlsl` phase 1 (`keep = prior`) →
    `gpu_scene_meshlet.mesh.hlsl` depth-only, into `hizDepth`.
16. **HZB build** — `GfxRenderer::AppendHizPasses`: MIN pyramid from `hizDepth`.
17. **Remainder** tests all candidates against the seed HZB, publishes visibility
    and emits depth for new survivors.

Main:

18. **Main opaque** reads the current masks for full shading.
19. **Indexed raster** — the native-suffix subset (`!sceneTaskActive || sceneNativeSuffix`).
20. Lighting / transparent / post.

---

## 5. Cull hierarchy (coarse → fine)

| Stage | Where | Test | Bound |
|---|---|---|---|
| Leaf spatial cull | `SelectPassedInstanceRangesFrame` (CPU) | leaf frustum | leaf `worldCenter`/`halfExtents` |
| Instance cull | `gpu_scene_instance_cull` / `fused_cull` | instance frustum | `inst.localSphere` |
| LOD select | `gpu_scene_work_select` | per-instance LOD + submesh count | `simplifyError` / pixel budget |
| (instance-level HiZ — tried, reverted) | task shader | whole-instance occlusion | `inst.localSphere` (loose → no-op) |
| Task group | `gpu_scene_task_group_{count,scatter}` | 32 meshlets per group | `meshes[id].clusterCount` |
| Meshlet frustum | task shader `SphereVisible` | 6-plane test | `c.b` (bound sphere) |
| Meshlet cone | task shader `ConeCulled` | normal-cone backface (single-sided only) | `c.c/c.d/c.c.w` |
| Meshlet HiZ | task shader `MeshletOccluded` | HZB occlusion | `c.b` (bound sphere) |
| Temporal | task shader seed/remainder/main | disocclusion + steady-state | per-group visibility masks |
| Mesh emission | `gpu_scene_meshlet.mesh.hlsl` | `SetMeshOutputCounts` | cluster `a.w`/`a.y` |

### The temporal / HiZ flow (seed → HZB → remainder → main)

- **Seed** uses the previous mask to choose lanes for early depth. Each
  selected lane draws its current geometry with its current transform.
  Cold history selects no lanes.
- **HZB** builds a reversed-Z MIN pyramid from this frame's seed depth.
- **Remainder** tests all lanes, including seeds, and publishes one 32-bit
  ballot per group. Only the matching raster class writes. Surviving lanes
  that skipped the seed now draw depth.
- **Main** and any task motion replay consume that completed ballot. A zero
  mask lets them skip even the group descriptor fetch.

Work order and LOD may change between frames. A previous bit predicts only
which depth phase draws a lane. The current mask is valid only for the
same work list within this frame. Indexed meshlet visibility still uses a
separate keyed table.

---

## 6. Known limitations (from the Bistro-grid investigation)

- **Bounds granularity**: Bistro's instances are ~83% sub-pixel (`localSphere.w <
  0.01`); the large ones (~0.7) are loose spheres that poke out past the occluder.
  Result: meshlet-level HiZ culls ~21% on a dense grid, instance-level ~0%.
- **Task-group cap**: the old 1024×1024 indirect grid capped a single dispatch at
  1M task groups (fixed — now device-query).
- **Coarse candidate cap**: `MaxPassedInstanceCandidates = 1M` — a tightly-packed
  32×32 Bistro grid (2.98M instances) exceeds it (`CapacityExceeded`); 16×16 fits.
- **Camera**: authored `createCamera` + `editorSet camera.default` in the tour did
  not resolve (fell back to the open-world heuristic); use `TOURMALINE_CAM_POS/FWD`.

## 7. Key files

- `engine/shaders/gpu_scene_meshlet.task.hlsl` — task cull + temporal phases.
- `engine/shaders/gpu_scene_meshlet.mesh.hlsl` — mesh emission.
- `engine/shaders/gpu_scene_task_group_{count,scatter}.cs.hlsl` — group expansion.
- `engine/shaders/gpu_scene_task_dispatch.cs.hlsl` — indirect fill.
- `engine/shaders/gpu_scene_{work_select,work_scatter,raster_work_drawbuild}.cs.hlsl` — work production.
- `engine/shaders/gpu_scene_raster_{seed,hiz_cull,history}.cs.hlsl` — raster temporal (instance-level).
- `engine/src/Renderer/WorldRenderer.cpp` — admission, inputs (~13266), temporal (~16238), camera (~2499).
- `engine/include/Engine/Renderer/gpu_scene_task_mesh_runtime.h` — `Prepare`, dispatch plan.
- `engine/src/Asset/meshlet.cpp` — meshlet cook + bounds.
