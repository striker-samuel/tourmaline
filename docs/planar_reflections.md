# Planar reflections

Tourmaline supports one opt-in planar receiver with an internal low-cost reflected view or an externally supplied HDR capture. Both use the same pre-tonemap composite after SSR. Default is disabled. No second WorldRenderer, duplicate forward+ lighting, shadow updates, SSR or post chain.

## Terrain water

The [Bistro river](bistro_terrain.md#river-and-water-plane) can borrow
the internal capture when no planar receiver or external capture is set.
This path renders a mirrored view every frame before Main and reads
it in the water shader. Calm water uses half resolution through a 1920-pixel
long edge, then holds the capture at 960 pixels until quarter resolution
would be larger. Rough oceans and heavy rain use quarter resolution.
The larger of rain and ocean motion (60% swell, 40% chop) switches to
quarter at 0.8 and back below 0.6. A selected lake ignores ocean motion.
Reflected terrain uses up to four heightfield shadow steps. The shoreline
contact sample follows the capture texel size.

With GPU stage timing available, the benchmark reports `[perf] planar
capture GPU` in ms per measured frame, including frames without a capture
in the denominator. This covers the capture draws and excludes placement
list preparation and water shading in Main.

The automatic water path skips the post-SSR planar composite. The
uncropped plane uses a 4.5 km capture distance and includes textured GPU
placement through a separate visibility list alongside the light views.
The host receiver API below retains its direct geometry path and priority.

## Internal capture API

```cpp
smvk::PlanarReflectionSettings settings{};
settings.receiverPlane = glm::vec4(0, 1, 0, -waterY);
settings.receiverCenter = glm::vec3(0, waterY, 0);
settings.receiverRadius = 20.0f; // world-space circular bound; 0 = infinite
settings.resolutionDivisor = 2; // quarter of main pixel count; 4 = 1/16
settings.maxDistance = 80.0f;
settings.maxDraws = 512; // surface draw calls, not nodes
// Mesh capture always chooses the coarsest available cooked LOD.
settings.includeMasked = false;
settings.f0 = 0.04f; // water; 1 for mirror
renderer.SetPlanarReflectionSettings(settings);
// renderer.SetPlanarReflectionSettings(std::nullopt); // disable
```

The receiver sphere gates visibility and bounds the compositor. It is not an exact mesh or material mask: coplanar surfaces inside the circle are still receivers. Settings are runtime C++ API; scene serialization and editor controls are not included. A host-provided capture, if installed, takes precedence.

For a reproducible App/headless run without editing host code, set the startup pin:

```sh
TOURMALINE_PLANAR_REFLECTION=0,1,0,0,0,0,0,20,2,80,512,1
```

Values are normal XYZ, plane d, receiver center XYZ, radius, resolution divisor (2 or 4), maximum distance, draw cap and F0. Example: a mirror at y=0. The pin is read once through RunConfig and logged; invalid values are rejected. Unset for the baseline.

## Capture and performance

For a bounded receiver, clip its conservative enclosing square in homogeneous clip space, compute its projected NDC rectangle, and crop both the reflected projection and capture target to that rectangle. Geometry and terrain culling use the cropped frustum; the compositor uses the matching cropped, unbiased VP. This reduces both raster work and submitted geometry when the reflector is small or viewed at grazing angles. Target dimensions round up to 32-pixel buckets and include two capture texels of padding. Infinite receivers retain the full reflected frustum. This is a conservative projected rectangle, not a tight polygon portal or depth-occlusion cull; resizing across buckets can cause allocation churn and must be profiled.

The internal pass creates its own reduced-resolution HDR color and depth targets, appends a custom reflected RenderView before the view slab upload, reverses material culling and applies biased reversed-Z oblique clipping. The unbiased reflected VP is used for receiver sampling (identical projected XY/W). It traverses resident static render items independently of the main view, selects the coarsest available cooked LOD, sphere-culls against the receiver-cropped reflected frustum, rejects distant objects and caps submitted surface draws. It reuses the shared static vertex/index heaps and flight-local material/light/view publications. It does not consume or write main-view indirect commands, temporal culling or Hi-Z.

For large stable lists, the CPU retains static spheres and narrows the next
walk to an ordered list of possible draws. A padded distance and six padded
clip planes cover small changes to the reflected camera. New planes must
stay inside the measured rotation and translation bounds before the list
can be reused. A range or flag-list change rebuilds it. Topology, transform,
mesh bounds, residency and chart changes invalidate the spheres too.
Untracked moving items and rows past the previous cap remain candidates.
Every candidate still takes the exact live distance, frustum, material and
draw-budget tests.

Procedural canopy uses a separate visibility stream for the reflected
view. Its solid draws can use task and mesh shaders when enabled and
eligible. Distant octahedral cards stay indexed. These draws bypass the
static CPU list. Both use the single-output `placement_surface.frag.hlsl.planar.spv`
variant for the mirror's HDR attachment. The camera retains its three
outputs and owns the cascade maps and screen-space light lists. If the
mirror shader is missing, the renderer logs the failure once, skips
reflected placement and retries on shader reload. See
[GPU placement](gpu_placement.md#task-and-mesh-shaders-for-procedural-trees).

In the Highlands lake test (eye 8262.05, 390, -2034.04 facing
-0.009, -0.05, -1), both routes produced 82 draws and 75,528 reflected
instances at retired frame 60. The task path scheduled 24,855 of 47,498
meshlets. Vulkan synchronization validation on the RTX 5070 Ti found no
hazards or unused shader outputs on either route. With the shared pipeline
cache, 3840 × 2160 output, 2880 × 1620 internal and linear scaling, the
largest RGB difference against the original three-output mirror shader
was 2/255 at each of frames 32, 191 and 344.

Five paired runs used the same task/mesh path, 356 moving frames each,
single-pass canopy coverage, AA off, live DDGI, RT sun, SSR and fog.
With per-pass timing enabled the first run's frame p95 changed from
16.24 to 15.81 ms. Over the four repeats, median frame p95 went from
16.11 to 15.87 ms and median GPU p95 from 12.89 to 12.77 ms. Median
`PlanarCanopy` fell from 0.870 to 0.747 ms over the last 300 retired
frames per repeat. These figures apply to the tree-lined shore. An empty
reflected draw list does not have this fragment cost.

The dedicated capture shader uses base color and emissive textures, directional sun and constant material ambient. Layered materials choose their dominant layer. Opaque static geometry is the default; masked geometry is optional. Terrain is captured using the L3 far grid (L2 fallback), with the same cropped frustum and distance limit, cheap sun/sky shading, holes preserved, reversed culling and no heightfield raymarch/shadows. Terrain blocks count against the shared draw cap before mesh draws. Transparent, skinned, particles, GPU-only instances without direct render items and nonresident geometry are not captured. Uncovered pixels retain the existing SSR/IBL/main HDR result using coverage alpha. No independent sky draw is needed for that fallback. The fullscreen composite is still full resolution and the CPU traversal is O(resident items), even after the draw cap. The cap uses traversal order, not a nearest-object priority queue. The simplified radiance will differ from full PBR. No temporal reuse is implemented; a visible receiver updates each frame.

| Main geometry route | Internal capture of static mesh items |
| --- | --- |
| CPU indirect / direct | Separate direct reflected draw traversal |
| GPU scene indexed | Same direct traversal; does not read main GPU commands |
| GPU scene task/mesh | Same direct traversal; does not read main meshlet visibility |
| Compute-filtered | Same direct traversal; does not read main-view Hi-Z |
 
This deliberately shares one capture path across main backends rather than requiring four new culling implementations. Parity depends on every relevant resident mesh being directly drawable; validate streaming and GPU ownership with the matrix below. The capture does not change the main backend selection.

### Editable scene bounds

The main editor viewport passes its source revision to
`WorldRenderer::SetPlanarSourceRevision` because source objects can be
edited even when they have no static flag. A drag invalidates the
spheres through the world's transform revision before mouse release.
Source binding edits also invalidate them. A host that writes matrices
outside the transform journal should leave this option at its default
of `std::nullopt`. The runtime then caches only static rows.

In the 405,535-node Highlands source scene on 29 December 2026,
the reflected camera visited 202,766 uncached items every frame.
With tracked source bounds, it visited 107,868 candidates and needed
five mesh lookups instead of 1,101. A diagnostic trace showed a median
of 0.28 ms for preparing and walking the list, down from 2.94 ms.
Both recordings issued 21 draws. Moving a mesh by 1.125 m and undoing
the change each discarded the cached list on the next capture.

A separate six-launch comparison used the [same forest editor setup](gpu_placement.md#reimporting-trees-for-the-live-editor)
with the rebuilt trees and both task/mesh paths. The first 299-frame
Lit samples gave p50 / p95 of 13.04 / 14.33 ms before and
10.15 / 11.07 ms after. The medians of the next two runs were
12.90 / 13.92 ms before and 10.18 / 11.11 ms after. GPU p95 stayed
near 7.9 ms. These are elapsed editor frame times including immediate
presentation. The 8 ms target for the entire frame remains open.

### Skipping masked objects before the spatial test

The default solid-only capture excludes `IteratorFlagBit_Masked` from
`World::ItemIndicesFor`. The draw-list cache keys on both required
and excluded flags. Otherwise the mirror walks every masked object
every frame because those objects never populate its sphere cache.
Changing `includeMasked` selects the matching ordered list. A flag
rebuild invalidates both lists, including same-size replacements.

A separate Highlands editor test toggled masked geometry at frames
90 and 150. The forest camera visited 15,092 candidates instead of
107,868 with the option off. The median time for list lookup, bounds
preparation and traversal at frames 45, 60 and 75 fell from 272 to
108 microseconds. The 21 draws stayed in the same order. At a second
position near the lake, the solid-only pass visited 5,846 instead of
98,622 candidates. Both versions recorded 411 draws, then reached
the 512-draw cap with masks enabled, then returned to 411. Ordered
draw digests matched at every 15-frame sample from 45 through 210.
The first switch can rebuild the shortlist and populate new bounds.

On a separate 4K benchmark with solid tree task/mesh, vertex-shaded
grass, 2880 × 1620 internal and linear scaling, each version ran five
times per route with the shared cache and no pass tracing. The flight
loop p95 changed from 16.51 to 16.23 ms on the first launch and from
16.60 to 16.35 ms on the median of four repeats. The walking loop
p95 changed from 18.99 to 18.41 ms on the first launch and 18.77 to
18.74 ms on repeat. Walking p99 rose from 19.40 to 19.67 ms on repeat.
The reflection recording cost fell by about 0.16 ms on both routes.
The GPU still took 15.74 ms at p95 on foot.

In the 1147 × 860 editor viewport with terrain scatter on task/mesh,
the first Lit loop p95 was 9.59 ms before and 9.82 ms after. Median
p95 across two repeat launches fell from 9.71 to 9.46 ms. GPU p95 on
repeat was 7.22 and 7.20 ms. Both builds used the shared cache and the
same preview settings.

## External capture API

The host may still call `MakePlanarReflectionCamera(mainView, mainProjection, mainEye, receiverPlane, reflected)` and render into a sampled RGBA16F HDR image. Use `MakePlanarObliqueProjection(reflected.view, mainProjection, keepPlane, clippedProjection)` if appropriate. Orient keepPlane toward the retained scene (reflected eye on negative side). The oblique projection preserves XY/W but changes far clipping. Reverse winding, exclude the receiver and use independent view resources.

Fill `smvk::PlanarReflectionCapture` with physicalView (or logicalView in the renderer graph), bindlessIndex, matching viewProjection, receiverPlane, thickness, strength and f0. Optional receiverCenter/radius bounds the composite; coverageAlpha defaults false for compatibility. When true, the capture must contain premultiplied HDR RGB and coverage alpha. External image and descriptor lifetime remain the host's responsibility through all in-flight frames. SetPlanarReflectionCapture(std::nullopt) removes the external override.

## Integrator validation / merge criteria

The following are acceptance targets, not measured results. Run on the actual supported Vulkan device and record configuration, GPU, resolution, scene, backend and before/after commit.

1. **Build and ABI:** build App and PlanarReflectionTests, compile all shaders including planar_capture, planar_terrain and planar_reflection; run ctest --test-dir <build> -R planar_reflection_tests --output-on-failure. Validate SPIR-V push offsets (composite 144 bytes; direct capture scene ABI 256 bytes), shader locations and descriptor access. No warnings/errors from Vulkan validation, including synchronization and lifetime.
2. **Backend matrix:** force each supported runtime route (CPU/direct, GPU scene indexed, GPU scene task/mesh, compute filter). Record actual selected route, not requested route. Unsupported routes are marked N/A with reason. A shared resident static-mesh fixture must appear in the reflection under every supported route, including GPU-owned meshes, with no duplicate draw or main-view visibility dependency.
3. **Visual correctness:** horizontal, vertical and tilted translated receivers; off-main-screen objects visible in mirror; behind-plane geometry excluded; correct mirrored winding for one-/two-sided materials and negative model scale; no receiver recursion or neighboring coplanar object outside radius; correct depth occlusion and reversed-Z; textured and emissive objects; optional alpha-tested foliage. Background uses the original HDR result without black halos. Inspect against a high-resolution reference capture and with SSR on/off.
4. **Feature interactions:** test AA off/SMAA/DLSS where supported, MSAA on/off, motion blur, DOF, HDR exposure, debug views, resize and odd dimensions, shader reload, camera crossing plane, invalid plane, exhausted RenderView slots, settings off/on, external override and removal. With no configured capture, no new pass or resource allocation and unchanged baseline output. With finite receiver fully outside view, no capture/composite pass. Verify no stale image or mismatched VP on toggles.
5. **Resources and ownership:** capture targets are within configured maximum dimensions and shrink with projected receiver coverage, single sample and valid distinct views; no main depth/visibility overwrite or capture feedback. Run frames in flight, resize and hot reload repeatedly with synchronization validation. Check geometry residency and draw surfaces with each route; report any GPU-only geometry missing from the direct fallback.
6. **Performance:** use GPU timestamps or RenderDoc/Nsight for capture and composite separately, and CPU record timing. Test 1920x1080 with 2x and 4x divisors, baseline/feature off, visible and offscreen receiver, 100/512/2000 candidate surfaces. Target <=1 ms total GPU overhead and <=0.5 ms CPU record overhead for the representative 1080p half-resolution fixture on the team's target desktop GPU (proposed budget, not a guarantee). Report median and p95 over at least 300 warmed frames. Draws never exceed maxDraws; disabled/offscreen must emit zero capture work. If budgets fail, reduce distance, LOD, resolution or draw cap; do not claim speedup solely from pixel count.
7. **Receiver crop and terrain:** compare cropped and uncropped reference images for tiny, edge-on, partially offscreen, near-plane crossing and tilted receivers. Verify no missing reflected geometry at crop edges, targets shrink with angle, and candidate draw counts fall. Inspect lowest mesh LOD for every draw, terrain L3 (L2 fallback), holes/coastlines, reversed winding and shared draw cap. Check resize churn and main terrain LOD/shadow behavior remains unchanged.
8. **Merge gate:** attach actual timings, visual captures, backend matrix and validation logs. Fix failures or explicitly agree to scope exclusions before merge.

Build, GPU execution and timing have not been performed by the PR author in this environment; the integrator owns execution and acceptance.
