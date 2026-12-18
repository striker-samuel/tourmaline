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
Use `ddgi_cascades` for the relative weights and check the lit view too.
The debug colors normalize by the total valid weight, which hides a
coarse-to-ambient fade when the coarse field is the only contributor.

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

Select **Dynamic (screen-space probes)** in the ambient menu or set
`TOURMALINE_AMBIENT=ssprobes`. The depth prepass activates world-space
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
| `TOURMALINE_DDGI_SHADOW_LIFT` | Shared shadow response after filtering, 0 to 1, default 0.65 |

At 3840 × 2160 output and 0.75 render scale the default 90 × 51 grid
issues up to 4,590 requests. A fixed directory holds 32,768 slots
of 432 bytes each (13.5 MiB). The ownership words, requests and five
RGBA32F screen images bring the total to about 14.1 MiB before alignment.

1. Clear the per-frame ownership words. A new grid, re-enabling the mode,
   a renderer restart or a large sun jump also invalidates the directory.
2. Activate a cell at each visible tile centre. Cells start at 25 cm,
   doubling at 64 m, 128 m and each subsequent doubling of distance. Each bucket
   has eight slots. Match the complete signed coordinates, scale, oriented
   face, normal and surface plane. Prefer empty slots, then the least
   recently seen. An atomic minimum gives a visible resident priority
   over an eviction and breaks ties by tile index.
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
5. Reproject four previous screen samples. Fade their confidence near
   normal, distance and plane rejection limits. A matching surface keeps
   up to 88% of the previous result per frame. A camera cut discards
   this short history while retaining world anchors. New surfaces
   and expired anchors may exceed the normal update cadence.

A 5 × 5 surface-aware filter smooths the estimate. The forward pass gathers
a 3 × 3 neighborhood at each raster pixel with quadratic B-spline weights.
World position and normal guide the estimate. A small contribution from
nearby samples helps on folds, and diffuse and specular occlusion fade
smoothly to the sky fallback as coverage drops. Thin features can still
fall between probes. Use a smaller tile size to improve coverage.

Check `TOURMALINE_DEBUGVIEW=ssprobes_grid` while moving past textured
columns. The lattice marks screen requests. Green shows recent
updates, red shows older samples and dark blue marks background tiles.
Use `TOURMALINE_DEBUGVIEW=ssprobes` for raw irradiance before shadow lift,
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
