# GPU Scene hierarchical instancing

A reference with `-instance` places a shared subtree. The separate
`Engine/Placement` system scatters single-surface prototypes, including
the shells in the Bistro terrain scene.

## Import and publication

The importer builds one subtree per resolved source and emits a placement
record for every occurrence. The scene blob stores the range, translation,
Euler angles in degrees and scale. The reader accepts files predating the
optional section and rejects empty ranges, ranges outside the page and
ranges missing the preceding reference anchor. A first occurrence marked
`-instance` stays with that anchor even when ordinary assets stream separately.

On a topology change the world synchronizer rebuilds the two dense hierarchy
tables. Each page has its own cache keyed by local range start and length.
Copies reuse the same transform span and cell-local bounds. The original
mesh instances remain registered for admission and ordinary rendering.
Hierarchy expansion omits those prototype rows to avoid drawing them twice.
The same topology update builds a spatial index over the placement slots.
It partitions along the longest axis until each leaf holds at most 16
placements. Each node encloses the full placement spheres, including
mirrored and nonuniform scales. Unbounded placements bypass the tree.
Page removal and world reset retire the corresponding spatial data.

## Rendering

```
placement = T * Rx * Ry * Rz * S
world     = placement * localTransform
```

The CPU traverses the spatial index for the camera and the active directional
shadow cascades. A branch outside every view is skipped. Intersecting leaves
pass their possible views to each placement's sphere test. The result is a
view mask for each selected placement. The renderer restores slot order
before assigning rows, subject to the capacity policy below.

The GPU expands the union once after the persistent slots. Alongside the
expansion ranges, the CPU uploads a list of contiguous runs per view. Each
run identifies an expanded slot and its first dense candidate index. A view
covering only a prefix needs no lookup. A view without candidates runs the
full cull to publish empty commands. Invalid frusta bypass coarse rejection.

The per-view cull maps a candidate back to its expanded slot, tests the
individual mesh and writes the original slot and generation to the verdict.
Compaction, work selection and indirect command allocation use the smaller
per-view count. Vertex fetch and LOD lookup still address the entire shared
expansion. An off-camera caster can contribute to one cascade without
entering the camera candidate stream.

Equal-sized ranges use direct indexing. Mixed prototypes use a binary search
over range starts, so a small object consumes only its own node count.
Padding threads return before any store. The expanded buffer belongs to
the acquired flight.

The budget is 1,048,576 work candidates per frame for this shared set,
including persistent slots. It applies after coarse selection. The authored
world can be larger. At full capacity Main reserves 8,388,608 indirect
commands across eight raster classes. Each directional cascade reserves at
most 3,145,728 commands across three shadow classes. Command kernels use
256 threads per group to stay below 65,535 X groups.

If the contributing set exceeds the budget, the renderer admits complete
placements in order of distance from the camera to the placement origin.
Ties use the original slot. An oversized placement is skipped so smaller
ones can still fit. The renderer logs the overflow. Distant objects and their
shadows may disappear under this pressure. If resources or shaders are
unavailable, the fallback draws only the original persistent geometry.

## Motion history

Only the persistent prefix owns stable transform slots. The indexed motion
pass uses the previous camera to reproject unchanged placements even when
their expanded rows change order. See [static camera motion](hybrid_motion_vectors.md)
for eligibility, the opt-in depth path and its current validation limits.

## Directional shadow receivers

A light tile often contains casters that cannot shadow the camera image.
For hierarchical PCF rendering, the CPU sweeps the camera volume toward the
sun. A point on a caster can contribute if following the light direction
from it reaches the volume. Combining the ray entry and exit constraints
produces side planes that retain off-screen casters. The CPU tests placement
spheres and the GPU tests transformed mesh spheres against the same planes.
The guard includes receiver normal bias and the PCF filter footprint.

Each cascade ends at its split except the last, which may be sampled farther
away. The next cascade can also be sampled in the last 10% of the preceding
band or when a receiver misses the selected tile. Before excluding any near
region, the renderer checks all eight corners of that camera slice against
the preceding light tile. A coverage gap leaves the earlier depth available
to the next tile. Planar reflections and EVSM keep the original light frusta.

Use `TOURMALINE_SHADOW_RECEIVER_CULL=0` to compare against tile-only
selection. This test precedes the optional detail thresholds and needs no
precomputed visibility data.

## Verification

- `GpuSceneScenePrototypeTests` checks placement composition and ranges.
- `AssetTests` covers scene section round trips and invalid ranges.
- `GpuSceneWorldTests` exercises two prototypes of different lengths,
  shared placements across two pages, repeated synchronization and removal.
  It also covers 1,025 placements, shadow-only admission, mirrored scale,
  mixed range offsets, exact capacity and overflow. It compares spatial
  traversal against a linear scan and checks each remapped candidate against
  the original slot order as the camera moves. Shadow cases include
  off-screen roofs, parallel rays, oblique sunlight, tile coverage gaps,
  the cascade blend region and malformed input.
- `TourTests` checks that an instanced model first seen as a non-root
  reference stays on the page holding its range.
- On hardware, compare Main, depth, motion and cascade coverage across
  page changes. `TOURMALINE_GRID_DIAG=1` reports the structure detected by
  the diagnostic. Authored references determine actual placement identity.
  In the periodic `[GpuSceneHierarchy]` log, `tested` counts individually
  tested placements, `totalRows` is the union size including the persistent
  prefix, and `main` and `shadow` give the per-view candidate counts before
  individual mesh culling. `runs` counts uploaded remapping records.
