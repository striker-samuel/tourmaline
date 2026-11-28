# Experimental proposal: HLOD-backed shallow SVOGI for DDGI cascades

**Status: experimental design / research proposal. No implementation, benchmark,
hardware support claim, or production commitment.** This is an alternative to
the baked far-field approach in PR #417; it neither supersedes nor modifies that
PR. Keep existing runtime GI modes and the CPU baker until the experiments pass.

## Goal

Provide inexpensive dynamic diffuse GI for medium and far distances in large
streamed worlds, with progressive editor updates and a scalable path that does
not require hardware ray queries. Preserve accurate near-field lighting where
RT is available. Baked lighting is an optional cache/export, not a mandatory
far-field source.

The central experiment is a shallow, sparse, world-space voxel radiance field
built from simplified geometry, with cone tracing amortized into sparse probes
instead of performed per shaded pixel. This is a deliberately approximate
SVOGI variant, not a full-depth scene-wide SVO or a claim of reference-quality
global illumination.

## Proposed ownership and cascade policy

| Tier | Example reach | Producer | Initial sampling scale |
| --- | --- | --- | --- |
| Near | 0–15 m | Hardware DDGI (if supported) | Existing 1.5 m probe spacing |
| Medium | 15–60 m | Shallow voxel GI from simplified LOD meshes | 0.5–1 m voxels |
| Far | 60–200 m | Shallow voxel GI from HLOD proxies | 2–4 m voxels |
| Very far (optional) | 200–800 m | Sparse coarse HLOD field | 8–16 m voxels |

All distances, spacings and page sizes are tuning candidates, not requirements
or measured results. Keep the near and coarse DDGI configuration available as
the baseline. Start with two voxel levels and expand only after measurement.

The final shaded diffuse result is a weighted replacement, never an additive
sum of complete ambient solutions. Fade using actual coverage and face distance,
including vertical boundaries. Invalid or absent fine coverage falls to valid
coarser coverage, optional compatible baked data, then sky. An unavailable
voxel page must not be interpreted as empty space or zero radiance. Different
source scales must use a consistent linear HDR irradiance convention (E; apply
Lambertian albedo/pi once). Direct sunlight stays in the direct-lighting pass.

On a device with no ray queries, choose voxel-only probes at initialization.
A future software SDF near-field producer can be optional if its coverage and
acceleration requirements are met. No ray-query-capable SPIR-V modules, RT
descriptors or TLAS allocation may be required solely for voxel GI.

## 1. Reuse ownership and streaming, not necessarily storage

Relevant existing systems:
- `Engine/WorldPartition/WorldPartition.h`: world tile scheduling and provider
  ownership.
- `Engine/WorldFields/WorldFieldTypes.h`, `WorldFieldGpu.h` and
  `world_field.hlsli`: signed brick coordinates, clipmap windows, tagged
  page tables, residency and parent fallback.
- `Engine/Renderer/gpu_scene_hlod.h` and
  [GPUScene HLOD notes](gpu_scene_hlod.md): reference hierarchy selection,
  not a production HLOD geometry producer.
- [DDGI spatial tracing backends](ddgi_spatial_backends.md): specialized
  pipelines with concrete ownership; don't invent a universal query abstraction.
- `Engine/GI/bake_inputs.h`: geometry-cell hashes and environment/light
  invalidation, useful for persistent caches.

WorldFields currently uses 64³ interior bricks and reserves GPU-generated
update mode. Do not assume that dynamic radiance updates are implemented.
Prototype a dedicated GI atlas using 8³ or 16³ interior bricks, a small halo,
and a shallow local mip hierarchy (e.g. 16 → 8 → 4 → 2 → 1). Reuse the
partition's admission and scheduling contracts; do not alter generic
WorldFields formats or hardcoded shader dimensions for the experiment.

Use integer world coordinates and a level in each key. Separate logical page
identity from physical atlas allocation. The parent hierarchy is bounded;
avoid pointer-heavy per-voxel octree traversal, per-frame global rebuilds,
and dense allocations proportional to entire world size.

## 2. Geometry producer

Voxelize static, simplified triangle meshes into dirty bricks. Initially use
existing resident mesh LODs; then add cooked HLOD parent proxies when their
coverage is proven. Select GI geometry by world-space error relative to voxel
size, independently of camera raster LOD. Require a covering resident proxy
before replacing children; never double-voxelize both parent and child.
Preserve roofs, floors, walls and other large occluders; simplified appearance
is less important than conservative occlusion. Missing proxies are unknown,
not transparent.

Start with static opaque geometry and terrain only. Alpha-masked vegetation,
transmission, skinned/dynamic objects and local-light injection are separate
follow-ups. Do not claim their coverage before implementation. Use conservative
voxelization and deterministic reduction when multiple surfaces share a voxel.
Keep occupancy separate from material and lighting. Prototype diffuse albedo,
emissive and a compact normal/coverage representation; evaluate directional
opacity and radiance (six lobes or faces) against an isotropic baseline.

## 3. Lighting producer and probe gather

The compute graph is:

1. Dirty geometry voxelization -> occupancy/material pages.
2. Sun/sky/emissive injection -> direct outgoing voxel radiance, with occlusion
   computed against resident voxel geometry (no RT dependency).
