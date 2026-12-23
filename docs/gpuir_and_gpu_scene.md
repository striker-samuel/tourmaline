# GPUIR and the GPU Scene representation — architecture and implementation

This document is the consolidated design record for Tourmaline's
**GPUIR** architecture and its concrete **GPU Scene** implementation. It
pulls together the per-phase design notes (`docs/gpu_scene_*.md`) and the
authoritative headers/shaders into one reference: the concept, the data
representations, and how the pieces are wired.

---

## 1. What "GPUIR" means

**GPUIR = GPU Indirect Rendering.** It is the architectural north star for
moving the renderer from *CPU-authored draw lists* to *GPU-owned
visibility and draw generation*. The central idea is a hard ownership
boundary between two kinds of state:

| State | Owner | Lifetime | Examples |
|---|---|---|---|
| **Persistent render-scene tables** | CPU (single render/scene thread) | Across frames; edited only on topology/transform changes | mesh, LOD, submesh, instance, leaf rows |
| **Transient visibility + draw commands** | GPU (compute) | Per frame, per view | cull verdicts, compacted work rows, indirect draw args |

The CPU's job shrinks to **publishing what is true about the world**
(identity, bounds, geometry references, transforms) and **reconciling
changes**. The GPU's job is everything *camera-dependent*: coarse leaf
selection, instance culling, LOD selection, submesh/material batching,
prefix-sum compaction, and indirect dispatch.

Three principles are load-bearing and appear in every phase:

1. **The CPU never decides per-object draws.** It chooses coarse spatial
   groups at most; individual instance visibility and draw generation are
   GPU compute.
2. **Persistent identity, never draw-list indices.** Every row has a
   generational slot; every reference carries `(slot, generation)` and is
   validated on the GPU before use. A recycled slot can never alias a stale
   reference.
3. **Large-world coordinate discipline (LWC).** World positions are
   `DoubleFloat3` (double-precision high/low), and all GPU culling/raster
   math is done **camera-relative** to a published origin, so float32
   precision survives at large world offsets.

The progression of docs (`gpu_scene_database.md` → `gpu_scene_world.md` →
`gpu_scene_lod.md` → `gpu_scene_leaves.md` → `gpu_scene_candidates.md` →
`gpu_scene_validation.md` → `gpu_scene_persistent_geometry.md` …) is the
step-by-step realization of this idea: first the tables, then world
synchronization, then LOD/submesh rows, then spatial leaves, then CPU
coarse selection + GPU instance verdicts, then GPU compaction and indirect
work, then the indexed-geometry authority and the live raster cutover.

---

## 2. The GPU Scene database (the persistent half)

Authoritative C++ header: `engine/include/Engine/Renderer/gpu_scene.h`.
Byte-identical HLSL mirror: `engine/shaders/gpu_scene.hlsli`.

### 2.1 The row envelope

Every table row is a standard-layout, 16-byte-aligned payload followed by a
16-byte identity trailer:

```cpp
template <typename Payload> struct alignas(16) Row {
    Payload value{};
    glm::uvec4 identity{0};  // x = generation, y = alive (0/1), z/w reserved
};
```

```hlsl
struct GpuSceneMeshRow        { GpuSceneMesh        value; uint4 identity; };
struct GpuSceneInstanceRow    { GpuSceneInstance    value; uint4 identity; };
// ... one *Row wrapper per table
```

CPU handles are `Handle<T>{ slot, generation }`. Deletion writes a
tombstone and bumps `generation`; the slot is reused only under a new
generation. When incrementing generation would wrap, the slot is retired
permanently (no ABA). The GPU validates **both** `generation` and `alive`
whenever it follows a reference.

### 2.2 The tables

`tour::gpu_scene::Database<FrameCount>` holds six independent tables:

