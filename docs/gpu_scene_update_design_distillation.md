# GPU-Driven Scene Update — Design Distillation

> Distilled from "GPU-Driven Rendering in Assassin's Creed Mirage" (Ubisoft's GPU
> Instance Renderer chapter) for use as a reference blueprint. This document
> captures the **architecture**, **data model**, and **pipeline structure** only.
> The node-based material / shader-graph system is intentionally out of scope.

---

## 1. Motivation

- The **CPU** is the dominant bottleneck in a conventional renderer: per-frame
  scene traversal, batching, culling, and draw-call submission all scale with
  scene complexity.
- Goal: move that work to the **GPU**, and make the **CPU cost per frame
  independent of instance count**.
- Three levers:
  1. **Batch at load time** (not per frame) — instance groups become the unit
     of CPU work.
  2. **Bindless resources** — textures/constants addressed by index, so
     batching is by *shader/PSO*, not by *material/texture set*.
  3. **A shared CPU/GPU scene description** (the "database") so the GPU can
     cull, expand, and draw without CPU per-instance work.

---

## 2. The Database — shared CPU/GPU scene description

The foundation. It is **not** a relational DB; it is a data-structure container
shared between CPU and GPU, with generated C++/HLSL accessors.

### 2.1 Tables, columns, rows

- A **table** = one data container instance: a set of **fixed-type columns** and
  a **variable number of rows**.
- A column is one struct member across all instances; a row is one instance.
- Table access is generated (SIG compiler) so the **same declaration** produces
  C++ (host) and HLSL (device) bindings — no hand-written boilerplate.

### 2.2 Data layouts

| Layout | Shape | Use |
|---|---|---|
| AoS | fields of one instance contiguous | per-instance-heavy access |
| SoA | one field contiguous across instances | batch/parallel access |
| Paged SoA | each column is *block*-contiguous (`RowsPerPage`) | large growable tables |

- **Paged SoA is the key layout for streaming**: a single physical page grows
  *all* columns at once (avoids one-page-per-column growth on resize), while
  keeping SoA cache behaviour.

### 2.3 Relations (links between tables)

- **Row** — 1:1, a typed pointer (`uint` index into a destination table).
- **Range** — 1:n, a pointer + count.
- **PartialRange** — 1:n with separate used/max sizes (simulates
  `std::vector` growth/shrink).
- **Ownership** (`<owner>`) — deleting an owner row cascades to referenced rows.
- **Index** (`[index(dense,n)]`) — generated secondary-key index for efficient
  reverse lookups (SQL-like).

These relations let the whole scene graph (hierarchy, instances, materials,
references) live in tables and be walked on either CPU or GPU.

### 2.4 Replication (CPU → GPU update)

The streaming/update mechanism. Distinct table *instances* own CPU vs GPU
storage; policies propagate changes:

| Policy | Granularity | Cost model |
|---|---|---|
| Copy | whole table | simplest |
| DirtyRows | dirty row ranges | min bandwidth, many small copies |
| DirtyPages | dirty page ranges | coarser tracking, higher bandwidth |
| DirtyPageCopy | pages via upload heap + compute write | no CPU store for clean rows; write-only GPU table |

For **incremental scene updates**, DirtyRows/DirtyPages give the "only ship what
changed" path; DirtyPageCopy gives the **CPU-side memory win** for huge tables.

---

## 3. Scene model

### 3.1 Global render data (authored, shared)

- **CullMesh** = GPU approximation of an authored LOD selector: LOD info +
  renderable passes.
  - **CullLODNode** → variable **CullSubMeshes** (each = one material +
    geometry description).
- **Batch slot** per PSO: everything fixed during a draw (shader template,
  permutation, pipeline flags). Keyed by **BatchHash** (a hash of those inputs).
- **MergedBatchHash** aggregates a CullMesh's sub-mesh pass mask + max
  instance/cluster counts (used to size indirect draws).

### 3.2 World data (per-world, streamed)

- **CullInstance** = transform + CullMesh + LOD states + per-instance flags +
  per-instance shader constants. (Two LOD-state sets: main view + shadows.)
- **Entity group** = a collection of same-type instances (trees, buildings) in a
  loading cell, produced by scattering or "optimized instancing".
- **LeafNode** = a chunk of ≤16,384 spatially-near instances (page-aligned);
  the lowest hierarchy level culled on the **CPU**.