3. Directional opacity/radiance mip reduction, with cross-brick halo refresh.
4. Bounded cone gather into coarse irradiance probes; optional second diffuse
   bounce from previous published radiance only, with damping and an energy
   clamp.
5. Publish immutable probe/radiance generations and shade using the same
   irradiance ownership policy as DDGI.

Select a specialized compute pipeline per producer. Start with one diffuse
bounce and a fixed small cone set. Choose a mip from cone diameter, advance
according to voxel/mip footprint, front-to-back composite opacity/radiance,
and terminate on distance, opacity or sample budget. Incomplete coverage
returns a validity/confidence signal. Do not fake DDGI distance moments from
cone opacity: either define and validate an explicit voxel-probe visibility
representation or use a separate coarse-field sampler. Avoid a cone march per
pixel in the first experiment.

Sun changes relight resident geometry without revoxelization. Geometry
changes also invalidate dependent radiance and probe gathers. Keep injected
direct and propagated bounce fields separate to prevent accumulating energy
each iteration. Near RT and far voxel feedback must not form an undamped
same-frame cycle; cross-tier transport is a separate measured experiment.

## 4. Interactive editor and dirty regions

Maintain separate revisioned dirty sets for geometry, light injection, mip
propagation and probe gather. On geometry edits, invalidate the union of old
and new world bounds plus the appropriate transport influence. Update neighbor
halos and ancestors. For global sun/sky changes invalidate the relevant
radiance generations only. Use conservative dependency reach or explicitly
bounded transport; a local geometry change can affect distant sun shadows.
For unknown reach, invalidate the affected lighting level conservatively.

The editor queues work on the render thread, not a blocking CPU baker call.
Prioritize visible/near pages, then dirty age, with a fairness mechanism.
Budget by pages, voxels/cones and measured GPU time. Start with a small fixed
dispatch budget, then tune using timestamps; no guaranteed millisecond cost.
Coalesce rapid transform edits, cancel obsolete jobs by revision, and retain
the previous complete page while a replacement is generated. Publish only
after GPU completion; respect frames-in-flight and immutable descriptors.
Unpublished pages fall through coverage, not to a black flash. Expose pause,
resume, progress counters, residency/dirty overlays and a time budget in
the editor after the basic renderer path is validated.

Optional cache: save completed voxel/probe generations, with schema and
algorithm version, geometry/environment/light/config hashes, page coordinates,
validity and relevant LOD identities. Reuse the existing asynchronous
readback facility at explicit persistence checkpoints, never a blocking
readback per frame. Preview may show stale lighting during a rebake; final
cook must reject stale or incomplete pages. No new persistent format is
committed until quality and memory measurements justify it. PR #417's baked
far field and proposed GPU page baker remain independent options.

## 5. Milestones and acceptance gates

| Stage | Deliverable | Gate |
| --- | --- | --- |
| A | CPU page/mip addressing, dirty queue, budget and residency reference | Tests for negative coordinates, wrapping, dirty ancestor/halo propagation, stale jobs and missing parents |
| B | Static opaque/terrain voxelization and debug views from existing LODs | Conservative coverage; deterministic occupancy; no stale/double-owned geometry |
| C | Direct radiance injection and shallow directional mip chain | Static sun/sky, occlusion, HDR energy, edits without unnecessary revoxelization |
| D | Coarse probe gather and cross-fade with near DDGI | Fixed-camera stability; transitions at all faces; invalid coverage and no-RT validation |
| E | HLOD producer and streaming | World-stable proxy choice, eviction, missing pages, proxy coverage and memory limits |
| F | Editor incremental scheduling and optional persistence | Nonblocking interaction, repeated edits, canceled work, scene reload, versioned cache roundtrip |

No automatic enablement or replacement of existing GI until these gates pass.
Initially gate the experimental path behind an explicit opt-in setting; expose
a separate voxel-only mode to test capability selection. Proposed flag names
are not implemented interfaces.

## 6. Measurement plan and known risks

Compare existing DDGI, baked far field, voxel-only, and hybrid RT/voxel modes
on the same views, assets, exposure, direct lighting and AA. Use fixed-camera
temporal sequences, moving-camera paths, a local geometry edit, sun rotation,
and streaming across tile boundaries. Include thin walls, enclosed rooms,
large outdoor terrain and colored emissive surfaces.

Report per-pass GPU timing (steady state and dirty bursts), frame-time tails,
resident and peak VRAM, page churn, convergence time, invalid coverage,
light leak/occlusion errors, and temporal differences. Use the existing
benchmark harness and real hardware with and without RT support. Validate
shader capabilities and render-graph synchronization. The small GPU budgets
discussed for this design are goals only, not evidence of feasibility.

Principal risks: thin-wall leakage, coarse HLOD holes, biased cone
integration, directional filtering cost, sun-shadow dependencies spanning many
pages, VRAM spikes during replacement and temporal seams. If the coarse
voxel field is too expensive or unstable, retain the baked fallback and
measure a cheaper voxel-only occupancy or SDF-assisted probe producer instead.

This PR is documentation only: no shaders, renderer changes, tests, assets or
performance claims.