```cpp
Table<Mesh,       FrameCount> meshes;
Table<Lod,        FrameCount> lods;
Table<Submesh,    FrameCount> submeshes;
Table<Instance,   FrameCount> instances;
Table<Leaf,       FrameCount> leaves;
Table<LeafMember, FrameCount> leafMembers;
```

Payload layouts (all `alignas(16)`; strides include the 16-byte identity):

| Row | Payload | Row stride | Fields |
|---|---|---|---|
| `Mesh` | 16 B | 32 B | `firstLod`, `lodCount`, `residentMask`, `flags` |
| `Lod` | 16 B | 32 B | `firstSubmesh`, `submeshCount`, `simplifyError`, `flags` |
| `Submesh` | 16 B | 32 B | `geometryId`, `materialId`, `pipelineGroup`, `passMask` |
| `Instance` | 128 B | 144 B | see §2.4 |
| `Leaf` | 64 B | 80 B | `DoubleFloat3 worldCenter`, `halfExtents`, `range` |
| `LeafMember` | 16 B | 32 B | `ref` (instance slot + generation) |

Static asserts pin the exact sizes (`sizeof(Row<Instance>) == 144`, etc.).

### 2.3 The reference graph

```
Instance ──refs.x──▶ Mesh ──firstLod/lodCount──▶ Lod[] ──firstSubmesh──▶ Submesh[]
   │                                                    │
   └──refs.y = mesh generation (validated on GPU)       └──geometryId → indexed geometry / meshlet range
```

- A **Mesh** owns a *contiguous* span of **Lod** rows (`InsertContiguous`
  allocator guarantees adjacency, unlike free-list `Insert`).
- A **Lod** owns a contiguous span of **Submesh** rows (one per authored
  surface / primitive range; a single-surface mesh has `submeshCount == 1`).
- A **Leaf** owns a contiguous span of **LeafMember** rows, each pointing at
  an instance `(slot, generation)` — never a frame-local draw id.

### 2.4 The Instance row (the hot path)

```cpp
struct Instance {
    tour::math::DoubleFloat3 worldPosition; // 32 B: double high/low xyz
    glm::vec4 basisX, basisY, basisZ;       // 48 B: float32 basis (rotation/scale)
    glm::vec4 localSphere;                  // 16 B: xyz local center, w radius
    glm::uvec4 refs;                        // mesh slot, mesh generation, world material, flags
    uint32_t    userData;                   // resolved material-instance userData (lit loc 9)
    uint32_t    reserved[3];
};
```

`refs.w` carries the raster-classification flag bits (kept on the instance
because instances of one mesh can use different materials):

| Bit | Flag | Meaning |
|---|---|---|
| `1<<10` | `InstanceFlagMasked` | alpha-tested cutout (mirrors `World::IteratorFlagBit_Masked`) |
| `1<<12` | `InstanceFlagDoubleSided` | no back-face cull |
| `1<<13` | `InstanceFlagDitherCloseup` | screen-door dissolve; forces MASK pipelines |
| `1<<14` | `InstanceFlagProjectLit` | ProjectLit shader family |
| `1<<15` | `InstanceFlagSkinned` | fetch positions from the deformed heap, skip bind-pose cull |

LOD/Mesh flags: `LodFlagResident` (payload present), `LodFlagBoundsKnown`
(bounds known even if deferred), `LodFlagFilterable` (resident + gfx
registration valid); `MeshFlagCompleteBounds` (conservative bounds known for
every LOD — required before GPU culling may reject the mesh). A leaf is
`LeafFlagBoundsComplete` only when *all* members satisfy that mesh gate.

---

## 3. Static geometry — the physical half

Authoritative header: `engine/include/Engine/Renderer/gpu_scene_static.h`.

The database owns **identity**; `tour::StaticGeometry` owns the cooked
**bytes** (one authority, no double bookkeeping). This is the physical
geometry half the retired gfx-filter `State` used to own:

