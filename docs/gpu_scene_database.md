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

## Texture demand from placed instances

`TextureFootprints` reads each flight's pending instance slots before GPU
publication. A texture request uses the nearest pivot and the nearest
scaled surface for each material. These can come from different instances.
The camera's split position and forward vector determine the distances.
Placement layers, texture bindings, lens and resolution are applied after
the reduction, including on a cache hit.

A full group of 32 consecutive instances with one material has conservative
bounds. The two halves of its positions are bounded independently.
The block can be skipped only when **both** lower bounds fail to improve
the current material minima. The surface bound includes centre offsets
and the largest squared radius. Mixed blocks, tombstones and the tail use
the exact row loop. A journal update refits each touched block once and
invalidates cached camera results. A change to either half of the camera
position, its forward direction or the number of materials also forces
a fresh reduction. `StreamingTests` checks the two-flight edit, rotation,
partial block, reused slot and placement cases.

In the private Highlands editor test, 202,766 rows in 100 material
runs used 520 KiB of block summaries. A CPU comparison at 800 poses
matched both squared minima exactly. On the first 400 poses near the
forest, scanning took 694 µs per query and the block traversal 243 µs.
Over the wider 400 poses the corresponding times were 688 and 300 µs.
Building the bounds took 885 µs at initial publication. A material order
that frequently changes within a block can limit this benefit.

With the shared pipeline cache enabled in the 1920 × 1080 editor window
(1147 × 860 Lit viewport), the first frame-time p95 over 299 settled
frames went from 11.26 to 10.54 ms. The two repeats per build gave
11.14 and 10.70 ms respectively. The GPU stayed at 7.86 ms p95.
A separate 12 m moving camera sequence gave 10.78 to 10.55 ms on first
runs and 10.81 to 10.59 ms on repeats. Each comparison alternated
three launches per build. Measurements used an RTX 5070 Ti and Ryzen 9
7900X with both procedural task/mesh paths enabled.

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
