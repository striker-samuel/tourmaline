# GPU Scene visibility and shadow throughput: RTX 5070 Ti grid

## Baseline and scope

Reported by the maintainer, Sponza 32x32, 1024 references, GPU-driven,
--bench 130: box off 38.95 ms frame / 21.0 ms PCF raster / 215.7M shadow
triangles; box on 32.06 ms / 14.7 ms / 110.6M. These are supplied results,
not reproduced by this PR. PCF raster timestamps can include local shadows;
instrument cascades individually. The current master already implements
source-level shared reference prototypes (b20aa66); do not introduce a
second instance registry or assume the reported counters prove GPU ownership.

## Correct visibility matrix

| Path | Visibility granularity | Temporal occlusion |
| --- | --- | --- |
| Main GPU Scene indexed whole-submesh | instance frustum; whole-instance union sphere Hi-Z | seed/remainder; history keyed by instance slot/generation |
| Main GPU Scene task/mesh | meshlet sphere, cone, Hi-Z | seed/remainder/Main; slot/generation/cluster history |
| Compact indexed meshlets | meshlet sphere/cone candidate rejection | command Hi-Z gate, no meshlet temporal seed/history; normally unreachable |
| Legacy gfx filter | draw/cluster filters | separate legacy history and scheduling; do not conflate with GPU Scene indexed |
| GPU Scene directional cascades | independent light-view instance cull; whole-submesh indexed | optional previous Main HZB swept caster test, NOT light-space temporal meshlet visibility |

References: gpu_scene_raster_seed.cs.hlsl, gpu_scene_raster_history.cs.hlsl,
gpu_scene_raster_hiz_cull.cs.hlsl, gpu_scene_meshlet.task.hlsl,
gpu_scene_meshlet_candidate_scatter.cs.hlsl and
WorldRendererGpuSceneCascades.inl. Existing indexed Hi-Z must be preserved.
The indexed temporal command cap was still four bins despite eight-bin
publication: this PR aligns shader and host limits.

## Implemented experiments in this PR

- TOURMALINE_SHADOW_TEXEL_LOD=1: use an orthographic XY projection
  texel/world upper bound computed once per cascade on CPU. Existing
  shadow LOD budget becomes texels in this mode. Conservative affine
  instance scale bound. Main and default shadow policy unchanged.
  Invalid or unsupported projections fall back to perspective metric.
  This metric does not bound receiver-space depth error or guarantee
  silhouette parity; do not enable by default without captures.
- The default shared shadow selection retries each cascade from the
  complete leaf set on capacity overflow. Set
  `TOURMALINE_SHADOW_CPU_CASCADE_LEAVES=1` to force individual selection
  for valid shared queries too, or `=0` to retain the old shared-only policy.
  Invalid inputs and any unsuccessful cascade keep the direct fallback.
  The `GpuSceneShadow` log reports the shared status, retry mode, ready
  mask and per-cascade overflow mask. The fused path is separate.
- Eight-bin indexed temporal capacity regression check and device-free
  orthographic scale test. Build and GPU validation remain outstanding.

## Staged implementation backlog (not landed by this PR)

### P0: measure and stabilize

Capture fixed and moving camera runs, per-cascade submitted triangles,
VS/mesh invocations, primitive setup, masked fragment invocations,
actual/reserved indirect commands, cull dispatches, GPU timestamps and
CPU frame/worker time. Use identical cooked assets, camera, resolution,
driver, clock policy and pass pins. Verify ownership and active route.
Compare GPU and CPU coarse selection; a cheap record timer is not a
measurement of spare CPU capacity. Run 5 repeated 130-frame samples.
Use existing perf_harness and snapshot verification. Report local-shadow
cost separately; compare box-off/on images and per-cascade depth.

### P1: indexed meshlet temporal parity

Admit a separately selectable indexed meshlet backend independently of
task/mesh registration; currently disabling task/mesh also disables
cooked meshlet registration. Reuse shared cluster ranges and validate
whole-submesh ownership before publication, not per-candidate malformed
fallbacks that duplicate geometry. Remove the old 1024-meshlet limit via
bounded range expansion or chunks. Build dense per-class commands and
GPU counts. Preserve original work identity plus explicit cluster ID
sidecar; never key history by indirect index. Use
(instance slot, generation, cluster ID, geometry revision) as key.
For first frame/invalid history, fail open. Seed current transforms/LOD
from prior visible keys; build current seed-only reversed-Z MIN HZB;
cull remainder at cluster sphere granularity; commit current survivors;
consume same survivors for depth/Main/motion. Invalidate on topology,
residency remap, camera cut, resize and incompatible view change.
Retain native-only indexed fallback with whole-instance temporal keys.
Ensure capacity overflow cannot silently truncate; choose complete
fallback using bounded preflight or GPU-side ownership selection.
Test masked coverage, skinned bounds, mirrors, 32/64-wave GPUs,
first frame and disocclusion. No synchronous readback for draw counts.