- `Cluster` (CPU) / `ClusterConstants` (80-byte GPU mirror): a meshlet —
  index/vertex/triangle windows into the packed streams, plus bound center/
  radius and a normal cone (`coneApex`/`coneAxis`/`coneCutoff`).
- `Mesh`: `clusterStart`/`clusterCount`.
- `IndexedRange` (12 B): `firstIndex`/`indexCount`/`vertexOffset` — the
  native indexed draw range for the Vulkan 1.3 indexed fallback.
- Streams: `filterIndices`, `meshletVertices`, `meshletTriangles`.
- Maps: `worldMeshMap` (world mesh → gfx mesh id) and `worldLodMeshMap`
  (world mesh → per-LOD gfx mesh id); `UINT32_MAX` = "draw direct".

Budgets: `kMaxClusterTris = 128` (a mesh-shader workgroup covers one whole
meshlet), `kMaxMeshes = 262144` (2^18 admission ceiling, not a reservation —
buffers are sized by the actual registered count).

---

## 4. The raster ABI — the transient half

Authoritative header: `engine/include/Engine/Renderer/gpu_scene_raster.h`.

This is what the GPU *writes* each frame and the rasterizer *consumes*:

- `IndexedGeometry` (16 B): immutable indexed-geometry descriptor
  (`indexCount`, `firstIndex`, `vertexOffset`, `flags`).
- `RasterGroup` (16 B): a compacted visible-reference run.
- `RasterIndirectCommand` (20 B): exact `VkDrawIndexedIndirectCommand`
  (`indexCount`, `instanceCount`, `firstIndex`, `vertexOffset`,
  `firstInstance`), written in full by compute.
- `InstanceReference` (8 B): `(slot, generation)` — the only stable identity
  carried through a transient visible-reference list.

### 4.1 Pipeline classes (the bin manifest)

`kRasterPipelineClassCount = 8`; the class key is the `(doubleSided,
masked, projectLit)` matrix. `kRasterPipelineDoubleSided = 1`,
`kRasterPipelineMasked = 2`, `kRasterPipelineProjectLit = 4`; class 0–3 are
StandardLit, 4–7 are the same matrix with the ProjectLit fragment shader.
Depth/G-buffer/motion need no family distinction, so they treat the family
bit as an extra bin with the *same* program. The `RasterPipelineKey` form is
the extensible version (a future `rasterMode`/`blendMode` grows the set
without renumbering the low 8).

`kMaxRasterDrawGroups = 524288` (2^19) — deliberately > `kMaxMeshes`, so the
native indexed-range table has headroom over the mesh ceiling (the previous
equal caps dropped the highest-indexed meshes as permanently-held holes).

### 4.2 Push constants and view data

`RasterViewData` (96 B) carries the camera-**relative** view-projection plus
the `DoubleFloat3` origin. The raster VS rebases the double world position
against that origin before evaluating the relative VP (a float32
absolute-world position cannot express the closeup-dither dissolve at 1e12).
`RasterVsPush` (48 B, at byte 192 of the shared 256 B scene push) carries the
work/instance/view/indirect BDAs plus the skinned-deformed-heap tail.

Temporal/Hi-Z pushes extend the same work/instance streams:
`RasterSeedPush` (prev-visible ∩ current-frustum), `RasterHistoryPush`
(clear/commit of the survivor snapshot), `RasterHizCullPush` (occluder-depth
reversed-Z MIN pyramid gate), `GpuScenePrevTransform` (96 B, keyed by
persistent instance slot + generation so a recycled slot never ghosts motion).

---

## 5. CPU implementation — publication and reconciliation

### 5.1 Stable source identity (`gpu_scene_world.md`)

- World→GPU **instance key** = `(cluster registration, cluster-local
  NodeId, cluster-local node generation)` — independent of the merged
  scene's NodeId and the material-sorted `drawItems` order.
- World→GPU **mesh key** = `(owning cluster registration, mesh pool handle
  index, handle generation)`; multiple instances share one mesh row.
