# Particle motion

A mesh burst has a fixed simulation clock at 60 Hz. The source graph supplies
an event for one sink. The motion graph compiles to an implementation key and
a parameter record. Values and stable authoring IDs do not affect that key.
The compiler validates the declared types, follows connections back from a
single draw operation and omits unused operators. The GPU sees a typed
parameter block and a target resource. No shader code comes from the asset.

- Wall assembly uses one local transform per ordinal, one random stream per
  seed and ordinal, and a delayed analytic critically damped spring. Rest
  coordinates are transformed only on emission. The spring owns translation.
- Surface attachment samples a fixed indexed triangle mesh by area. It stores
  barycentric weights and an index into the cooked table. The table retains
  the original triangle ID. Attachment is independent of render LOD and
  visibility. A release holds the last valid position for the release tick
  then coasts with the speed-limited velocity. A missing provider or changed
  topology releases the burst. The **Skinned panel** target uses two joints
  on a six-vertex simulation mesh. The editor and cooked player evaluate
  it at each attachment tick, even when no draw survives culling.

The host reserves from a world slot budget that includes continuous mesh occupancy.
Use stable instance and sink order when admitting simultaneous requests.
A burst occupies one independently bounded pool through drain. Every slot has
the same lifetime so the pool can claim and return an entire contiguous range
at once. Capacity pressure drops the ordinal suffix, or rejects a strict
request. The optional pool uses the existing 144-byte mesh state and
visibility, prefix, scatter and indirect build kernels. The 16-byte identity
lane carries owner, generation, target and delay. The spin lane stores the
rest position and exact delay for walls, or weights and release state for
surface attachments. Each owner has one live generation. A new generation
hard-resets the owner. Repeated presentation of the same tick only updates
visibility. An attached source advances at most eight samples per submission,
keeping any remaining ticks pending. Call `destroy` before releasing the graph
or the shared budget.

## Reproduction

Build `ParticleMotionTests` and `PlacementGpuTests` with Ninja. Run the
former for the CPU reference, then run `PlacementGpuTests --motion` in
the build folder for device parity and `--bench-motion` for timestamps.
The benchmark includes non-blocking counter collection. Each flight owns a
16-byte host-visible counter. The compute shader publishes a snapshot at
spawn and expiry. The next use of that flight reads the result after its
normal fence, including while paused. There is no copy submission or wait
for a measurement. The stage shows the sample age in presentations and
drops previous measurements on restart.

27 December 2026, Release, base 8f26b101f with scene lighting, RTX 5070 Ti,
621.47, shared pipeline cache, Vulkan 1.3, validation off for timing.
The orthographic lab renders RGBA8 and reversed D32 at 512 by 320, 1x,
without scaling or scene effects. Every piece has 36 indices. Seed 42.
Each size had three runs of 120 warm-up and 600 measured frames. Each
number below is the median of the three run percentiles in microseconds.
The spin comparison seeds the same burst before warm-up and replaces
only simulation with the continuous spin kernel. The idle case clears the
attachments with no pool or particle dispatch.

| Pieces | Logical bytes | CPU trigger p50/p95 | CPU declaration p50/p95 | GPU frame p50/p95 | Spin frame p50/p95 |
|---:|---:|---:|---:|---:|---:|
| 0 | 0 | – | 0.40/0.40 | 1.98/2.02 | – |
| 256 | 68,712 | 0.20/0.80 | 3.00/3.30 | 19.07/20.03 | 19.87/20.38 |
| 4,096 | 837,192 | 0.20/1.00 | 3.10/3.40 | 28.90/29.50 | 28.86/29.34 |
| 65,536 | 13,132,872 | 0.20/1.00 | 4.20/5.40 | 206.21/211.33 | 212.06/214.50 |

