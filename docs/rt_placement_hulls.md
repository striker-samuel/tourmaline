# Placement hulls for the ray tracing world

## The question this experiment answers

Can a ray see a forest as a few connected masses, keep its clearings and
still reach the short vegetation or stone below? At world-map scale the
interesting features are the outline of each stand, the break in elevation
at a clearing and the colour of the canopy. The visual reference is a
low-detail overworld seen at a grazing angle. Its raised forest islands
motivate the 8 m setting. The raster trees, terrain and camera projection
stay unchanged.

Tourmaline already shares BLAS for repeated geometry. Replacing a thousand
copies of one tree with a thousand boxes can still cost a thousand TLAS
entries. This experiment batches boxes by layer and material. A continuous
patch of equal cells can become one closed prism. There is a tradeoff here.
A unique baked mesh consumes new static heap space, and one material range
can cover a very wide area. Compare traversal, build time and memory as
well as the number of submitted triangles.

## Inspect a frame

1. Build the App and shader library together. Load an authored PointInstancer
   cloud or a terrain with published canopy tiles on a ray-query device.
   Enable the contact pass. The procedural source additionally needs the
   procedural placement pass.
2. In Lighting, enable **RT world (camera rays)** with hulls off. This is
   the reference TLAS. **RT hit view** defaults to **RT base color**.
   Choose **Hull layers + edges** for geometry checks. Black is expected
   wherever this ray world lacks geometry, including raster-only terrain.
3. Enable **RT placement hulls (experimental)**. Check stamps, split tile
   count, triangles and surviving cells. Choose **8 m**, then **2 m** from
   the same camera. Compare the outline, holes and underside. The overlay
   is a full-screen primary-ray result with dark triangle edges. Grey
   indicates existing casters, orange the lower range, green the upper
   range. Black means a miss. Select full hardware ray resolution for
   small triangles. Colour bands assume the backend accepts all preceding
   candidates in order. A rejected candidate can shift the colour boundary.
4. Sweep **Upper crown openings** from 0 to 100. At 100 every eligible
   upper crown cell disappears. An orange surface should become visible
   through the opening where a lower stamp exists. Without one the same
   ray continues to an ordinary caster or the sky. A vertical test ray
   and an oblique sun ray can differ because closed side walls still block.
5. Turn off camera inspection to return to Lit. Enable hardware sun
   shadows or live DDGI to assess lighting. CSM/EVSM can still darken
   openings in the combined result. Inspect the raw ray view first.
   Both features default off and the hull checkbox alone requests no rays.

### What the ray actually samples

| RT hit view | Displayed result |
| --- | --- |
| RT base color (default) | RayHitMaterial from the committed instance, with the same base factor and resident texture mip as DDGI. |
| Probe lighting | TraceProbePath from the camera, with current bounce count, indirect and sun scales, shadow rays, geometry normals, emission and sky misses. |
| Diffuse reflectance | Resolved base times (1 − resolved metallic), before lighting. |
| Metallic | Resolved metallic factor including the selected texture channel. |
| Roughness factor | Stored scalar only. The diffuse estimator has no roughness texture lookup or specular lobe. |
| Emissive radiance | Resolved base times the non-negative scalar emission. |
| Hull layers + edges | Surface class and triangle edges, independent of material. |

For a diagnostic check, put an emissive surface, a metallic object and a
textured crown in one view. Verify a material edit changes base colour
without moving the silhouette. Fully metallic surfaces should be black in
diffuse reflectance. Verify missing texture slots retain material factors.
Compare a probe-lighting sky miss with a black base-colour miss. Disable
the camera mode and verify sun visibility returns. Repeat after streaming
a texture and after reloading shaders.

Material modes show the compact RT representation. A shared atlas can
resolve to the same coarse colour across a whole patch. The probe lighting
view uses one stable sample per pixel, the camera far distance and the
probe estimator's own near-ray bias and backface rejection. It can be
noisy, and is not the final temporally accumulated probe field. Lighting
and emission use a per-channel x/(1+x) display curve. Other channels clamp
to [0,1]. Black is a miss except for the lit sky.