- `World::ResolveAndFixup_pages` bumps `gpuSceneTopologyRevision` when the
  renderable set changes; `recalculateGlobalTransforms` appends each
  recomputed node to `Scene::gpuSceneGlobalChanges` *before* clearing the
  hierarchy dirty queues.

### 5.2 `WorldSynchronizer`

The renderer's synchronizer reconciles the complete renderable set only on a
topology revision: add instances, refresh changed bindings, write tombstones
for missing sources. On ordinary frames it sorts/dedupes the change journal
and updates only affected instance records — identical data is never
re-published. A new `World` pointer first publishes tombstones (source ids
are World-local) before reconciling the new source.

### 5.3 `Table::Publish` (dirty coalescing)

Each edit appends a slot to each flight's pending queue **once** (multiple
writes before reuse coalesce). `Publish(flight)` sorts the dirty slots and
merges adjacent ranges into contiguous uploads — O(dirty log), never
O(scene). Each table has an independent storage-buffer mirror per in-flight
frame; buffers grow geometrically and reallocate with a full snapshot,
ordinary updates upload only coalesced dirty byte ranges. Old holders retire
through the ResourceManager lifetime machinery.

### 5.4 `PersistentGeometryRegistry` (`gpu_scene_persistent_geometry.md`)

Indexed geometry is keyed by `(persistent mesh slot, mesh generation, LOD
index)` — not the revision-local `GfxFilter` registration id (which can
renumber on reset). `Synchronize` rebuilds the drawable ranges from the
database; a missing/nonresident/retired range becomes a zero-`indexCount`
descriptor, and malformed LOD metadata aborts without a partial snapshot.
The world-native physical ranges now come straight from
`World::LodChain::Level::mesh` `Surface` ranges (the same allocation the
direct renderer uses), so Vulkan 1.3 indexed draws can admit static geometry
without requiring meshlet cooking.

---

## 6. GPU implementation — the compute pipeline

Each stage is a compute dispatch; stages are separated by explicit global
memory barriers (the dependencies are BDA buffer accesses, not inferred
graph resources). All work rows carry `(slot, generation)` and validate it
before use. The canonical ordering:

```
instance cull ─▶ compact count ─▶ compact prefix ─▶ compact scatter
     ─▶ work select (LOD + submesh) ─▶ work prefix ─▶ work scatter
     ─▶ indirect args ─▶ raster draw build (PSO bins) ─▶ HZB cull
     ─▶ temporal seed / remainder ─▶ history commit
     ─▶ indexed indirect draw  (or task/mesh raster)
```

### 6.1 Culling and compaction

- `gpu_scene_instance_cull.cs.hlsl`: one thread per candidate. Binary-search
  the leaf prefix range, validate leaf/member/instance/mesh generations,
  rebase `DoubleFloat3` against the view origin, test the conservative
  instance sphere under an affine basis (Frobenius radius supports shear/
  nonuniform scale). Incomplete bounds fail **open**.
- `gpu_scene_compact_{count,prefix,scatter}.cs.hlsl`: three-stage stable
  compaction of surviving verdicts into contiguous order (group count →
  exclusive prefix → group-local scan + scatter), preserving original order
  across group boundaries.

### 6.2 LOD and submesh work expansion

- `gpu_scene_work_select.cs.hlsl`: fetch each compacted instance through its
  generation-checked row, validate the shared mesh, select the finest fully
  registered **resident** LOD, validate the contiguous submesh span. Writes
  one choice + count for *every* input (zero for invalid), so stale frame
  memory can't leak into the prefix.
- `gpu_scene_work_prefix.cs.hlsl` (and `_block/_groups/_add` variants):
  exclusive per-candidate offsets; `offsets[candidateCount]` = total work.
- `gpu_scene_work_scatter.cs.hlsl`: expand each chosen LOD's live submeshes
  into 32-byte `SceneSubmeshWork` records in stable instance/submesh order —
  instance slot + generation, transient geometry id, material id, selected
  LOD, persistent submesh slot, pipeline group, pass mask.

