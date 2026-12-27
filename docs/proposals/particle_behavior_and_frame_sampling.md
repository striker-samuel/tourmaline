# RFC for programmable particle motion and frozen-frame effects

**Draft for discussion.** This is a follow-up to the [particle effect editor RFC](particle_effect_editor.md).
It leaves that proposal's first release and two-torch acceptance scene intact.
All new operators, file fields, budgets and passes below are proposals.

## Decision requested

Approve a first experiment in which an artist can assemble a wall from moving
mesh fragments, then change the motion without editing HLSL. Reuse the proposed
`.tourfx` asset, instance bindings, timing and cook pipeline. Limit the first
compiler to typed operators with a small set of GPU implementations. Measure
that approach before committing to a general shader compiler.

Review frozen-frame rendering separately. It can ship independently of the
motion compiler. An artist who only needs a screen break should be able to
trigger it with one event and a fracture mesh.

## Reference and scope

Alexander Sannikov's ExileCon 2026 presentation shows
[fragments assembling into a wall](https://www.youtube.com/watch?v=2OeT5jKtyvQ&t=815s),
[graph authoring and mesh effects](https://www.youtube.com/watch?v=2OeT5jKtyvQ&t=831s),
[GPU execution](https://www.youtube.com/watch?v=2OeT5jKtyvQ&t=901s) and
[particles sampling a captured frame](https://www.youtube.com/watch?v=2OeT5jKtyvQ&t=928s).
These examples motivate the acceptance scenes. The implementation choices here
are specific to Tourmaline. The speaker's timing for one demonstration cannot
establish a performance target for our renderer.

The first experiment excludes arbitrary user shader code, general rigid-body
contacts, particle-to-particle constraints, gameplay state driven by GPU results,
ribbons, sub-emitters and a replacement material editor. The existing editor
proposal can proceed without any of these extensions.

## Existing seams

| Area | Current behavior | Change proposed here |
|---|---|---|
| [App controls](../../app/src/RenderSettingsUi.cpp#L1300-L1367) | Live emitter parameters include shape, drag, gravity, lifetime and spin. | Keep these controls. Add a read-only summary of the active program and resource costs for authored effects. |
| [Source evaluation](../particle_source_graph.md) | CPU evaluation distributes a sink's rate across retained source points and produces bounded emitter rows. | Keep the row allocator. A target set is one resource binding per sink, so one emitter row can address 256 targets. |
| [Billboard simulation](../../engine/shaders/particles_sim.cs.hlsl) | Integrates gravity and exponential drag with optional local wind transport. | Preserve the current path for existing emitters. Specify the units of any shared operators explicitly. |
| [Mesh simulation](../../engine/shaders/meshparticles_sim.cs.hlsl) | Integrates gravity and quaternion spin, updates size and recycles expired slots. | Add an optional motion program with persistent target identity. Leave legacy mesh motion unchanged. |
| [Snapshot recording](../snapshot_sequences.md) | Captures batches for export and replay with associated scene state. | Give the effect a separately owned sampled image with a lifetime spanning frames. Keep recording independent. |

## Three acceptance scenes

### A. Assemble a wall

Create a fixture of 16 by 16 identical bricks with distinct local rest transforms.
An artist binds the target set to a mesh sink, selects a burst of 256, sets a
seeded scatter radius, varies the start delay by row and exposes settling time.
Preview with gravity disabled. At tick zero each target has one brick. Each
brick starts displaced, moves toward its own target and stays aligned until
the effect expires. Restart with the same seed reproduces the assignment.

Use a 3 m maximum displacement, zero initial velocity, delays up to 0.5 s,
a 0.5 s settling parameter and a 5 s lifetime. At 2 s every center should be
within 1 cm of its target. Initialize rotation to the target orientation and
disable free spin for this fixture. A later rotation operator can interpolate
the shortest quaternion arc. Do not silently fight the existing spin integrator.

**Failure test.** Force capacity to 200. Emit a stable subset of 200 distinct
target IDs, report 56 omissions and leave no duplicate or uninitialized slots.
A strict acceptance run fails if the full fixture cannot be allocated.

### B. Attach particles to a moving surface, then release

Start with a static indexed triangle mesh. Build a triangle area distribution
at cook time, excluding zero-area triangles. Sample a triangle by area and a
uniform point within it using two seeded values u and v. Store the triangle
ID and weights (1 - sqrt(u), sqrt(u) * (1 - v), sqrt(u) * v). The same
attachment must survive camera motion and render culling.

For animated sources, bind a stable topology revision and read deformed
vertices after skinning. Reconstruct the point in world space once per tick
and optionally offset along the deformed normal. A release event freezes the
last position and initializes velocity from the last two valid positions,
with a speed bound and zero fallback on the first sample. Choose a fixed
simulation mesh independent of visual LOD. Missing geometry or a topology
change releases existing particles and suspends new attachments with a warning.
Never reinterpret a triangle ID against another mesh.

**Acceptance.** On a translating, rotating test mesh, attached particles
track a CPU reference within 1 mm at meter scale. After release they travel
independently. Test a paused source, removal, degenerate triangles, mirrored
transforms and a camera-driven LOD transition. Defer animated support if the
renderer cannot supply deformed positions independently of visibility.

### C. Break a frozen image into fragments

Render a numbered checkerboard with a moving stripe. Trigger once while
the stripe crosses a known tile. The first composite must reconstruct the
captured scene. On subsequent frames the stripe stays fixed on moving shards
while the live stripe advances underneath. UI remains live and appears once.

Use a prefractured unit rectangle. Each vertex stores its original normalized
screen UV and its position relative to a shard pivot. Apply the particle
transform only to position. Interpolate the original UV across the triangle
and sample the frozen texture. A single color lookup per shard would lose
the image detail. Use a dedicated overlay draw with no world lighting,
shadow casting or depth writes. Keep the fixture opaque until the final fade.

**Acceptance.** At zero displacement compare the pre-UI composite against
the captured source at matching resolution, allowing one code value per
8-bit channel away from shared edges. Check for holes at shared edges, vertical
inversion, double tone mapping, stale views and recursive capture. Repeat with
MSAA, a resize, two views, overlapping triggers and recording enabled.

## Authoring and compilation

Extend the proposed effect document with optional per-sink programs. The
source graph still answers where to emit. A spawn program initializes state,
a simulation program advances it and a draw program selects a supported
material and output. Reuse stable IDs, typed plugs, undo, parameter exposure
and dependency tracking. Preview and packaged playback consume the same plan.

| Stage | Initial inputs | Allowed output |
|---|---|---|
| Spawn | Event transform, stable ordinal, seed, target set | Initial world position, orientation, velocity, target ID and delay |
| Simulate | Previous state, fixed tick, target, validated parameters | Next position and velocity, optional release flag |
| Draw | Current state, mesh attributes, optional view capture | Mesh material or frozen-frame overlay |

An illustrative extension to a sink in the earlier RFC follows. IDs refer
to records in the enclosing document. The fragment omits the enclosing
asset, its parameter table and its mesh reference.

```json
{
  "sink": 2,
  "programVersion": 1,
  "targetBinding": "wall.rest",
  "spawn": [
    {"id": 10, "op": "target.byOrdinal"},
    {"id": 11, "op": "scatter.sphere", "radiusM": 3.0},
    {"id": 12, "op": "delay.byRow", "maxSeconds": 0.5}
  ],
  "simulate": [
    {"id": 13, "op": "motion.criticalSpring", "settleSeconds": 0.5}
  ],
  "draw": {"id": 14, "op": "draw.mesh"}
}
```

The example shows the ordered operations after resolving graph links. Persist
one editable graph and derive this order at compile time. Never ask authors
to keep both representations synchronized.

1. Validate plug types, resource availability and stage boundaries. Reject
   cycles, unknown versions, duplicate writers, non-finite parameters,
   nonpositive settling time and target access without a provider. Report
   the effect key, sink, node and offending port in the editor and cook log.
2. Sort dependencies with stable ID tie breaks. Fold constants and remove
   unused operations. Derive a resource list, state layout and kernel key.
   Include operator versions and layout in the key. Keep scalar overrides
   in instance data so changing a slider does not recompile the pipeline.
3. Initially recognize only the legacy path and the wall program above.
   Implement the latter with a precompiled compute kernel. Expose supported
   combinations in the editor. Reject unsupported graphs during cook.
   Extend the finite set only after measuring the number of variants,
   dispatch cost and shader build time. An interpreter would add divergent
   per-particle work. Generating HLSL per graph would add compilation,
   packaging and cache invalidation work.
4. Save required target and prototype dependencies with the cooked plan.
   Bump the enclosing format when introducing programs. Older readers must
   reject unsupported required features. Assets without programs retain
   their existing behavior and need no rewrite.

## Motion and runtime ownership

Follow the editor RFC's application clock at 60 ticks per second. Collect an
event with world, instance generation, sink ID, tick, sequence, transform and
seed. Process each event once, including during catch-up. Separate simulation
ticks from presentation frames. A paused or repeated render cannot spawn a
second burst. Derive random streams from stable event and target identities,
never from a GPU free-list slot or thread execution order.

For the wall, transform rest poses once at spawn and keep them in world space.
The moving-surface operator explicitly opts into updated targets. For a fixed
target, integrate a critically damped spring analytically over the active part
of the tick. Let x be displacement from target, v velocity in m/s, h active
seconds and w = 6 / settleSeconds. Starting at rest leaves roughly 1.7% of
the original displacement after one settling interval.

```text
b = v + w * x
e = exp(-w * h)
nextPosition = target + (x + b * h) * e
nextVelocity = (v - w * b * h) * e
```

Before the delay expires, hold the initial pose. Split the crossing tick at
the delay boundary. This operator owns translation for the tick. Skip the
ordinary gravity and position update for those particles. Advance age and
recycle exactly once. Test zero active time, large delays, monotone approach
from rest and a nonzero initial velocity against a double-precision reference.

### GPU data and scheduling

- Keep existing particle structures and dispatches intact for legacy content.
  Start with a separately bounded mesh pool for the experiment using the same
  mesh record layout and existing culling and draw algorithms. Give it its
  own free list, counters and draw ranges. Account for both pools under one
  world budget. Allocate the optional pool only for worlds that request it.
- Store a parallel 16-byte record per experimental slot containing four
  32-bit values for owner index, generation, target index and delay ticks.
  A 65,536-slot example costs 1 MiB for these records alone. Charge base
  particles, free lists, visibility buffers, target transforms and indirect
  commands separately. Surface attachments will need an additional layout.
- Reserve a deterministic range of target ordinals per burst before parallel
  allocation. Grant requests in stable instance and sink order and cap by
  available slots. Use ordinal for target selection and slot for storage.
  On reuse, initialize every auxiliary field before publishing a live slot.
- Schedule upload and reservation, emit, simulate, cull, prefix, scatter and
  indirect draw in dependency order. Declare compute writes and downstream
  reads, including indirect command reads. Reuse the renderer's cached
  structural plans. Bind per-flight values through existing pass conventions.
  Keep event IDs, capture handles and parameter edits out of permutation keys.
- Retain the immutable program revision and owner data until drain completes.
  Hard reset invalidates that owner generation and reclaims its slots once.
  Retire resources after the last in-flight submission. On reload failure keep
  the last good preview with a stale marker. Reject invalid packages at cook.

## Frozen-frame resource contract

Use a view-local capture request keyed by world, view generation and event.
Capture the first presented scene for the event after resolve, post-processing
and tone mapping, before overlays and UI. Exclude old shards from the source.
If several simulation ticks precede one render, only the first accepted event
for that view can capture. Begin shard motion after the first composite.

| State | Action | Transition |
|---|---|---|
| Idle | Accept a trigger if the view and budget are valid. | Pending |
| Pending | Copy the resolved source into a compatible persistent sampled image. If formats differ, use an explicit conversion pass. | Active when the write is ordered before the first sample |
| Active | Read the same image on each draw. Count and drop overlapping triggers for this view. | Retiring on expiry, cancellation, resize or view destruction |
| Retiring | Keep the image and descriptor alive until the last GPU reader completes. | Idle after safe reclamation |

Use an imported persistent image outside transient aliasing. Declare the
source read, destination write and fragment sample in the render graph.
Preserve the layout and submission dependency across subsequent frames.
Use the renderer's existing retirement mechanism. Avoid CPU readback,
device-wide waits and a copy on every active frame. Never sample the image
currently being written as the overlay destination.

Start with one capture per view and a configurable byte budget across views,
including retired images. An RGBA8 image at 1920 by 1080 consumes about
7.91 MiB and at 3840 by 2160 about 31.64 MiB before allocation padding.
Use actual allocation size for admission. Record extent, viewport, UV origin
and color encoding. Decode sampled sRGB once and encode once on output.
Disable the effect with a diagnostic for unsupported HDR paths until a
matching conversion is tested. On allocation failure or invalidation show
the live scene and release the request. Do not borrow another view's image.

## Measurements and release criteria

Record the build revision, GPU, driver, resolution, quality settings, fixed
seed and scene. Warm up 120 frames, then collect at least 600 frames per
configuration across three runs. Compare with the same build with effects
disabled and with the legacy path at matching counts. Keep validation runs
separate from timing runs.

| Workload | What to measure | Acceptance for review |
|---|---|---|
| Existing brush scene and two torches | Pass list, allocations, output, CPU submission and GPU time | No experimental allocation or dispatch when disabled. Investigate any repeatable regression beyond baseline variation. |
| Wall at 256, 4,096 and 65,536 requested slots | Granted counts, CPU event cost, GPU emit, update, cull and draw times | Report p50 and p95 by stage and hardware. No silent drops or per-particle CPU updates. |
| Moving surface with visible and hidden source | Skinning dependency, attachment error and release cost | No stale reads or jumps on visibility changes. |
| Screen break at 1080p and 4K | Capture frame separately from steady overlay, peak bytes, retirement backlog | One capture per accepted trigger, no host readback, no leaks after repeated restart. |

Expose requested, granted, expired and dropped counts per instance and sink,
plus active revision, target count, capture state and rejection reason. Read
GPU counters asynchronously. Show the frame age of delayed measurements.
Use pass timings for shared dispatches and avoid claiming exact per-instance
time without isolated measurements.

Run CPU validation for graph errors, serialization, stable ordering, tick
boundaries and spring math. Run GPU fixtures with validation layers and
multiple frames in flight. Compare images and counters on a cold packaged
launch without editor settings. Exercise undo, failed reload, prefab overrides,
world teardown and repeated enable/disable. Keep capture comparisons separate
from replay metadata checks. Exact cross-device floating-point replay is
outside this proposal.

## Delivery sequence

| PR | Scope | Exit condition |
|---|---|---|
| 1 | CPU reference, target fixture and typed compiler subset behind an opt-in switch | Valid and invalid graphs have tests. The 256 rest poses and expected sample times are checked in. |
| 2 | Bounded GPU pool, wall kernel, mesh draw integration and counters | Scene A passes, including capacity pressure, restart and disabled-path comparison. |
| 3 | Editor controls, undo, package dependency tracking and binding overrides | A cold launch reproduces the authored wall. The earlier torch fixture still passes. Depends on the editor RFC's asset support. |
| 4 | Independent view capture and overlay prototype with a fixed fracture mesh | Scene C passes, including concurrent recording and safe retirement. Can start alongside PR 1. |
| 5 | Static surface sampling, then animated attachment in a separate change | Scene B passes for each supported provider. Publish the cost of retaining hidden source geometry. |

Each experiment must be removable by disabling its feature and unloading
its resources after in-flight work completes. Preserve authored documents
when a feature is unavailable. Report unsupported nodes instead of silently
converting them to another effect.

## Questions for maintainers

1. Is a separate, bounded mesh pool acceptable for the first measurement,
   or should we first measure a shared pool with a per-slot program tag?
   The separate pool isolates legacy dispatches at the cost of extra draw
   ranges and possible unused capacity.
2. Should the first capture include scene overlays such as damage numbers?
   The proposed pre-overlay boundary keeps those elements moving with UI.
3. Which desktop GPU and scene should set the release budget? Establish
   thresholds from the baseline before expanding the operator set.
