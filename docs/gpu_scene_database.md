# GPU Scene database

The scene database uses the [typed GPU table interface](gpu_data_tables.md)
to publish persistent records independently of transient visibility and
draw commands.

## Tables and ownership

`tour::gpu_scene::Database<FrameCount>` holds independent tables:

- `Mesh` stores an LOD range, geometry residency mask and flags
- `Lod` carries the submesh range and per-mesh simplification error
- `Submesh` binds geometry and material IDs, a pipeline bucket and a pass mask
- `Instance` carries a DoubleFloat position, float32 basis, local sphere,
  mesh/material/leaf references and flags
- `HierarchyInstance` and `HierarchyTransform` store shared hierarchy ranges and placements
- `Leaf` and `LeafMember` describe spatial bounds and contiguous membership

Every row is a standard-layout, 16-byte-aligned payload plus a 16-byte
`uint4 identity` trailer (`generation, alive, 0, 0`). CPU handles
are typed `Handle<T>{slot,generation}`. Deletion writes a tombstone and
bumps the generation. Reuse invalidates old handles. The table also permanently retires a slot when incrementing the
generation would wrap.

Mesh, Lod, Submesh and LeafMember rows occupy 32 bytes. Instance uses
144 bytes, each hierarchy row uses 112 bytes and Leaf uses 80 bytes.
See the [page sizes](gpu_scene_vma_pages.md) and
[shader checks](gpu_struct_layout_tests.md).

## Dirty publication and flight safety

Edits append a slot to each frame-flight's pending queue **once**.
Multiple writes before reuse coalesce into the latest payload. When
`Publish(flight)` is called, the relevant queue is sorted and adjacent
slots are combined into contiguous upload ranges. Publishing one flight
leaves other flights pending. Sorting takes O(d log d) for d dirty rows.

`gpu_scene_upload.cpp` uses `TableMirror` for independent storage buffers
per flight. Each grows in whole-row pages. After acquisition and fencing,
publish the complete snapshot on reallocation, then coalesced dirty ranges.
The RHI holder retires the former allocation. A failed publication keeps
the affected journal retryable and hides the entire flight's address set.
Flush uploads and declare appropriate buffer hazards before GPU reads.
See [world synchronization](gpu_scene_world.md) for registration.

## Tests

`GpuSceneDatabaseTests` (CPU/headless) exercises:
- new rows, slot reuse, stale handles and tombstones
- per-flight missed updates and coalescing multiple edits to one slot
- sorted contiguous upload ranges
- failed publication retry and forced complete snapshots
- independent tables, no-update frames and 100,000 instances with
  a single-row change

`GpuDataTableTests` also checks the typed mirror, retry behavior and
fixed flight ranges. Use [GPU validation](gpu_scene_validation.md) to
compare GPU verdicts with the CPU on a running renderer.
