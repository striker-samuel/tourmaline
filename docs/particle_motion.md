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
  topology releases the burst. Skinning is deferred until a visibility-independent
  source of deformed positions is available.

The host reserves from a world slot budget that includes legacy occupancy.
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
The benchmark does not include host readback in timed frames.

27 December 2026, Release, base ba897708d plus this GPU change, RTX 5070 Ti,
621.47, shared pipeline cache, Vulkan 1.3, validation off for timing.
The orthographic lab renders RGBA8 and reversed D32 at 512 by 320, 1x,
without scaling or scene effects. Every piece has 36 indices. Seed 42.
Each size had three runs of 120 warm-up and 600 measured frames. Each
number below is the median of the three run percentiles in microseconds.
The legacy comparison seeds the same burst before warm-up and replaces
only simulation with the legacy spin kernel. The idle case clears the
attachments with no pool or particle dispatch.

| Pieces | Logical bytes | CPU trigger p50/p95 | CPU declaration p50/p95 | GPU frame p50/p95 | Legacy frame p50/p95 |
|---:|---:|---:|---:|---:|---:|
| 0 | 0 | – | 0.30/0.40 | 1.98/2.02 | – |
| 256 | 68,600 | 0.20/0.90 | 3.10/3.30 | 19.01/20.10 | 19.74/20.19 |
| 4,096 | 837,080 | 0.20/1.20 | 3.10/3.50 | 28.74/29.15 | 28.77/29.31 |
| 65,536 | 13,132,760 | 0.20/1.20 | 4.20/5.00 | 205.47/210.91 | 203.55/205.76 |

| Pieces | Emit | Step | Cull | Prefix | Scatter | Build | Draw |
|---:|---:|---:|---:|---:|---:|---:|---:|
| 256 | .80/.83 | .80/.83 | .74/.77 | .80/.80 | .74/.74 | .80/.80 | 4.38/4.77 |
| 4,096 | .90/.90 | .90/.90 | .90/.90 | .80/.80 | .83/.83 | .80/.80 | 12.06/12.35 |
| 65,536 | .96/.96 | .93/.96 | 1.09/5.86 | .80/.80 | .90/.90 | .80/.80 | 137.70/139.10 |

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