### P2: shadow meshlet visibility

Implement separate depth-only indexed-meshlet or task/mesh caster consumer,
sharing common scene identities and cluster bounds, not Main visibility.
Light-space sphere/AABB tests first. Orthographic cone test uses light
direction and actual shadow PSO front/back cull convention; disable until
validated, especially nonuniform scale, negative determinant and two-sided
materials. Opaque position-only fetch; masked UV/material coverage.
Keep shadow proxy selection per cascade with dedicated silhouette geometry
and conservative depth error. Boxes can over-shadow: compare receiver
silhouette and leakage, not just triangle totals.
For temporal shadow visibility, build per-cascade seed-only light-space
pyramids with correct standard-Z conservative MAX reduction (far=1),
or an explicitly converted reversed-Z MIN pyramid. Key history by view,
instance generation, cluster and projection/geometry revision. Reproject
or invalidate on changed light/view; never use Main HZB as a substitute.
Receiver-volume rejection must preserve off-camera casters. Existing
optional previous Main HZB uses a stale pyramid and must not be regarded
as generally conservative under camera motion/disocclusion; keep opt-in,
test and gate or replace with matching current receiver information.
Do not enable until depth/receiver parity and synchronization pass.

### P3: lower command overhead and CPU/GPU sharing

Use existing persistent reference hierarchy and instancing planner.
CPU SIMD BVH/leaf traversal with multi-view masks, dirty static caster
classification, per-cascade proxy choice and worker-local job output.
Publish only compact flight-safe jobs, never geometry or GPU readback.
GPU performs fine culling/Hi-Z and dense command generation.
Group identical geometry/LOD/coverage/pass state with instance remap
stream; firstInstance indexes compact references, not persistent slots.
Validate generation and ownership at shader fetch.
For shadows merge ProjectLit family classes only when coverage is equal;
retain exact existing face state. Count/scan/scatter compact PSO bins
and DrawIndexedIndirectCount; no fixed-stride zero-command processing.
For task/mesh build per-class group lists rather than re-running all
groups in each class. Benchmark prefix vs wave append independently.
Use measured candidate threshold to choose CPU or GPU coarse path;
avoid duplicate full per-cascade chains when fused production owns them.

### P4: avoid redraws

Cache static shadow pages or stabilized cascade tiles; keep projection
and cached depth paired. Camera/light movement, caster move/delete,
streaming/LOD changes, alpha animation and page ownership invalidate
affected regions. Split static and dynamic casters, combine compatible
depth before filtering. Rate-limit far updates only if cached projection
still covers current receivers; no partial stale tiles. Measure average
and worst frame time. Never use arbitrary every-N-frame skipping with
new projection matrices.

### P5: motion and hierarchy

Complete docs/hybrid_motion_vectors.md: reconstruct static camera motion
from authoritative depth, dynamic/deformed/unknown geometry overrides,
preserve jitter and previous transform/LOD semantics. Do not duplicate
the existing prototype hierarchy. Finish HLOD proxy cooking, residency
and transactional traversal from docs/gpu_scene_hlod.md before adopting
per-region LOD. Fix demand selection to distinguish coarsest desired
quality from finest available fallback only after streaming policy tests.
Consider LOD hysteresis and tighter bounds; triangle shader backface
experiment stays off until winding parity is demonstrated.

## Merge gates

Build Benchmark and shaders with repository CMake; run GPU scene
validation, candidate, LOD, task mesh, instancing, hierarchy, raster
and text integrity tests; run python -m unittest discover -s tests
-p "test_gpu_scene_temporal_bins.py" -v. Validate Vulkan barriers,
capacity, topology/residency and raster ownership. Capture direct/indexed/
task parity, masked/two-sided, mirrors, camera cuts, dynamic and static
casters, all cascades and local shadow fallback. Report actual measured
quality and performance before enabling experimental paths. No claimed
GPU speedup or completed temporal meshlet implementation in this PR.
