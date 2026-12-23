# RFC for GI fallbacks and frame budgets in open worlds and compact levels

**Status** — Proposed for discussion. This document changes no renderer defaults.
[PR #449](https://github.com/striker-samuel/tourmaline/pull/449) handles coarse
cascade contraction separately. This proposal can be reviewed independently.

## Decision requested

Adopt an opt-in hybrid diffuse lighting policy, stream baked pages within a
fixed memory budget, and expose two level profiles through the existing quality
settings. Keep explicit lighting modes available for comparisons. Collect frame
and image evidence before promoting either profile to a default.

## Why these changes belong together

Consider a camera crossing a landscape, entering a dark building and returning
outside. The landscape needs stable distant lighting. The doorway needs valid
indirect lighting while geometry streams in. A small room benefits from dense
local probes. Enlarging the live grid alone raises the cost of filling it after
a camera cut and leaves devices without ray queries behind.

- [WorldRenderer](../../engine/src/Renderer/WorldRenderer.cpp) normally uses
  two live cascades in explicit DDGI mode. On ray-query devices a transient
  acceleration structure miss can expose sky ambient even with a bake loaded.
  Automatic mode can request one near cascade when diffuse captures or baked
  pages exist. Its page eligibility is coupled to the DDGI request.
- [Grid definitions](../../engine/include/Engine/Rendergraph/ddgi_types.h)
  give each cascade 16 × 8 × 16 probes. At 128 rays per probe a full refresh
  launches 262,144 primary rays per cascade before relocation and secondary
  work. Refreshing one quarter costs 65,536. These counts do not predict GPU time.
- [Standard pages](../../engine/include/Engine/GI/ddgi_page.h) span 14 m per
  axis. The [shader](../../engine/shaders/ddgi_sample.hlsli) can inspect up to
  512 descriptors on a miss. Large manifests and uncovered pixels are the
  cases to benchmark before increasing the cap.

## 1. Resolve diffuse coverage independently of live tracing

Add a hybrid option to [session quality](../../engine/include/Engine/Renderer/WorldRenderer.h).
Resolve capabilities per view, publish valid resources per frame and choose
coverage per shaded surface. Keep existing explicit DDGI, baked, sky, off and
inspection modes unchanged, including direct-only output in empty baked mode.

| Condition in hybrid mode | Expected result |
| --- | --- |
| Valid live sample | Use its coverage and blend the remainder into the best valid fallback |
| Ray queries unavailable, live budget zero or current TLAS unavailable | Skip live traces and keep eligible baked pages available |
| Page missing, stale, pending upload or invalid for the current sun | Use the existing authored ambient selection, including eligible lightmaps, local volumes, probe grids or terrain SH9 |
| No valid authored source | Use sky IBL when allowed, otherwise retain direct lighting |
| Live tracing resumes | Admit only valid samples for the current lattice and gradually restore live weight |

For a valid live weight L and page weight P, both clamped to [0, 1], use
`L * live + (1 - L) * (P * page + (1 - P) * ambient)`. Invalid inputs receive
zero weight and must never be dereferenced. Blend in linear space and apply
each source's gain once. Preserve the existing specular and transparency paths.
Keep the solar key and static sun checks in `BakedDdgiAvailable`. A changing
clock must never silently enable a stale static bake.

Report the effective source weights and rejection reason in the debug view.
Screen-space probes still require ray queries. Treat diffuse SSGI as an
optional enhancement only when its depth, G-buffer and composition inputs
exist. Disable it for MSAA and explicit DDGI as today. Record why it was skipped.

## 2. Bound lookup and residency costs

Use [WorldPartition interest](../map_streaming_integrator.md) to request pages
near each active camera. Share payloads across views. Prioritize visible cells,
then prefetch along motion. Evict outside a larger retention radius to avoid
repeated loads at boundaries.

1. Build a sparse CPU index keyed by world identity, bake generation and signed
   cell coordinates. Keep the existing page format. Use floor division for
   negative coordinates and a half-open ownership rule on shared faces.
2. Publish a camera-relative 3D indirection table per view. A cell holds a
   resident slot and generation or an invalid sentinel. Check bounds before
   lookup. Allow at most eight candidate cells at an exact shared corner to
   preserve fallback to a valid neighbor. Compare against the current scan
   on face, edge and corner fixtures before replacing it.
3. Publish descriptors only after upload completion. Ignore stale requests
   after a world change. Retire slots after every referencing frame completes.
   Count uploading, resident and retiring allocations against the byte cap.
   When full, defer requests and use the next valid lighting source.

Keep the current 512-slot ceiling initially. Larger worlds can have more
pages on disk than in flight. Measure the extra table memory and update costs
against the existing scan on small levels before enabling it there.

## 3. Expose bounded work and level profiles

Keep scene-authored exposure, materials and effect intent intact. Apply a
profile as session settings, then explicit user or test overrides, then
hardware and resource constraints. Log requested and effective values. Preserve
existing behavior when no profile is selected.

Expose rays per probe, grid dimensions, fine and coarse update shares, total
primary rays per frame, resident bytes, upload bytes per frame and acceleration
structure build work. Validate dimensions and allocations before changing a
grid. Rebuild only affected resources and invalidate incompatible history.
Track relocation and bounce rays separately. Schedule new or moved probes
first, reserve work for aging probes and leave deferred invalid probes on the
fallback path. Split large builds where supported and report unavoidable
overruns. Never trace against stale geometry.

The following values are **trial configurations** for a 60 Hz evaluation.
Shadow columns give directional tile resolution and distance, then maximum
shadowed spot and point lights. Ray caps cover both cascades combined.

| Profile | Scale | Shadows | Spot / point | Live cascades | Primary rays/frame | SSR steps | Volumetrics |
| --- | ---: | --- | --- | ---: | ---: | ---: | --- |
| Open low | 67% | 512 / 60 m | 2 / 0 | 0 | 0 | 0 | Off |
| Open medium | 80% | 1024 / 120 m | 4 / 1 | 0 | 0 | 16 | Low |
| Open high | 100% | 2048 / 200 m | 8 / 1 | 1 | 65,536 | 32 | Medium |
| Open ultra | 100% | 4096 / 300 m | 12 / 2 | 1 | 131,072 | 48 | High |
| Compact low | 75% | 1024 / 30 m | 2 / 0 | 0 | 0 | 0 | Off |
| Compact medium | 85% | 1024 / 50 m | 4 / 1 | 1 | 65,536 | 16 | Low |
| Compact high | 100% | 2048 / 80 m | 8 / 2 | 2 | 131,072 | 32 | Medium |
| Compact ultra | 100% | 4096 / 120 m | 12 / 4 | 2 | 262,144 | 64 | High |

Use terrain captures and targeted building bakes outdoors. Test detail radii
of 35, 65, 100 and 150 m across the open tiers. In compact scenes compare
one cascade plus a bake against two live cascades at equal frame cost.
On non-RT devices set live work to zero for every tier. A future automatic
controller could reduce optional updates and render scale under sustained
pressure, with a cooldown before recovery. Benchmark fixed settings first.

## 4. Validation criteria for implementation PRs

Run matching baseline and candidate builds with the same content, seed,
camera tape, exposure, clock, output resolution, GPU and driver. Record
[repeatable captures](../agent_snapshot_cli.md) and follow the
[DDGI validation guide](../ddgi_correctness_validation.md). Keep cold loads
separate. For each warm route discard 120 frames, then capture at least 1,800
frames per run across three runs. Publish the raw counters and paired lit views.

| Test | Pass criteria |
| --- | --- |
| CPU source matrix | Cover RT on/off, TLAS loss, live disabled, missing pages, sun mismatch and solar interpolation. Weights sum to one within 0.0001. No invalid source is accessed. Explicit modes retain baseline behavior. |
| Page lookup | Compare valid page identity and irradiance against the scan on negative coordinates, seams, sparse holes and manifests above 512 pages. At most eight candidates per sample regardless of manifest size. Document any tie at shared boundaries. |
| Residency stress | Traverse rapidly, teleport, reverse direction, switch worlds mid-upload and run two views. No stale slot reads, validation errors or byte-cap breaches. Deferred requests recover once capacity returns. |
| Lighting continuity | Cross a doorway and a cascade boundary in both directions. Force one frame of TLAS loss. Inspect lit images and source weights together. A valid fully covered page prevents a sky-only frame. No stale static bake during clock playback. |
| Work limits | Check resets and ordinary frames. Primary rays and upload bytes remain within configured limits, zero live budget emits no live traces, and every eligible probe refreshes within a full scheduled cycle in a stationary scene. |
| Full frame | Report CPU and GPU p50, p95 and p99 plus peak VRAM, cold-load maximum and frames over 16.67 ms. For a claimed 60 Hz tier require warm p95 at or below 16.67 ms and p99 at or below 20 ms on the named hardware. Report failures per route. |

Time streaming and scene updates, depth and visibility, shadow passes, light
clustering, acceleration structures, GI, main shading, transparency, AO and
reflections, volumetrics, post-processing, upscale, UI and present waits.
Use end-to-end frame timing for the target because queue work can overlap.

## Delivery order

1. Land counters, reference captures and source-selection tests.
2. Add opt-in hybrid fallback behind a switch. Compare with explicit modes.
3. Validate indexed lookup against the scan before introducing eviction.
4. Add work limits and profiles. Publish results on RT and non-RT hardware
   before choosing defaults or implementing automatic quality adjustment.

Each stage retains the previous path for comparison and rollback. Reviewers
should decide whether the indexed path earns its cost on compact levels and
which devices and scenes qualify each tier. No benchmark results are claimed here.
