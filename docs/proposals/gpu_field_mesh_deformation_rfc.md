# RFC — GPU-resident surface fields and texture-driven mesh deformation

> **Draft discussion only. Do not merge.** This document proposes separate implementation PRs.
> No renderer, shader, build, serialization or ABI changes are included.

## Decision requested

Start with one local, persistent 2D compression field driven by CPU contact events.
Render it on a dense opaque snow overlay. A footprint must survive the next frame,
an off-camera interval and a camera cut. Two views must see the same footprint.
A reset must restore the original surface without a velocity spike.

Keep the storage independent of snow. The field stores a scalar in declared units.
The writer defines how it changes and the mesh binding defines how it affects geometry.
Later writers can consume Placement streams or selected captures. The first demo
needs neither a graph editor nor a physics integration.

## Source audit — 2026-12-17

Pinned [master `a924daa0`](https://github.com/striker-samuel/tourmaline/tree/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f).
The November audit used `6708a89b`. The branch comparison at this review showed
923 master-only commits, including 461 since that audit. These are source observations.
The contracts below are proposals.

| Existing code | Consequence for this design |
| --- | --- |
| [WorldField modes](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/include/Engine/WorldFields/WorldFieldTypes.h#L46-L49) and [registration](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/include/Engine/WorldFields/WorldField.h#L251) | CPU updates and GPU generation are reserved. Keep the published 3D brick atlas and its registration table unchanged. Share units, fallback and world-space conventions. |
| [Geometry registry](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/src/Renderer/GeometryBackendRegistry.cpp#L10-L34) and [raster routing](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/include/Engine/Renderer/gpu_scene_render_route.h) | CPU indirect and GPU Scene indexed have registry adapters. Task/mesh has a separate renderer path. ComputeFilter lacks host dispatch. Registry availability alone cannot decide admission. |
| [RenderGraph imports](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/include/Engine/Rendergraph/rendergraph.h#L957-L1045) | External images, views and buffers can enter the graph. Their owner still tracks cross-submission dependencies and retirement. |
| [Hardware sun shadows](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/docs/hardware_raytraced_shadows.md#L3-L11) and [Vulkan triangle input](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/src/Vulkan/ray_tracing_world.inl#L278-L280) | Rays see static positions. Raster vertex displacement cannot update those triangles. |
| [Hybrid motion design](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/docs/hybrid_motion_vectors.md#L30-L38) and [cooked leaves proposal](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/docs/gpu_scene_cooked_leaves.md#L133-L138) | Preserve dynamic geometry classification and independent binding identity if these optimizations are enabled. Both documents describe design work. |
| [#337](https://github.com/striker-samuel/tourmaline/pull/337) and [selection API](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/include/Engine/Renderer/render_target_selection.h) | The CPU selection contract has merged. Runtime offscreen capture remains separate work. |

## Slice 0 — ownership and validation

Put device-free descriptors, validation, version selection and CPU reference math
under WorldFields. Give each renderer a SurfaceFieldRegistry that owns image and
descriptor holders through ResourceManager. World nodes store only a binding.
Resolve it against canonical renderable identity at frame publication. Never
retain borrowed GeometryFrameInputs across frames.

| Proposed value | Required invariants |
| --- | --- |
| SurfaceFieldHandle | Renderer scope, slot and generation. Reject foreign, dead or recycled handles. Retire a slot on generation exhaustion. |
| SurfaceFieldDesc | Positive integer extent, finite world XZ minimum, positive finite XZ size, positive representable maximum compression in metres, allocation budget. The exterior value is zero. |
| ContactStamp | Target handle, reset epoch, finite world XZ centre, positive finite radius in metres and finite nonnegative depth in metres. Reject invalid data before enqueue. |
| MeshDeformationBinding | Field handle, world-Y compression mode and conservative displacement limit. Require the limit to cover the field maximum after storage conversion. |
| Published snapshot | Source identity and generation, binding revision, field identity, reset epoch, content version, image lease, mapping and format. Keep the previous rendered snapshot independently. |

Use an immutable descriptor for the lifetime of a field. Resize or move the domain
by creating a cleared replacement and swapping the binding at publication. If
allocation fails, keep the old binding and report failure. Destroy invalidates
the public handle immediately. Retain all submitted snapshots until retirement.

### Proposed application flow

```cpp
// Illustrative pseudocode. Each operation reports failure to its caller.
auto snow = fields.Create({ .extent = {1024, 1024},
                            .minXZ = {0, 0}, .sizeXZ = {16, 16},
                            .maxDepthMetres = 0.25f });
world.BindWorldYCompression(snowNode, snow, 0.25f);
fields.Enqueue(snow, { .centreXZ = footXZ, .radius = 0.12f, .depth = 0.04f });
// The renderer drains accepted events once at publication for all views.
fields.Reset(snow);   // At level restart, before accepting new footprints.
```

A reset advances the epoch, discards pending earlier-epoch events and schedules
a clear before any new-epoch contacts. Serialize enqueue, reset and the frame
cutoff in one owner-defined order. Events after cutoff belong to the next frame.
Use a bounded queue. Reject excess events explicitly and count them. Never
silently overwrite accepted contacts.

## Slice 1 — fixed writer and sampling oracle

Use a single compute dispatch with one writer per texel and a bounded gather
over the accepted contacts. Use the same queue as graphics initially.
For texel index `i`, extent `N` and world size `S`, compute in field-local metres.
Subtract the domain origin at high precision before converting to float.
Both axes increase with world X and Z respectively.

```text
p = (i + 0.5) * S / N
d = 0 on clear, otherwise previous[i]
for each contact with local centre c:
    w = clamp(1 - dot(p - c, p - c) / (radius * radius), 0, 1)
    d = max(d, min(depth, maxDepth) * w)
next[i] = encode(clamp(d, 0, maxDepth))
```

Bound accepted local coordinates and radii so squared distance and squared radius
remain finite and the denominator stays positive in shader precision. Cull disjoint
stamps before upload. Store positive compression. Clamp the decoded sample to
the field maximum before subtracting it from world Y. Duplicate or reordered
stamps in one dispatch produce the same maximum. No atomics or per-view writes.

For a vertex use `uv = localXZ / S`. Return zero outside the half-open unit square.
Inside, bilinearly sample mip zero at `uv * N - 0.5` in texel coordinates with
clamped edge taps. Use explicit four-tap loads if linear filtering is unavailable.
Use identical mapping for normal reconstruction. For a horizontal overlay the
upward normal is the normalized vector `(dD/dX, 1, dD/dZ)` for compression D.
Use central differences with spacing `S / N`, one-sided differences at edges
and zero slope on single-texel axes. Provide an undeformed border where a mesh
extends beyond the field to avoid a step at the boundary.

Prefer R16F when sampled and storage usage and the shader variant are supported.
Otherwise try R32F, then reject creation. Validate extent and checked byte products
before allocation. Budget worst-case texel visits times accepted stamps. Reject
configurations exceeding the configured work cap. Never truncate a dispatch.

### Publication and retirement

1. Freeze the event prefix and resolve all bindings before culling. On a clean
   frame alias the last published image and keep its content version. A fresh
   field still needs initialization, even with no events.
2. On change, reserve an image distinct from the history input. Import each
   physical image once. Declare contact upload to compute read, history sampled
   read when used, output storage write and subsequent sampled reads in every
   consuming shader stage. A reset can initialize from zero in the writer.
3. Order the write after all earlier users of the destination. Wait for the
   history producer before reading it. Preserve layouts across submissions.
   If a later implementation splits queues, add semaphore dependencies and
   ownership transfers where required.
4. Commit version, event consumption and rendered history only on successful
   submission. If recording is abandoned, release unsubmitted reservations,
   retain the accepted prefix unless reset superseded it and leave history intact.
   A reset after cutoff applies to the next frame. Committing an older prefix
   must never consume events from the new epoch.
   A submitted write remains fenced even if presentation fails. Invalidate view
   motion history when continuity is lost.
5. Track last writer and every reader, including previous-position reads.
   Recycle only after dependencies retire and no snapshot still needs the image.
   Bound the pool. On exhaustion wait for the oldest eligible retirement before
   recording, never overwrite a live version. Reject a pool that cannot hold
   distinct input and output.

For example, frame 10 writes A. Frame 11 reads A and writes B. Frame 12 has no
events and uses B for both positions. Even if frame 10 has completed, A remains
busy until frame 11 finishes reading it. A later update can use C or wait for A.
At 1024², three R16F images cost 6 MiB before allocator overhead, descriptors
and event storage. R32F doubles the image cost.

## Slice 2 — coherent geometry admission

Start with a dense horizontal opaque overlay and GPU Scene indexed raster.
Use an engine-owned HLSL evaluator before projection, independent of ProjectLit
fragment hooks. Preserve the existing static vertex and index heaps. Use a
flight-local side table keyed by canonical instance slot with a generation check.
Resolve image descriptors and field-local origins once per snapshot. Bind a
separate previous record for motion. Pin C++ and HLSL offsets and sizes in tests
before accepting an ABI change.

The composer computes one decision per renderable across all requested views
and passes before visibility. Keep canonical draw ownership. If any required
path lacks support, render the original geometry everywhere for that frame and
record the reason. Keep field updates independent of visibility. A change of
admission invalidates previous shape history.

| Route or condition | Proposed first implementation |
| --- | --- |
| Indexed main, depth and thin G-buffer | Require the same displaced current position and matching coverage. Reconstruct the shading normal from the same field. |
| Directional, spot and point raster shadows | Require displaced casters for every enabled variant. Invalidate affected cached shadows on field change, or decline admission if refresh is unavailable. |
| Motion | Evaluate current and previous geometry separately. Require valid source generation, binding continuity and view history. |
| Task/mesh and direct draws | Defer until each has equivalent coverage. Use indexed only if the existing owner can select it for every required pass. Never emit a second draw to repair missing coverage. |
| Ray-query geometry | Veto deformation for an instance represented by undeformed acceleration geometry. If membership is unknown while rays are active, veto conservatively. Changing the raster route cannot resolve this. |
| Reflections, stereo and custom views | Share one update. Require matching geometry in every participating view. A late incompatible view must wait for the next admission decision. |
| Static merging, cooked leaves, HLOD and impostors | Preserve separate identity and deformable topology. Exclude incompatible representations or decline binding before publication. |
| Transparent, skinned, arbitrary orientation and terrain LOD | Outside v1. Reject explicitly. ComputeFilter is not a prerequisite. |

### Visibility and temporal correctness

Expand world Y downward by the binding limit before instance culling, LOD choice,
occlusion and caster selection. Expand finer bounds too, or disable unsupported
meshlet and cone rejection. Invalidate stale occlusion evidence when a displaced
occluder changes. Preserve common depth and Hi-Z ownership. Derive local XZ
from high-precision object and field origins before view-relative projection.
Never reconstruct absolute float coordinates to subtract a distant origin.

Follow the existing [indexed motion generation check](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/shaders/gpu_scene_motion.vert.hlsl#L94-L116)
and the [mesh motion contract](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/shaders/gpu_scene_meshlet_motion.mesh.hlsl#L89-L100).
A content-version change with continuous identity **requires** previous-field
sampling, even with a stationary transform. Mark all affected bindings dynamic
for any camera-only motion optimization. If a bounded override list overflows,
use the full motion path. A reset, recycled slot, replacement, first appearance,
teleport or camera cut forces zero velocity for invalid history. A camera cut
alone preserves field contents.

## Slice 3 — Placement producer boundary

[Placement C++](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/include/Engine/Placement/placement_point.h#L76-L91)
and [HLSL](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/shaders/placement_common.hlsli#L111-L123) describe a 56-byte
quaternion record. The [procedural batch validator](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/include/Engine/Renderer/gpu_scene_procedural_batches.h#L125-L134)
requires 40 bytes for Placement40. Publishing the native stride through that
format fails validation. Relabelling the bytes as 40 would misaddress later rows.

- Consume a producer-native snapshot after generation and constraints, before
  view culling. Carry tile identity, producer generation, revision, buffer ranges,
  count buffer, prototype mapping, completion dependency and retained holders.
  Reject stale publication and pin all inputs through the final consumer.
- If using the procedural registry, add a distinct versioned format and matching
  decoder in a separate prerequisite PR. Preserve the old tag's meaning. A
  metadata snapshot alone cannot establish GPU completion or buffer lifetime.
- Validate byte capacity using checked arithmetic. In the shader consume at most
  `min(rawCount, capacity, availableBytes / stride)` complete rows, respecting
  the shader array limit. Report overflow and invalid ranges separately.
  See [append counter semantics](https://github.com/striker-samuel/tourmaline/blob/a924daa080aab7b7c171cc3c1fcb40ecc4761c5f/engine/include/Engine/Placement/placement_gpu.h#L30-L44).
- Map a selected prototype to a bounded radius and depth. Treat this source as
  a persistent imprint. Repeating a tile is idempotent under maximum accumulation.
  Retiring it stops future stamps and leaves prior marks until reset. Republish
  active tiles on reset. Never use visible draws or create World nodes per instance.
- Bin stamps by affected texels under fixed budgets. On bin overflow use a
  pre-budgeted complete gather for affected tiles. If that worst-case path
  cannot fit, reject the producer at admission before dispatch. Never silently drop contributions or require production readback.

## Slices 4 and 5 — typed graphs, capture and streaming

Reuse the typed graph document and topology validation. Compile a domain-specific
plan on revision changes. Keep resource binding and generation validation per
publication. Lower the fixed writer first and require parity with slice 1.

| Operation | Typed input | Output |
| --- | --- | --- |
| ContactSource | Accepted event prefix | Stamp stream |
| InstanceSource | Live producer snapshot | Instance stream |
| PrototypeStamp | Instance stream and prototype rules | Stamp stream |
| ShapeStamp | Stamp stream and mapping | Scalar compression in metres |
| History | Prior published version or clear value | Scalar compression in metres |
| Accumulate | History and new compression | Bounded maximum in metres |
| TextureOutput | Compression and unique destination | Next version |
| OptionalCapture / TextureSample | Selected view, then image and mapping | Depth or mask, then sampled scalar |

Reject same-frame cycles, multiple writers, incompatible units, unbounded work
and sampling an output while writing it. History is an inter-frame edge.
Require explicit conversion from capture depth to compression. Later math nodes
can share Placement semantics where units and evaluation agree.

Use the merged selection contract for future capture. Validate live World handles
before selection, give exclusions precedence and keep light layers independent.
A custom view is frame-local. A capture requires separately owned images, declared
graph dependencies and a view budget. Reject feedback through a deformed caster
unless the capture reads an explicitly older version. Keep offline capture separate.

Defer WorldPartition tiling until halo sampling, ownership at seams, eviction,
reload and persistence policies have independent tests. Collision, general
skinning and terrain tessellation remain separate projects.

## Acceptance gates for separate PRs

| Slice | Required evidence before advancing |
| --- | --- |
| 0 — headless contracts | Reject invalid descriptors, foreign handles, stale generations, underestimated bounds and arithmetic overflow. Simulate delayed readers, no-op frames, reset during recording, cancellation and teardown. |
| 1 — GPU writer | Compare test-only readback to a CPU oracle rounded to the selected storage format. Cover non-square extents, edges, empty queues, overflow, reordered stamps, reset, resize, unavailable formats and multiple flights under Vulkan validation. |
| 2 — geometry | Compare color, depth, normals, shadows and velocity at grazing angles and large origins. Change only the field with a fixed transform and oblique camera. Exercise cuts, recycled slots, ray queries, incompatible views, missing variants, occlusion and route changes. Verify exactly one owner. |
| 3 — Placement | Decode two distinct consecutive records with nontrivial quaternions. Reject a 56-byte stream labelled Placement40. Exercise over-capacity counts, truncated buffers, off-camera tiles, reset, retirement and deterministic overflow handling. |
| 4 — compiler | Match the fixed writer, reject invalid graphs and prove revision caching cannot retain stale resources. |
| 5 — optional integrations | Test selection, view exhaustion, capture feedback, tile seams, eviction and reload independently. |

### Small reproducible oracle

Use a 3 × 3 field over [0, 3) metres on each axis with maximum depth 0.25 m.
Stamp (1.5, 1.5) with radius 1 m and depth 0.125 m. Only the centre texel
changes. At (2.0, 1.5) bilinear compression is 0.0625 m. A weaker overlapping
stamp leaves the centre unchanged. A 0.5 m stamp at the same centre saturates
at 0.25 m. A clean frame retains it. Reset without contacts clears every texel.
These values are exactly representable in both candidate formats.

For every runtime slice run relevant WorldFields, geometry, GPU Scene and
RenderGraph tests and compile affected C++ and HLSL variants. Report tested
hardware, routes, image bytes, queue and pool high-water marks, rejected work,
CPU time and GPU timestamps against a feature-disabled baseline. Keep the
disabled path free of field allocations and dispatches. No runtime results
are claimed here.

**Review boundary** — Keep #339 as a draft. Review each implementation slice
independently against the then-current master.