### 6.3 Indirect dispatch and raster command build

- `gpu_scene_indirect_args.cs.hlsl`: write `VkDispatchIndirectCommand`-style
  `uint3` from the GPU-produced work count (no CPU readback).
- `gpu_scene_raster_drawbuild.cs.hlsl` / `_work_drawbuild`: resolve the
  transient geometry id through the validated per-flight alias map to a
  persistent indexed descriptor, and emit binned
  `VkDrawIndexedIndirectCommand`s. `firstInstance` always denotes the
  **original** work slot, not the PSO-sorted command index.
- `gpu_scene_raster_hiz_cull.cs.hlsl`: zero occluded command instance counts
  against the reversed-Z MIN depth pyramid.
- `gpu_scene_raster_seed.cs.hlsl` / `_history.cs.hlsl`: prev-visible ∩
  current-frustum seed; the remainder is its exact complement; the history
  pass clears/commits the survivor snapshot (one `mainCS` entry point, two
  pushes).

### 6.4 Rasterization (two backends)

- **Indexed indirect** (Vulkan 1.3 baseline): `gpu_scene_raster.vert.hlsl`
  rebases the double world position, fetches from the packed static vertex
  streams, and forwards the material userData at location 9. The fragment
  family (`gpu_scene_gbuffer.frag.hlsl`, `_masked`, `_a2c`, lit,
  ProjectLit) is selected by the 8-class bin.
- **Task/mesh** (opt-in, `VK_EXT_mesh_shader`): `gpu_scene_task_*` group
  count/scatter/direct-args produce `VkDrawMeshTasksIndirectCommandEXT`;
  the task shader culls clusters (sphere/frustum/cone) and
  `DispatchMesh`s survivors; the mesh shader pulls vertices/indices and
  emits triangles with the same fragment ABI. See
  `gpu_scene_task_mesh_raster.md`.

### 6.5 Meshlet and PSO compaction

`gpu_scene_meshlet_candidate_{count,scatter}.cs.hlsl` produce one candidate
per actual cluster (with whole-submesh fallback for malformed metadata);
`gpu_scene_meshlet_pso_{count,scatter}.cs.hlsl` +
`gpu_scene_pso_prefix_{scan,scatter}.cs.hlsl` scatter survivors into dense
per-class indirect commands — replacing the earlier PSO × fixed-meshlet-lane
layout that multiplied every stage's work by unused slots
(`gpu_scene_compacted_meshlets.md`).

---

## 7. Admission — the CPU/GPU ownership gate

Authoritative header: `engine/include/Engine/Renderer/gpu_scene_admission.h`.

The renderer's admission loop classifies each World draw item as GPU-scene-
admitted or legacy-direct. The **four-way** split (Epoch S0):

| Class | Meaning | Action |
|---|---|---|
| `Ready` | instance + geometry published and valid | GPU Scene draws |
| `Held` | valid, outstanding streaming/publication work | **no** draw (neither GPU nor CPU), retry next frame |
| `Unsupported` | cannot be represented by the raster path | explicit fallback / authorized direct |
| `Invalid` | broken invariants (stale gen, dangling mesh) | fail-closed |

The transient-vs-broken line is important: `MissingInstanceRecord` /
`InstanceNotReady` / `ProjectLitNotReady` / `LodGeometryMismatch` are
outstanding-publication states → **Held** (never unsupported, never a
silent CPU fallback). Material/lightmap/dither/flags are "cannot represent";
node-invalid and missing-mesh are broken invariants.

A `GpuSceneAdmissionHistogram` records the first-failing gate per category so
an oversubscribed scene can explain *why* rather than just counting legacy
spills. The fail-closed guard aborts when any item is rejected, and the
admission loop requires each resident LOD's mapped descriptor to match the
registered physical range before granting ownership.

