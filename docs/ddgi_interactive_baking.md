# Interactive DDGI page baking

## Runtime
The current change uses existing resident convex/regular baked GI as the last
cascade. Fine and coarse dynamic fields replace (not add to) the base, and the
outer dynamic cascade fades to that base at all faces and its radial limit.
The baked source must be loaded and enabled. Sky is the last fallback. The
existing Baked mode remains the RT-independent mode.

## GPU baking foundation
`ddgi_bake_pages.h` provides a renderer-independent dirty-page queue; the
`ddgi_bake_service.h` adapter records a full fixed-world DDGI iteration
using the existing trace/blend passes. A page is a bounded Volume; do not
allocate all world pages as dynamic scratch. Reuse a bounded pool of working
volumes and retain separate immutable published page payloads.

Suggested initial editor tuning (not benchmark results): 8x8x8 probes per page,
2 m spacing, 64 rays per iteration, one page iteration per frame; tune against
GPU timestamps, with pause during camera interaction if over budget. Use the
same lattice spacing and shared border coordinates for neighboring pages.

## Remaining integration (required before calling this interactive baking)
- Connect editor transform, geometry, material, and light changes to dirty
  bounds (union old and new bounds, expanded by transport influence).
  Global sun/sky or unknown influence invalidates all resident pages.
- Own a bounded work pool, record at most the chosen iteration budget per
  frame, and complete jobs only after GPU fences. Retain old published
  lighting during rebake, reject obsolete revisions, and blend publication.
- Publish only completed page snapshots; never sample a writable history
  slot. Include overlap/border continuity and cross-page bounce propagation.
- Use the existing asynchronous buffer-download API for cache persistence,
  not a blocking per-frame readback. Store versioned world-space irradiance,
  validity, offsets and distance moments, with scene/environment hashes.
- Integrate a page table and baked payload reader in the renderer; load it
  on non-RT devices without creating ray-query shaders. Current runtime
  fallback reads existing baked GI assets, not this new DDGI page format.
- Add editor start/pause/resume, budget and dirty-page counters, explicit
  save/cook integration and GPU verification. Keep existing CPU GiBaker
  until the GPU bake covers its material/light/asset contracts.
- Measure editor frame time and bake convergence, and compare static baked
  output on RT and non-RT hardware.

The adapter is a foundation, not a complete editor service or a new cooked
asset format. The current DDGI transport uses compact material approximations.
Do not claim CPU bake parity or a performance improvement without measurements.
