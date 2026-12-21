# Hybrid depth-reconstructed motion vectors

The renderer reconstructs camera motion from depth automatically when
the task/mesh prepass covers the static scene and history is valid. Camera
movement alone is safe. Changes to instance data, global transforms or
topology, skinning and incomplete depth coverage keep geometry replay enabled.
An indexed draw outside the meshlet set must also have a successful prepass.
A successful temporal seed alone cannot establish full coverage.
For a complete task view, the initial frame and camera cuts use a zero
motion clear. Set `TOURMALINE_MOTION_DEPTH_STATIC=0` for the geometry
reference or `=1` to request the existing shortcut for a known static scene.
The camera snapshot advances every frame. Unchanged instance transforms
are reused until the instance table revision changes.

Terrain views use the same fullscreen camera pass by default when the
ground has primed the depth prepass. The pass reads the 1x depth of the
ground, opaque procedural placements and scene meshes. Static views with
complete task and indexed depth can reuse that camera pass alone. Terrain
keeps the absolute world-space camera matrices, including frame jitter.
When placements or moving objects need geometry replay, it loads the
camera result and overwrites visible mesh pixels with object motion.
Vegetation wind moves vertices without changing the instance revision.
A world with wind-enabled plant material therefore keeps geometry motion
even when the static shortcut is requested. The current and previous GPU
Scene view origins carry the matching wind times in their high W lanes.
A smaller replay limited to dynamic overrides remains a proposal.

## Goal

Keep motion vectors enabled while eliminating the redundant static geometry traversal in MotionVectors. On bistro_grid32, static camera velocity should scale with render pixels, not work rows or meshlets. Keep the current direct/indexed/task-mesh motion implementations as the reference and conservative fallback. Preserve fixed 8/12/16 GiB hardware profiles and hard capacities; do not allocate an unbounded dynamic work list or introduce a CPU per-instance scan.

## Existing contracts

- engine/include/Engine/Rendergraph/motionvector.h: RG16F, render extent, one-sample prepass depth, reversed-Z GreaterEqual, depth preserved for later passes.
- engine/shaders/motionvector.frag.hlsl and gpu_scene_motion.frag.hlsl: prevUV - currUV, y-down, jitter included; magnitude guard.
- engine/shaders/gpu_scene_task_mesh.hlsli and double_float.hlsli: relative view projection and split origin. Do not reconstruct absolute float world positions.
- WorldRenderer.h: previous camera and GPUScene view state; camera cut / first-frame validity; generation-validated previous transforms.
- dlss.h, smaa.h, motionblur.h and SSR/SSGI temporal shaders: preserve raw UV delta and jitter; no consumer ABI changes.

## P0 — fullscreen camera velocity, opt-in static proof

The new motion_camera.frag.hlsl is a fullscreen raster seed, not a geometry replay. Raster is intentionally chosen over compute for this first variant: MotionVectorTarget already supports ColorAttachment + Sampled, and fullscreen rendering avoids adding a storage-image format requirement or a second velocity image. Exact depth texel Load, no filtering. Use the depth image from the same frame and coverage authority as the reference motion pass. For dynamic/unknown surfaces its output is only provisional.

Define C = current jittered relative VP, P = previous jittered relative VP, O = current origin, Q = previous origin. From current pixel UV and reversed-Z depth d:

    currentClip = (2 * uv - 1, d, 1)
    clipToPrevClip = P * translate(O - Q) * inverse(C)
    previousClip = clipToPrevClip * currentClip
    motion = 0.5 * previousClip.xy / previousClip.w + 0.5 - uv

Use the exact relative projection/origin used to rasterize the depth, reconstruct the origin difference in double or via the high/low splits before rounding, compose the matrix in double, cast final matrix to float. Matrix upload convention must match mul(matrix, vector), not transposed. Host push ABI: mat4 at byte 0; uint depthTextureIndex, width, height, historyValid at bytes 64, 68, 72, 76. Verify DXC reflection and layout. Use existing fullscreen VS, shader loading/hot-reload/retirement conventions; ensure the shader is compiled and packaged. Never read depth and bind it as a writable attachment in the same pass. Seed declares sampled depth and RG16F color write in the render graph.

The current gate requires a previous GPU scene view, stable topology, no camera
cut, no reconciled instance changes and no active skin deformation buffer.
Hierarchical instances also need a previous frame using the hierarchy.
Missing shaders or a missing depth binding leave geometry replay active.
These checks do not prove that every custom depth producer is stationary.
Keep the switch off for unverified animation and procedural paths.

The indexed geometry reference stores previous transforms only for persistent
slots. A hierarchy expansion appends transient rows in visibility order.
Reusing a previous slot for those rows can point at a different placement.
For an unchanged hierarchy with a stable persistent prefix, the vertex shader
reprojects the current world transform relative to the previous eye. Camera
cuts and topology changes invalidate this history. A persistent row still
requires a matching generation and a slot within the previous buffer.

