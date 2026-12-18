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