The diagnostic reuses the R32F visibility target. Hardware rays add a
40-byte suffix to the 56-byte push prefix for material, vertex and index
addresses and probe settings. Screen-space contact shadows retain their
56-byte push. Missing required addresses force the layer view. The camera
dispatch encodes square-root RGB as an exact 24-bit integer in R32F.
Tonemap mode 7 point-samples before unpacking. Main never receives the
packed value as sun visibility. This dispatch replaces hardware sun
visibility during inspection. It runs over background pixels too.

## From placements to triangles

| Stage | Contract | Main source of error |
| --- | --- | --- |
| Procedural input | QueryCanopy reconstructs accepted roots from each published tile's harvested CPU data. Use its species, scale and vertical prototype range. Remove the cull padding from the average horizontal diameter. | The snapshot can lag publication by one frame. Wind, seasons and later GPU constraint kills are absent. |
| Authored input | Resolve tile-local palette IDs, rotate scaled bounds and project the world AABB. Use the first draw material matching the mesh URI. | AABB ellipses exaggerate slender rotated objects. Unresolved materials use neutral solid shading. MASK is a foliage heuristic. |
| Footprint | Add a stamp to each intersected 32 m tile. Test ellipse versus cell area on a world-aligned XZ grid. | Conservative occupancy expands edges by up to a cell. Very narrow streams can close. |
| Layer fit | Four iterations of two-means seeded at minimum and maximum object height. Require a gap of at least 2 m and 30% of the taller mean. | A lone outlier can split a tile. Neighbouring tiles can classify a boundary tree differently. |
| Height and material | Highest top wins within each layer. Keep the top 45% of a crown and the full height of a solid. Quantize vertical bounds outward in quarter-cell increments. | Overhangs, trunks, multiple strata within one band and true foliage density are lost. |
| Openings | Compare a deterministic grid hash modulo 100 with the slider. Remove an entire upper crown cell before clipping lower overlap. | The slider is an expected area fraction. Individual tiles need not match it. LOD changes resample openings. |
| Mesh | Merge matching cells into rectangles, emit eight vertices and twelve outward-facing triangles each. Close the underside. | Adjacent prisms can retain internal walls. A probe inside a solid can report a backface. |
| Publication | Group indices by layer and material, upload once through UploadStaticGeometry and append identity transforms to the existing shared ray scene. | Synchronous upload and BLAS rebuild can hitch. The first experiment rebuilds the whole field on a dirty tile. |

The fit uses object height above its own base. Two identical trees on
different terraces should remain in the same class. A weak fit uses crown
versus solid directly. A strong fit puts shorter trees in the lower class
and taller solids in the upper class. Solids never receive random holes.
An opening is a geometric decision shared by all rays. There is no noisy
per-bounce coin flip, extra any-hit shader or opacity micromap requirement
for the hulls.

The top-down bake is an **indexed material map**. A texel stores a material
identity together with the height interval. Equal texels merge, and their
material identity becomes a BLAS range. Existing hit records carry base
colour, emissive intensity, metallic and roughness factors and the resident
base and metal texture slots. Live probe shading samples the existing
coarse mips. This avoids a new descriptor and keeps a rock from averaging
with adjacent leaves. It cannot reproduce spatial variation inside a
single atlas, species tint, normal maps or UV-dependent alpha. A true
orthographic mesh capture with a filtered PBR atlas is a follow-up when
those differences dominate. Compare its colour error and residency cost
against this palette before adding another texture stream.

## Lifetime and failure modes

- Auto uses 2 m below three tiles, 4 m below eight and 8 m beyond, measured
  between tile indices. A fixed pin ignores camera motion. Tile crossings
  can cause abrupt changes. No hysteresis or streaming queue is implied.