| Pieces | Emit | Step | Cull | Prefix | Scatter | Build | Draw |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 256 | 4.80/5.09 | .83/.86 | .77/.77 | .80/.83 | .64/.77 | .80/.83 | 4.51/4.70 |
| 4,096 | 6.94/7.10 | .93/.96 | .90/.90 | .80/.83 | .86/.86 | .80/.83 | 12.19/12.42 |
| 65,536 | 50.27/52.13 | .96/.99 | 1.09/5.82 | .80/.83 | .93/.93 | .80/.83 | 138.18/139.65 |

The stage table reports render graph timestamp intervals. The sub-microsecond
compute intervals omit some work, as shown by their weak scaling with bytes
and the gap to full GPU time. Use whole-frame timings for comparison. Each
run has 10 triggers, 590 updates and 600 draws. Memory counts omit allocator
padding, pipeline objects and the shared render targets.

A separate Khronos validation run including synchronization checks found
no errors. Maximum wall position deviation from the CPU reference was
0.00146 mm. The 200-slot case reported 56 omissions. The mirrored moving
panel test paused and culled the source, sampled every third presentation
tick, then released on schedule or on source removal. Maximum deviation
including coasting was 0.0204 mm.

## Deformed attachments

In Particles, select an emitter and choose **Behavior → Skinned panel**.
Solo the emitter, pause and step through the bend. The release time (seconds),
normal offset (metres) and maximum launch speed (metres per second) are the
same controls used for a rigid surface. `particle S motion ID skinned` selects
the same serialized target over authenticated editor TCP.

For a custom mesh, build the area distribution from the fixed bind pose
and retain its source vertex indices. Set `Launch::surfaceVertices` to
the source vertex count and supply `Launch::pose`. The provider receives
burst age in ticks. It returns the topology revision, mesh transform and
a span of mesh-local float4 positions in the original order. Use
`skinSurface` with the palette for that tick and the engine's packed joint
indices and weights, or provide other deformed positions directly. Sample
the animation independently of rendering. Reuse scratch space on the next
callback. The player copies each pose before requesting the next one.
Keep one simulation topology per launch. Models with different topology
require separate launches.

Only deformed targets reserve position storage, bounded by 65,536 vertices
per source and 16 MiB per world by default. Storage is 16 bytes times
vertices times eight catch-up steps times flights. Each step reads its own
range through the parameter block. The shader looks up the three indexed
vertices and uses the deformed face normal. The CPU never walks particle
slots. A missing, nonfinite or short stream prevents a new burst and
releases already attached particles at their last valid positions.
After release the provider is no longer sampled.

28 December 2026 on the same GPU, Release, shared cache. The test used the
512×320 lab with 4,096 pieces, three sets of 120 warm-up and 600 measured
frames each. Median per-run p50/p95 in **microseconds** follows. The hidden
case culls all pieces while the same simulation keeps ticking.

| Panel | Logical bytes | CPU declaration | Whole GPU frame |
| --- | ---: | ---: | ---: |
| Rigid | 706,504 | 3.40 / 3.90 | 28.93 / 29.31 |
| Skinned | 708,168 | 3.90 / 4.60 | 28.90 / 29.34 |
| Skinned, hidden | 708,168 | 3.80 / 4.10 | 19.17 / 19.58 |

These timings cover a six-vertex source with two flights. Larger simulation
meshes cost more to skin and upload. The separate validation test exercised
eight-tick catch-up, a paused and mirrored source, culling, short poses,
budget refusal, restart and timed release. Maximum skinned position error
through coasting was 0.0153 mm. The editor mouse and TCP test checked
repeatable paused pixels, movement, undo and redo with zero dropped pieces.

## Screen break

In Particle Lab, select an emitter and choose **Behavior > Screen break**.
Solo shows a numbered calibration plate. Pause, restart and step. The orange
stripe moves across the live plate. Its original pixels move with the pieces.
An impulse of zero holds the frozen image until the final fade. Tint and
world lighting never affect a screen overlay.

