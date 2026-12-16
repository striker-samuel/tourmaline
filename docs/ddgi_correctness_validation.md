# DDGI correctness validation

This patch is independently written against Tourmaline's existing shader and render-graph contracts. No NVIDIA RTXGI SDK source, binaries, or dependencies are incorporated. The SDK's public repository is a conceptual reference only; its license is not an MIT license.

## History contract

Each irradiance record has 64 directional float4 values and one float4 storing the ray-origin offset for that history slot. History carries over when the lattice coordinate and offset match. New or moved probes trace immediately. A reset suppresses previous-history feedback. Both tracing and six-axis relocation use TLAS queries.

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
