# Dynamic cubemap GI (draft implementation)

Goal: rasterize coarse resident scene geometry into local HDR cubemaps, then
iterate diffuse light transport using the previous published probe solution.
Default Medium: 128 x 128 per face, 16 probes, 6 faces per frame, 32 filter
samples, 64 m capture range. Off by default. No ray-query dependency.

## Implemented foundation

- CPU quality policy, memory estimate, whole-sweep double-buffer scheduling,
  stale-ticket rejection, and scalar reference feedback.
- Accumulation compute shader, cosine-weighted diffuse irradiance and GGX
  filtering compute shader, shared cube direction and Lambertian feedback helper.
- CPU regression target. GPU kernels are not yet dispatched by WorldRenderer.

## Remaining runtime integration (required before enabling)

1. Add the policy to renderer quality settings and UI, plus opt-in runtime
   controls. Reuse WorldPartition capture positions/proxy bounds; keep stable
   probe identity, invalidate on movement, changed residency or scene revision.
2. Extract the coarse static-mesh and terrain traversal from
   WorldRenderer::RecordPlanarCapture into a shared capture path. Use six
   90-degree unjittered reversed-Z views matching FaceUvToDirection, with
   normal winding (planar mirror reverses winding). Cull relative to the probe,
   not the main camera; preserve walls, terrain and large occluders. Select the
   coarsest resident cooked LOD or requested LOD bias. Do not depend on the
   reference-only GPUScene HLOD traversal. Add bounded world-space direct
   light/shadow coverage, sky, emissive and optional masked geometry. Do not
   capture postprocessing, SSR, SSGI, or baked indirect as a recursive source.
3. Allocate HDR RGBA16F sampled/color scratch and depth, persistent read/write
   radiance and diffuse cubes. Use ProbePremix's persistent logical-view and
   storage-binding patterns; register both graphics and compute resource hints.
   For filtering use a separate accumulated base snapshot to avoid reading a
   sampled image while writing its storage view. Generate full roughness mips;
   diffuse irradiance can be a low-resolution cube (e.g. 16 square) sampled
   with the world normal. Store radial depth/moments for visibility weighting.
4. Capture material: outgoing direct + emissive + albedo*(1-metallic)*
   previous local irradiance/PI*bounceDamping. Spatially interpolate only valid
   previous-epoch probes with visibility weighting; never use camera Premix
   as feedback. First iteration has zero previous indirect. Avoid double
   counting direct sky or baked GI in the capture and main view.
5. Budget face raster work using Sweep; clear fresh face depth and HDR.
   Accumulate freshly rendered faces into the inactive epoch. When every
   face of every resident probe is written, filter and publish the complete
   epoch. Complete() must follow successful GPU work; slot reuse requires
   retirement of all readers across frames in flight. Reset does not itself
   clear or synchronize GPU allocations. Freeze the old epoch during the
   entire sweep; never publish a partially updated cube. For responsive
   lighting invalidate or reduce hysteresis after major light changes.
6. Publish filtered specular cube indices through existing probe records
   and ProbePremix; add a dynamic diffuse ambient mode with local
   visibility-aware sampling and baked fallback outside coverage. Do not
   add baked/DDGI diffuse on top of dynamic diffuse. Add hot reload,
   resource retirement, editor debug views and static graph descriptors.

## Validation before enabling

Run DynamicCubemapPolicyTests and compile both shaders through the normal DXC
build. Render the cube orientation test pattern, constant HDR environment
(diffuse E = PI * L), emissive Cornell box (color bleeding and lights-off
decay), moving geometry, probe relocation and wall leakage. Verify Vulkan
validation with frames in flight; benchmark capture geometry and filter
cost separately. Compare existing baked/DDGI modes with feature off.

The medium preset's two full RGBA16F radiance chains cost about 32 MiB for
16 probes, excluding scratch, depth, irradiance, visibility and geometry.
An entire sweep is 16 frames at six faces/frame; actual GPU latency and
convergence depend on scheduling and scene reflectance. These are design
budgets, not measured performance.
