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

## Integration (shipped)
- **Editor dirty bounds** — `EditorApp::AutosaveTour` (the universal scene-changed
  signal every `Do`/`PushDone`/`Undo`/`Redo` funnels through) invalidates the bake.
  Coarse (all registered pages) for now; the per-node old+new world-AABB expansion
  via `bake_inputs.h` is the follow-up.
- **Work pool + fence completion** — one fixed-grid iteration per frame into a
  single reusable working `Volume`; a converged page downloads its history
  through `SubmitAsyncDownloadDataFromBuffers` (which submits behind the graphics
  timeline point), so completion is fence-gated.
- **Immutable publication** — `PublishBakedPage` uploads a converged page into
  fresh, never-rewritten buffers and swaps it into the baked-page descriptor list,
  replacing any same-key page. The dynamic ping-pong history is never sampled.
- **Persistence + non-RT loading** — `ddgi_bake_page.h` (versioned world-space
  page payload + `BakePageHash64` scene/env digests); the bake driver writes
  `<x>_<y>_<z>.ddgipage` blobs + `ddgimanifest`; `LoadBakedDdgiPages` loads them
  as immutable buffers and `DdgiSampleBakedPages` samples them on non-RT devices
  (`bakedEnabled` fallback in `default_lit_body.hlsli`).
- **Page table + reader** — the baked pages are a second `DdgiVolumeDesc[]`
  published through `DdgiParams.bakedPages/bakedPageCount/bakedEnabled`.
- **Editor UI** — GI panel: enable toggle, "Register scene pages" (scene AABB →
  page keys), idle/baking progress. `SetBakeOutputDir` selects the persistence
  target (empty = in-memory only).

## Remaining / follow-up (not required for the foundation to run)
- Cross-page border/bounce continuity: adjacent pages share the border probe
  plane, but each page's border probes are traced independently (E_indirect +
  relocation differ), so the seam needs either a shared-lattice redesign or
  cross-page blending — deferred (research).
- Cook fold into the pak: the bake driver writes `.ddgipage` blobs + a manifest
  to the bake output dir and injects them into the runtime dynamic cluster; the
  full PAK embedding (so pages survive a restart) still needs the cook pipeline
  to stage `gi/<scene>.ddgimanifest` + the page blobs.
- GPU verification test (bake -> async download -> publish on a real device)
  and editor frame-time / bake-convergence measurement.

Shipped since the foundation: per-node dirty-AABB expansion for transform
edits (material/light/global fall back to invalidate-all), budget + dirty-page
counters in the editor UI, and page injection into the world's dynamic cluster
on publish.

The adapter remains a foundation, not a complete editor service or a new cooked
asset format. The current DDGI transport uses compact material approximations.
Do not claim CPU bake parity or a performance improvement without measurements.