## P1 — dynamic overrides

Seed all eligible opaque depth pixels with camera motion; load/store the same motion target in a subsequent dynamic-only raster pass, with the existing one-sample depth read-only and coverage rules. Declare sampled-depth-to-depth-attachment and color write/load dependencies; depth must remain stored. No extra target. True alpha blending and geometry not represented in the authoritative depth require explicit existing motion coverage semantics or conservative full-path fallback; do not infer them from depth. Masked or dithered receivers can use depth only if their visible coverage matches the existing contract. Check coplanar and near-occluded geometry; do not allow an override from an unrelated surface to corrupt the frontmost velocity.

Dynamic includes rigid transforms changed since the immediately preceding rendered snapshot (including motion from a parent), skinning, morph/wind/displacement, generation mismatch/new objects, LOD/geometry changes and unknown eligibility. Preserve previous deformation where supported; verify existing skinned previous-position behavior before claiming parity. Newly visible existing static surfaces can still have a valid camera delta; downstream history consumers handle occlusion/disocclusion. New or recycled instances follow existing zero-history behavior. Static means unchanged across these two snapshots, not an asset tag.

Publish a bounded persistent GPU dynamic-instance/work stream from dirty transforms and deformation/geometry state; do not CPU-enumerate every static meshlet. On task/mesh, reuse the current-frame temporal survivor set (phase 3 when active), intersect with eligible dynamic work, and dispatch only necessary work. A filter applied after dispatching every static meshlet does not achieve the goal. Keep indexed/direct/filtered ownership explicit and cover non-GPUScene geometry without double writes. No silent overflow: use the existing full-motion reference path if CPU-known admission fails, or a GPU-resident bounded conservative fallback when overflow is discovered on GPU. Never depend on a synchronous readback to decide ownership. Keep fixed limits and report high-water marks. Skip dynamic pass entirely when no override work is required and that fact is known safely.

## Acceptance and benchmarks

- Compare current RG16F target against the now-correct geometry reference: static camera, camera translation (--bench_move 2), yaw (--bench_turn), jitter on/off, near/far depth, large-world origin changes (>1e9), camera cut, first frame, resize, empty/sky.
- Mixed moving rigid, stopped rigid (including parent movement), animated skin/morph/wind, new/recycled slots, streamed assets, LOD transitions, masked/two-sided/dithered and true transparency. Test direct, indexed and task/mesh; verify active path and no missing coverage, including fallback.
- Compare motion over reference-covered valid pixels, not nonzero motion alone. Report coverage IoU, max/P95/P99 UV and pixel errors; proposed initial target >=99.99% coverage overlap on static Bistro with UV max error no worse than the existing 0.0017 reference comparison, inspect silhouettes/outliers and tighten after measurements. For zero expected velocities use absolute error. Verify SMAA/DLSS/SSR/SSGI/motion blur histories; no ghosting or jitter sign drift.
- Release warm runs, identical camera path and resolution, motion on throughout. Measure bistro 1x1, 8x8, 16x16, 32x32 on the chosen hardware profile. Compare legacy vs depth seed vs hybrid; report frame CPU active/waits, execute, GPU motion/seed/override timestamps, dynamic count, work rows and peak allocated bytes. Include resolution sweep and mixed animation scene. No implied FPS target or performance claim until measured.
- Vulkan validation, shader reflection, multiple flights, resource/descriptor lifetime, no extra full-resolution allocation, bounded scratch overflow test.
- Default remains legacy until reference parity, build/validation and performance gates pass.

## Static hierarchy verification

On 17 December 2026 the Release build compiled the camera shader and
the indexed geometry reference. SPIR-V validation and push offsets matched
the C++ layout. On the mixed Sponza hierarchy, two 1920 x 1080 captures
with AA off used 26 measured frames at 12 m/s and 3 degrees/s.
Both passes produced the same set of pixels above 0.1 pixel of motion
at the end of each run. Across all pixels the maximum Euclidean difference
was below 0.011 pixel wide and 0.073 pixel close. These checks cover
two poses. They leave jitter, disocclusion, large coordinates, mixed
animation and downstream temporal history acceptance open.

The end-of-frame depth dump had fewer populated pixels than the motion
pass in these captures. Use the complete RG16F images for comparisons
and collect a pass-local depth mask before claiming depth coverage parity.

## Additional baseline supplied by the maintainer

Same camera pin, --bench 30 --no-dlss: lit CPU/GPU 282/336 ms; unlit 350/342 ms; main draw GPU 128/75 ms; task/mesh triangle counter 536M in both. The main draw difference does not translate to total GPU savings in this run. Treat these as separate measured counters, not proof of causal attribution or an additive timing budget. Geometry workload and 93 ms execute merit profiling before the dynamic-light stress track. Record motion-pass GPU timings and task/mesh output independently to quantify the opportunity; the triangle counter is not necessarily post-raster visible triangles.