- **Coarse CPU culling**: entity groups/leaf nodes are tested against frusta via
  a **quad-tree**; produces `PassedLeafNodes` + `PassedInstanceRanges` (the
  per-pass visible instance ranges).

---

## 4. GPU culling pipeline

Instance indices flow: **CPU coarse cull → GPU per-frame cull → GPU per-pass
cull → draw**.

### 4.1 Per-frame (async queue)

1. **Extract Instance Ranges** — decompress `PassedInstanceRanges` into one
   instance per thread (prefix sums + binary search over group ranges).
2. **Cull Instances and LODs** — per-instance frustum test across passes →
   pass mask; update **LOD states** (uninterruptible, fixed-duration
   transitions); export PassedLODs.
3. **Generate Batches** — distribute sub-meshes to passes (z-prepass heuristic
   by screen-space triangle size), choose shader permutation (no-clip opt),
   register sub-mesh instances into render batches, then **reorder** into a
   compacted per-pass buffer.

### 4.2 Per-pass (async queue; one pipeline per pass)

1. **Cull Pass Sub-meshes** — optional last cull: HZB occlusion (main view) or
   camera-depth-reprojection shadow-caster cull (sun shadows).
2. **Hash Batches** — build a draw-call hash map (closed hashing + linear
   probing): first insertion creates a slot, else increments count; a prefix-sum
   pass allocates and writes the `DrawIndexedInstanced` arguments + offsets.
3. **Write InstanceInfos** — one `InstanceInfo` per instance (world-view-proj
   matrix, packed properties, offsets into geometry/constant/material tables);
   index must match the instance ID the vertex shader sees.

### 4.3 Cluster & triangle culling (optional, graphics queue, pre-draw)

- **Cluster**: frustum (project AABB to NDC) then HZB occlusion (2×2 texel
  fetch at the mip where the AABB ≈ 4 texels).
- **Triangle**: zero-area/backface (2D determinant), frustum, small-triangle.

---

## 5. Rendering

- Per render batch: set PSO, bind unified geometry/index buffers + bindless
  tables, then **`ExecuteIndirect`** over a `DrawBuffer` holding both counts and
  arguments.
- **Unified geometry buffer**: all vertices/indices in one shared byte buffer;
  vertex shader does **manual fetch** by vertex ID (start + stride) — no classic
  vertex buffers.
- Vertex shader reads its `InstanceInfo` by instance ID, unpacks vertex
  start/format/stride, and forwards the material offsets to the pixel shader.

---

## 6. Key design decisions & invariants

- **Per-frame vs per-pass split** (both async): enables GPU LOD management +
  temporal blending; trades some redundant culling for much tighter per-pass
  bounds.
- **Load-time batching + bindless** ⇒ CPU batches by shader/PSO, never by
  material/texture; batch slots are hash-keyed and stored in a hash map.
- **LeafNode page alignment** (≤16,384) keeps instance ranges from straddling
  database allocation pages.
- **Optional cluster/triangle culling**: benefits vary by scene/pass; gated
  per render pass.
- **Transient tables** (e.g., PassedInstanceRanges, BatchMap) are replicated to
  the GPU each frame via the database's dirty/replication machinery.

---

## 7. Out of scope (per project needs)

- **Node-based / shader-graph materials**: bindless material *tables*,
  shader-graph-generated HLSL, material instances, and texture/constant offset
  packing are deliberately **not** part of this design.
- Mesh-shader cluster/triangle culling (future work), work graphs (future),
  continuous cluster-hierarchy LOD / virtual geometry (future).

---

## 8. Minimal viable implementation order

1. **Database + generated accessors** (tables, SoA/Paged SoA, Row/Range,
   ownership; Copy + DirtyPages replication).
2. **Scene tables**: CullMesh / CullLODNode / CullSubMesh, CullInstance,
   LeafNode, batch-slot hashing.
3. **CPU coarse cull** (quad-tree) → `PassedLeafNodes` / `PassedInstanceRanges`.
4. **Per-frame GPU cull** (extract ranges → cull+LOD → generate batches).
5. **Per-pass GPU cull** (sub-mesh cull → hash batches → InstanceInfos).
6. **`ExecuteIndirect` + unified geometry buffer + manual vertex fetch**.
7. Cluster/triangle culling (optional, gated).