For playback, keep one `FrozenFrame` per view and share a `CaptureBudget`.
Pass a prefractured binding to `request`. Send the final resolved SDR8 pass
to the target and origin returned by `route`. Call `composite` before UI.
Call `cancel` on view teardown while the graph is still alive. The trigger
frame writes the post-processed scene directly to an external sampled image
instead of reading from a swapchain attachment. Every shard samples its
original UV. The output encoding matches the image and the UV origin is
top left. Later frames draw the scene in the original destination. Overlap,
unsupported formats, stale views, resize and allocation failures have
explicit diagnostics. The budget tracks actual resident image allocations
until the graphics timeline retires them. Mesh memory costs another 64 bytes
per shard. The shader modules belong to the view and survive restarts.

### Device test

Run `PlacementGpuTests --screen` for correctness, `--bench-screen` for
timestamps. On the same device as above, Release at 430d568fe plus the
screen change, the calibration plate is rendered directly at display
resolution without a 3D scene, internal scaling, AA or UI. The test
uses 256 pieces, seed 42, one trigger every 60 frames. Three runs of
120 warm-up and 600 timed frames each. Each row gives the median of
the three p50/p95 pairs in microseconds. The 10 trigger frames and
590 intervening frames are measured separately in each enabled run.
GPU totals include the live plate. CPU covers graph declaration and
trigger processing. No timed readbacks.

| Display target | GPU plate only | GPU trigger | GPU active | Shard draw active | CPU trigger | CPU active | Peak image MiB |
|---|---:|---:|---:|---:|---:|---:|---:|
| 1920 × 1080 | 11.07/11.26 | 24.45/24.54 | 18.69/22.94 | 7.39/11.68 | 205.7/241.2 | .7/.8 | 16.88 |
| 3840 × 2160 | 36.22/36.38 | 77.79/78.18 | 56.13/71.39 | 19.78/35.07 | 222.1/286.4 | .7/.8 | 63.75 |

One active allocation plus one retiring allocation accounts for the peaks.
With synchronization validation on, every channel matched exactly on the
first and paused composites, including edges, at both sizes in sRGB and
in a simultaneous 591 × 327 UNORM view. The fixture checks live and frozen
stripe pixels, rejected duplicate events, resize, expiry, generation change,
unsupported formats, budget denial and the retirement balance.

## Cooked effects

Add an include such as `include content/effects/*.tourfx` in a recipe
pak. The project issues a stable `project::effects` key per effect (kind
123, IDs 0xD000 to 0xDFFF). The registered path identifies the authored
asset. Its package payload is a compiled FXP2 plan. It stores source
selectors, collapsed height filters and typed settings per sink. Each
program includes its kernel layout key and resolved dependencies. Wall
rest transforms, indexed pieces, area distributions and screen UVs are
built during cook. The source file and editor layout are unnecessary at
runtime. Ordinary packages resolve the built-in brick, panel, chip and
screen. A native cooker may supply another geometry resolver. Missing
resources fail the build with the effect path and sink ID.

`loadEffect(registry, key, plan, error)` uses the session's content
registry. A failed read or decode leaves the previous plan intact.
`bindEffect` resolves the anchor, optional instance overrides and any
world-specific point providers. The provider returns world coordinates.
Missing providers fail explicitly. Identical selectors share a single
lookup per activation. A mesh emitter's bin is relative to the installed
placement palette. A burst consumes one source row regardless of its
target count. A rate override applies only to continuous emission.

## Playing a plan

After loading a plan, call `WorldRenderer::Effects().play(plan, launch, error)`
between frames. Assign a nonzero instance and generation to the launch.
A stale stop cannot affect a newer generation. Inspect the instance for
admission counts and warnings. Stop it explicitly when the owner goes away.
The renderer advances the player and retires its resources on detach.
A frozen frame belongs to the presenting view and captures the display
image after antialiasing and before UI. A world-space piece uses the scene's
sky and sun at its vertices. This approximation omits local lights and
cast shadows. The isolated stage uses fixed lighting for reproducibility.

For a cold-load check, run `ProjectPipelineTests` and pass the published
effects pak to `PlacementGpuTests --effect-pak <path>`. The test uses the
registry key, compares both the initial frame and tick 120 with the
preview, and exercises expiry, retry, capacity limits and stop.
