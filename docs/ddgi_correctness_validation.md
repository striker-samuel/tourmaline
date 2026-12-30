# DDGI correctness validation

This patch is independently written against Tourmaline's existing shader and render-graph contracts. No NVIDIA RTXGI SDK source, binaries, or dependencies are incorporated. The SDK's public repository is a conceptual reference only; its license is not an MIT license.

## History contract

Each irradiance record has 64 directional float4 values and one float4 storing the ray-origin offset for that history slot. History carries over when the lattice coordinate and offset match. New or moved probes trace immediately. A reset suppresses previous-history feedback. Both tracing and six-axis relocation use TLAS queries.

## Scrolling and fallback

The probe lattice stays fixed in world space. Each axis scrolls to the
nearest grid center, within half a cell of the camera. The blend follows
the camera continuously. It leaves half a cell plus the quarter-cell
normal bias at the grid faces so a plane enters or leaves at zero weight.
This reduces the usable extent at the faces. The probe count and spacing
stay unchanged. A frozen grid clamps the blend center to the same bounds.

Without a baked manifest the live cascades still work on ray-query devices.
The outer blend falls back to the existing ambient lighting where there
is no baked coverage. To isolate a seam, compare fixed-exposure views a
millimeter either side of a cell boundary with the same seed and warmup.
Use `ddgi_cascades` to check coverage before shadow lift. Green, blue
and red show the fine, coarse and baked DDGI weights. Magenta shows the
remaining ambient contribution (sky in live DDGI mode). At full strength,
set `TOURMALINE_DDGI_FINE_ONLY=0` for the two-grid test, then walk
beyond the coarse grid without pages and check for a continuous
blue-to-magenta fade. At zero strength the view should be magenta.

## Live probe filtering

The blend pass also publishes a full-precision RGBA32F texture for each
live cascade on devices with filtered storage image support. Each probe
occupies a 28 by 18 tile. The distance moments and irradiance have separate
one-texel borders. Each edge mirrors the opposite coordinate and each corner
wraps to the diagonally opposite bin. This gives hardware bilinear samples
the same footprint as the manual octahedral taps. Texture interpolation can
round differently from shader arithmetic.

The graph orders compute writes before fragment reads. The two 16 by 8 by
16 cascades use 31.5 MiB together, charged against their volume budgets.
History, relocation offsets, trace feedback and baked page data remain in
buffers. A zero atlas descriptor selects manual filtering, including when
the device lacks linear filtering or a cache cannot be allocated.

## Ray-hit materials

DDGI and screen-space probes use a compact material per TLAS instance. The
shaders multiply base color and metallic factors by the coarsest resident
mip of the corresponding maps. Metallic uses the authored channel selector,
or blue for legacy glTF. A metallic factor of one leaves the sampled value
unchanged. Missing maps use the factors alone. This approximates a material
across the whole surface and cannot reproduce spatial detail within it.

The transport fingerprint changed to `ddgi-transport-v2`. Rebake old pages
before comparing live and baked lighting. The page format is unchanged.

## Screen-space probes with a sparse world-space surface cache

This prototype is disabled. It cannot be selected as a GI source or
fallback. Saved mode 7 now selects DDGI. The following notes describe
the dormant implementation and its historical validation settings.

The depth prepass activates world-space
surface probes. The tile grid controls activation density. Rays intersect
the same triangle acceleration structure as DDGI, including geometry
outside the view. Baked volume dimensions have no effect on cache size.
The renderer keeps analytic sky lighting available when ray queries,
depth or a matching surface sample are missing.

| Setting | Meaning |
| --- | --- |
| `TOURMALINE_SSPROBES_PRESET` | `ultra`, `high`, `medium` (default), `low`, `vlow` use 8, 16, 32, 64, 128 render pixels per tile respectively |
| `TOURMALINE_SSPROBES_TILE` | Explicit tile size from the same list, overrides the preset |
| `TOURMALINE_SSPROBES_UPDATES` | Update one of N subsets per frame, N a power of two from 1 to 64, default 4 |
| `TOURMALINE_DDGI_BOUNCES` | Diffuse continuations after the first hit, 0 to 6, default 3 |
| `TOURMALINE_DDGI_SKY_FALLBACK` | Allow diffuse sky fill outside DDGI coverage. Default on. Set off to inspect missing coverage without changing probe transport. |
| `TOURMALINE_DDGI_SHADOW_LIFT` | Shared by live DDGI, baked DDGI pages and screen probes after filtering. Default 0 (linear). Set 0.65 to restore the previous lift. |