- Rebuild on a different world, topology, geometry, material topology,
  published canopy membership or generation, LOD bucket or opening policy.
  Repack ordinary material and texture changes without reallocating hulls.
  A moving rigid actor can still take the existing refit path.
- Cooked bounds cover the world cloud, independently of raster visibility.
  Procedural coverage extends only to published terrain tiles. Existing
  normal mesh casters, hierarchy expansion and impostors keep their own
  policies. This adds coverage for placement sources. It does not replace
  arbitrary rigid geometry, spline scatter, particles or terrain.
- Offline bakes bypass the experiment to avoid writing camera-dependent
  data. Reject invalid or oversized stamps (horizontal radius over 32 m).
  Stop at 1,048,576 tile entries or vertices. Overflow or failed heap carve
  publishes no hull subset. Change a pin to retry. Backend AS failure
  follows the existing clear-and-fallback path. Retire old ranges through
  the renderer's deferred frees and release on detach after device idle.
- One retained CPU working set per renderer, one active allocation plus
  retiring generations. At the vertex ceiling a position and shading
  stream cost 28 MiB plus 18 MiB of indices. Budget for CPU scratch,
  staging and AS storage separately. Do not enable by default before
  profiling a streaming world.

## Validation and release gates

Build RayHullTests and run ctest -R ray_hull_tests --output-on-failure.
The same CPU test can be compiled without Vulkan from the repository root.

    g++ -std=c++20 -Wall -Wextra -Werror -pedantic -Iengine/include tests/ray_hulls_cpu.cpp -o /tmp/ray-hulls
    /tmp/ray-hulls

For the uniform synthetic 64 m square fixture, 1,024 stamps, 25% openings,
the measured CPU outputs are as follows. These are geometry counts only.

| Cell | Upper cells retained | Open | Triangles |
| --- | ---: | ---: | ---: |
| 2 m | 806 | 218 | 2,376 |
| 4 m | 197 | 59 | 732 |
| 8 m | 45 | 19 | 252 |

### Required hardware checks before promotion

- Build App, EngineScene_shaders and RendergraphContractTests. Run the
  contract suite and Vulkan validation. Require zero new descriptor,
  barrier, allocation lifetime or AS validation errors across reload,
  detach, eviction, shader hot reload and all toggles.
- Capture matched views from above, the edge and below a two-storey stand.
  Include a rock, a clearing and a tile boundary in negative coordinates.
  Require no filled interior of a clearing more than one cell from occupied
  footprints. At 100% openings verify an unobstructed vertical ray reaches
  the expected low patch. Confirm an isolated solid survives every setting.
- Compare regular Lit with both controls disabled against the base commit.
  Require identical deterministic pixels on the same device, no hull
  allocation and no extra dispatch. Test missing RT capability, an empty
  scene and an exhausted static heap. Verify switching back restores sun
  visibility and the ordinary Contact Shadows view.
- Hold the camera in a fixed cell for 300 settled frames. Require no hull
  rebuild for jitter, yaw or moving unrelated actors. Cross a boundary,
  evict a tile and return. Confirm no stale silhouettes or accumulating
  live ranges. Check captures with both half and full resolution.
- Benchmark the same exported path five times with the shared pipeline
  cache enabled. Separate first-use and repeat timings. Use 3840x2160
  output and verify 2880x1620 internal at scale 0.75. Record actual scaler,
  CPU bake and upload wait, BLAS/TLAS time, traversal time, peak heap,
  frame p50/p95/p99 and worst tile crossing. Compare hulls off, fixed
  2/4/8 m and Auto. Use a full-geometry reference for quality when
  available. The old path omits these placement casters, so beating its
  cost alone is an invalid optimization target.
- Keep this experimental until an agreed scene budget and visual tolerance
  are met. If crossing spikes dominate, partition the allocation by tile,
  retain an outer LOD ring and promote ready batches on the graphics
  timeline. If geometry dominates, remove shared walls and fit sloped
  caps before reducing coverage further.