---

## 8. Production status and the migration map

The architecture is a **staged cutover**, and the phases are at different
maturity:

- **Persistent database + world sync + LOD/submesh + leaves + candidates +
  GPU instance-cull validation** are committed and validated headless
  (`GpuSceneDatabaseTests`, `GpuSceneWorldTests`, `GpuSceneLodTests`,
  `GpuSceneLeafTests`, `GpuSceneCandidatesTests`, `GpuSceneValidationTests`).
- `TOURMALINE_GPU_SCENE_VALIDATE=1` runs a separate CPU/GPU parity
  check with readback, limited to 32,768 candidates. Disable validation
  to exercise production GPU-scene rasterization.
- **The indexed raster backend is live** (`m_gpuSceneRasterEnabled`,
  default on; `TOURMALINE_GPU_SCENE_RASTER=0` to disable), consuming the
  `WorldSynchronizer` database + `PersistentGeometryRegistry` descriptors,
  with the four-way admission gate. This is the `[GpuSceneRaster]` path in
  runtime logs.
- **Task/mesh** defaults on with task and mesh shader support.
  `TOURMALINE_GPU_SCENE_TASK_MESH=0` opts out.
  `TOURMALINE_GPU_SCENE_INDEXED_MESHLETS=1` takes precedence.
  See [geometry path selection](gpu_scene_geometry_paths.md#4-path-selection-and-engagement)
  for preparation failures and indexed alternatives.
- **Dynamic pipeline bins** (`gpu_scene_dynamic_pipeline_bins.md`) and
  **HLOD** (`gpu_scene_hlod.md`) are draft/staged, not yet wired.

Large-world precision is still limited by float32 composition of
`World::m_hierarchy` global transforms and the first-person camera.
`DoubleFloat3` transport cannot recover precision already lost there.

---

## 9. Key invariants (the checklist)

1. **No CPU per-instance draw decisions** — CPU publishes identity/bounds;
   GPU culls, batches, compacts, dispatches.
2. **Every GPU cross-table dereference validates generation + live.**
3. **All GPU culling/raster math is camera-relative** to a published
   `DoubleFloat3` origin.
4. **No partial renders on overflow** — fail the whole frame/flight before
   assigning ownership; never clamp and draw a partially admitted scene.
5. **`firstInstance` = original work slot**, never a compacted command
   index, so temporal history and per-work identity survive compaction.
6. **Held ≠ Unsupported** — a streaming-late instance is retried, never
   silently drawn direct and never tripped as an unsupported-content assert.
7. **Budgets are ceilings, not reservations** — `kMaxMeshes`,
   `kMaxRasterDrawGroups`, `kMaxSubmeshesPerLod` gate admission; actual GPU
   buffers size to the registered count.

---

## 10. Glossary

| Term | Meaning |
|---|---|
| **GPUIR** | GPU Indirect Rendering — the architecture (persistent tables + transient GPU visibility/draw). |
| **GPU Scene** | The concrete implementation (`tour::gpu_scene`, `tour::gfx`). |
| **Database** | `tour::gpu_scene::Database<FrameCount>` — the six persistent tables. |
| **Row / identity trailer** | `{ Payload; uint4 generation, alive }` envelope. |
| **StaticGeometry** | The cooked cluster/meshlet/indexed-range bytes. |
| **LWC** | Large-World Coordinates — `DoubleFloat3` + camera-relative math. |
| **SceneSubmeshWork** | The 32-byte GPU work record (instance, geometry, material, LOD, submesh, pipeline). |
| **Admission** | The 4-way CPU gate: Ready / Held / Unsupported / Invalid. |
| **Seed/remainder** | Temporal visibility split (prev-visible vs its complement). |
| **HZB gate** | Occluder-depth reversed-Z MIN pyramid cull. |

---

## 11. Relevant files

### Core representation (headers)

| File | Contents |
|---|---|
| `engine/include/Engine/Renderer/gpu_scene.h` | `tour::gpu_scene::Database`, `Table`, `Row`, `Handle`; Mesh/Lod/Submesh/Instance/Leaf/LeafMember payloads + flags |
| `engine/include/Engine/Renderer/gpu_scene_static.h` | `tour::StaticGeometry`, `Cluster`/`ClusterConstants`, `IndexedRange`, `worldMeshMap`/`worldLodMeshMap` |
| `engine/include/Engine/Renderer/gpu_scene_raster.h` | indexed raster ABI: `IndexedGeometry`, `RasterGroup`, `RasterIndirectCommand`, 8 PSO classes, push constants, prev-transform/Hi-Z/seed/history |
| `engine/include/Engine/Renderer/gpu_scene_admission.h` | 4-way `GpuSceneAdmission` (Ready/Held/Unsupported/Invalid) + failure histogram |

### CPU synchronization & geometry authority

| File | Contents |
|---|---|
| `engine/include/Engine/Renderer/gpu_scene_world.h` | `WorldSynchronizer` (stable identity, change journals, reconciliation) |
| `engine/include/Engine/Renderer/gpu_scene_raster_geometry.h` | `PersistentGeometryRegistry` + indexed geometry tables |
| `engine/include/Engine/Renderer/gpu_scene_raster_ownership.h` | GPU-scene vs legacy ownership classifier |
| `engine/include/Engine/Renderer/gpu_scene_instancing.h` | instance-key derivation |

### Supporting headers

| File | Contents |
|---|---|
| `engine/include/Engine/Core/double_float.h` | `DoubleFloat3` (LWC high/low encoding) |
| `engine/include/Engine/Renderer/gpu_struct_name.h` | `GPU_STRUCT_NAME` layout-test macro |
| `engine/include/Engine/Scene/gpu_scene_memory_bindings.h` | GPU-scene buffer binding declarations |

### GPU pipeline sub-features (headers)

| File | Contents |
|---|---|
| `gpu_scene_leaf.h`, `gpu_scene_leaf_compact.h`, `gpu_scene_leaf_classify.h` | spatial leaves (64 m cells) + compaction/classification |
| `gpu_scene_candidates.h` | CPU coarse leaf selection (`SelectPassedInstanceRanges`) + GPU verdict ABI |
| `gpu_scene_upload.h` | RHI table publisher |
| `gpu_scene_validation.h` | `CandidateValidator` (opt-in GPU culling parity path) |
| `gpu_scene_pipeline_registry.h` | dynamic pipeline bins (key interning + precount) |
| `gpu_scene_pso_prefix.h`, `gpu_scene_meshlet_prefix.h`, `gpu_scene_meshlet_compact_abi.h`, `gpu_scene_meshlet_temporal.h` | PSO/meshlet compaction ABIs |
| `gpu_scene_task_mesh.h`, `gpu_scene_task_mesh_abi.h`, `gpu_scene_task_mesh_runtime.h` | task/mesh raster |
| `gpu_scene_skinning.h` | packed (Northlight compute) skinning |
| `gpu_scene_hlod.h` | HLOD node ABI + reference selector |
| `gpu_scene_fused_cull.h`, `gpu_scene_pages.h`, `gpu_scene_render_view_bridge.h`, `gpu_scene_render_route.h` | fused cull, page ABI, view bridge, route |

### Sources (`engine/src/Renderer/`)

| File | Contents |
|---|---|
| `gpu_scene_static.cpp` | `StaticGeometry` mesh registration + GPU upload |
| `gpu_scene_upload.cpp` | database → RHI storage-buffer publication |
| `WorldRenderer.cpp` | live raster cutover, admission loop, `GpuSceneIndexedTables`, `[GpuSceneRaster]`/`[GpuSceneShadow]`/`[GpuSceneTemporal]` passes |
| `GfxRenderer.cpp` | legacy filtered renderer (migrating into the GPU-scene path) |
| `geometry_upload.cpp` | shared geometry upload service (cluster bookkeeping) |

### Shaders (`engine/shaders/`)

| Group | Files |
|---|---|
| DB mirror | `gpu_scene.hlsli` (also `gpu_scene_task_mesh.hlsli`, `gpu_scene_skinning.hlsli`, `gpu_scene_meshlet_temporal.hlsli`) |
| Instance cull + compact | `gpu_scene_instance_cull.cs.hlsl`, `gpu_scene_compact_{count,prefix,scatter}.cs.hlsl` |
| LOD/submesh work | `gpu_scene_work_select.cs.hlsl`, `gpu_scene_work_{prefix,prefix_block,prefix_groups,prefix_add,scatter}.cs.hlsl` |
| Indirect | `gpu_scene_indirect_args.cs.hlsl`, `gpu_scene_indirect_verify.cs.hlsl` |
| Raster command build | `gpu_scene_raster_{drawbuild,work_drawbuild,seed,hiz_cull,history}.cs.hlsl` |
| Rasterization | `gpu_scene_raster.vert.hlsl`, `gpu_scene_gbuffer.frag.hlsl`, `gpu_scene_gbuffer_masked.frag.hlsl`, `gpu_scene_masked_depth.frag.hlsl`, `gpu_scene_masked_a2c.frag.hlsl` |
| PSO/meshlet compaction | `gpu_scene_pso_prefix_{count,scan,scatter}.cs.hlsl`, `gpu_scene_meshlet_{candidate_count,candidate_scatter,pso_count,pso_scatter}.cs.hlsl` |
| Task/mesh | `gpu_scene_task_group_{count,scatter}.cs.hlsl`, `gpu_scene_task_dispatch.cs.hlsl`, `gpu_scene_meshlet.{task,mesh}.hlsl` |
| Shadow / motion / misc | `gpu_scene_shadow.{vert,frag}.hlsl`, `gpu_scene_motion.{vert,frag}.hlsl`, `gpu_scene_leaf_{compact,classify}.cs.hlsl`, `gpu_scene_fused_cull.cs.hlsl`, `gpu_scene_meshlet_temporal_clear.cs.hlsl` |

### Per-phase design notes (`docs/`)

`gpu_scene_database.md`, `gpu_scene_world.md`, `gpu_scene_lod.md`,
`gpu_scene_leaves.md`, `gpu_scene_candidates.md`, `gpu_scene_validation.md`,
`gpu_scene_persistent_geometry.md`, `gpu_scene_task_mesh_raster.md`,
`gpu_scene_hlod.md`, `gpu_scene_dynamic_pipeline_bins.md`,
`gpu_scene_compacted_meshlets.md`, `gpu_scene_vma_pages.md`,
`gpu_scene_closeup_dither.md`, `gpu_scene_visibility_hierarchy_proposal.md`,
`gpu_scene_pso_prefix_compaction.md`, `gpu_scene_packed_skinning.md`,
`gpu_scene_instanced_raster_integration.md`, `gpu_scene_canonical_ownership.md`,
`gpu_scene_triangle_backface_proposal.md`, `gpu_struct_layout_tests.md`.

### Tests (`tests/`)

`test_gpu_scene.cpp` (database), `test_gpu_scene_world.cpp`,
`test_gpu_scene_lod.cpp`, `test_gpu_scene_leaves.cpp`,
`test_gpu_scene_candidates.cpp`, `test_gpu_scene_validation.cpp`,
`test_gpu_scene_meshlet_prefix.cpp`, `test_gpu_scene_pso_prefix.cpp`,
`test_gpu_scene_pipeline_registry.cpp`, `test_gpu_scene_task_mesh.cpp`,
`test_gpu_scene_hlod.cpp`, `test_gpu_scene_empty_sentinel.cpp`.