At 3840 × 2160 output and 0.75 render scale the default 90 × 51 grid
has 4,590 tiles. Each can issue one primary request and one extra request
at a depth discontinuity. The second layer sits below the primary layer
in the screen images. Empty slots skip ray tracing. The directory holds
32,768 world slots of 432 bytes each (13.5 MiB). With ownership words,
9,180 request records and five 90 × 102 RGBA32F images the total is
about 14.6 MiB before alignment.

1. Clear the per-frame ownership words. A new grid, re-enabling the mode,
   a renderer restart or a large sun jump also invalidates the directory.
2. Divide each tile into a 3 × 3 grid and sample depth at the centre
   of each square. Reject extra samples close to the central tangent
   plane, including points on a sloping floor. An offset of at least
   1 cm plus 32% of a tile's world-space footprint qualifies a candidate
   for the second layer.
   Require at least one adjacent ring sample within 3.5% of its depth
   and prefer agreement on both sides. If the centre is sky, even a
   lone opaque hit can become the primary sample.
   World cells start at 25 cm, doubling at 64 m, 128 m and each subsequent
   doubling of distance. Each bucket has eight slots. Match the complete
   signed coordinates, scale, oriented face, normal and surface plane.
   Prefer empty slots, then the least recently seen. An atomic minimum
   gives a visible resident priority over an eviction and breaks ties
   by tile index.
3. Trace the winning surface from its first actual depth hit, keeping
   that point fixed. Compatible requests share the result. A conflicting
   surface can trace a transient estimate without overwriting the winner.
   The update schedule follows the world slot. Each refresh traces 32
   uniform solid-angle paths over the outward hemisphere, with a 512 m
   ray limit. The DDGI path handles material color, emission, shadowed
   sunlight, diffuse continuations and sky misses. Local analytic lights
   still contribute through direct shading.
4. Integrate a 4 × 4 octahedron of cosine-weighted irradiance and a
   4 × 4 field of first and second distance moments per slot. Distances
   saturate at two cell widths to keep sky misses from overwhelming
   nearby blockers. Resolve up to eight adjacent cells using DDGI's
   octahedral interpolation and variance visibility. Unseen entries
   fade after 32 frames and expire after 120.
5. Reproject both layers of four previous tiles. A surface can change
   layers as the camera moves. Fade the history confidence near
   normal, distance and plane rejection limits. A matching surface keeps
   up to 88% of the previous result per frame. A camera cut discards
   this short history while retaining world anchors. New surfaces
   and expired anchors may exceed the normal update cadence.
   A secondary sample without matching history participates in the
   next reprojection but stays out of the spatial filter and forward
   pass for now. This suppresses isolated flashes as jitter crosses a
   silhouette. On a history reset both surfaces publish immediately.

A 5 × 5 surface-aware filter checks both layers in neighbouring tiles.
Only the filtered primary image uses a negative normal code to signal
a second sample. The forward pass gathers a 3 × 3 neighborhood with
quadratic B-spline weights. Both samples contribute according to their
world positions and normals. Each tile contributes its larger coverage
weight once. A small contribution from nearby samples helps on folds.
Diffuse and specular occlusion fade smoothly to the sky fallback as
coverage drops. Thin features can still fall between probes. Use a
smaller tile size to improve coverage.

The retired `ssprobes_grid` debug view tracked movement past textured
columns. The lattice marks screen requests. Green shows recent
updates, red shows older samples and dark blue marks background tiles.
A cyan centre marks a tile with a confirmed second surface. Check the sides of columns
and the cloth folds for coverage. A continuous flat wall should have few
or no cyan centres.
The retired `ssprobes` view showed raw irradiance before shadow lift,
GI intensity and surface color. Compare the lit view to `TOURMALINE_AMBIENT=ddgi`
from the same camera with identical exposure and sun settings.

## Validation

Run `python -m unittest discover -s tests -p test_ddgi_contract.py` for CPU contract checks. Build shader assets and run the normal engine tests on both supported platforms. These tests do not replace rendering on a ray-query capable GPU.

Manual GPU checks:
- Test a white metallic factor with a black metallic map, then a white map.
  The black map should allow diffuse bounce. Repeat with the metallic channel
  in alpha. Toggle `TOURMALINE_DDGI_SUN` and `TOURMALINE_DDGI_INDIRECT`
  independently and check the raw field as well as the lit view.
- Constant sky, no geometry: compare probe irradiance with pi times incident radiance; inspect the octahedral seams.
- A thin wall separating bright and dark rooms: inspect distance moments, probe validity, leakage and black speckling.
- A probe inside a solid: check relocation stays within its cell; when no nearby exit exists, verify invalid probes do not retain old light.
- Move the camera by one cell and then teleport; newly exposed probes must not inherit adjacent visibility. Check vertical and horizontal cascade boundaries.
- Change coarse spacing and check that feedback discards history from the previous spacing.
- On a device without ray queries, check DDGI mode with valid pages and again with no pages. Expect baked diffuse and sky fallback respectively, with no DDGI ray-query pipeline.
- Bake several pages for multiple iterations. Inspect the first and last pages as the pool grows past 128 entries. Change an input before final readback and check that the invalidated job never publishes.

The trace computes world-space triangle normals, checks sun visibility and feeds back the previous field within each volume. It still approximates materials and probe relocation. Cross-page transport, GPU synchronization and image quality need separate validation.

## Large-world ray queries

Compare a static receiver and caster at the origin and translated together
by 131072 m on each axis. Use fixed exposure, a diagonal sun, and the same
warmup. Check the hardware sun visibility and raw DDGI views for new
self-shadowing. Repeat with negative coordinates and inspect thin contacts
for separation caused by the larger minimum bias.

Place a blocker 100 m up the sun ray from a lit bounce surface within
60 m of a live probe. Toggle the blocker and check the indirect contribution.
DDGI uses a 200 m minimum sun reach (the default hardware sun setting),
independent of the direct-shadow slider. Longer bake ranges still apply.
Rebake pages before comparing live and baked results.

Time the relocation and trace passes separately in dense and open scenes.
Relocation searches at most 0.45 cells per axis direction. The longer
sun rays can increase trace time even when relocation gets cheaper.

### Receiver and blocker regression fixture

For a repeatable comparison use a 32 m square floor, a 1.5 × 2 × 1.5 m
box and four 2 m posts with widths of 31.25, 62.5, 125 and 250 mm. Set
both sun angles to 45°, use the eye at (0, 5, 7) looking at the origin
and translate both camera and geometry. Hold exposure fixed, AA off and
warm up for 80 frames. At 3840 × 2160 output and 2880 × 1620 internal
resolution, measure the red visibility channel over [1400,1740) ×
[845,1220). The hardware sun pass reconstructs the view-space position
and rotates it before combining the camera origin. This avoids
cancellation from the translated inverse view-projection matrix.

On the test GPU the negative 131072 m translation had 2,720 receiver
pixels below 128 of 255 before this change and zero afterward. Both
other positions had zero and the origin image was unchanged. For the raw
DDGI comparison also translate by ±131076 m. This is a multiple of both
the 1.5 and 6 m cascade spacings. A 131072 m shift changes grid phase
and can alter the raw field independently of numerical precision.

Place a 36 m square blocker 100 m up the sun ray. Set
`TOURMALINE_RAY_SUN_DISTANCE=12` to shorten direct visibility, then
compare with the 200 m default. The direct shadow vanished at 12 m while
the raw DDGI captures agreed pixel for pixel between the two ranges.
Removing the blocker raised mean red on the receiver from 18 to 68.
This pin accepts positive metres, clamped to 1–2000.

Three 210-frame immediate-present runs per scene used the shared Vulkan
cache, bilinear upscale, no AA and 0 additional DDGI bounces. Median
per-frame GPU times in the first run and the two repeats are below.
These small fixtures isolate the visibility work and do not estimate
production scene performance.

| Fixture | Relocation (ms) | DDGI trace (ms) | Hardware sun (ms) |
| --- | ---: | ---: | ---: |
| 72 triangles, first | 0.0008 | 0.0050 | 0.0406 |
| 72 triangles, repeats | 0.0008 | 0.0050–0.0053 | 0.0406–0.0408 |
| 1,524 triangles, first | 0.0008 | 0.0057 | 0.0529 |
| 1,524 triangles, repeats | 0.0008 | 0.0054–0.0057 | 0.0527–0.0528 |
