# TODO — active engineering backlog and historical audit log

> **Current as of 2026-12-16 (`master`, post PR-audit through #436,
> R7 compatibility retirement, and the engine namespace flattening).**
> The checklists in
> **Current priorities** below are the actionable backlog. The dated PR audit
> entries and migrated `todo.txt` below are retained for provenance, **not**
> independently authoritative current-state checklists. A merged PR establishes
> code landing, **not** completion of its native, GPU, or integration gates.
>
> Read status carefully: **LANDED** means implemented in master, **PARTIAL**
> means foundational code exists but the production contract is incomplete,
> **VALIDATION** means code exists but acceptance evidence is missing, and
> **SUPERSEDED** means a newer implementation or decision replaces the old
> instruction. Do not turn an old validation gap back into an implementation
> task without checking the linked newer PR.

## Current priorities — reconciled 2026-12-16

### LANDED — static compiled render graph (#401, merged as 506cf596)

Merged to master (merge 506cf596, `proposal/static-rendergraph-timelines`).
LANDED: the full
recording-function migration (every pass is a non-capturing `SetRecordFn`
over per-flight slots; the legacy `SetRecordingFunc` path is removed), the
Plan-driven executor (checkpoint B — `Execute` emits barriers from the
compiled timeline at batch boundaries), the bounded compiled-permutation
cache + load prewarm (`planCache_` keyed by `GraphKey`,
`RenderGraph::PrewarmCompiledGraph(bool)`, wired to the WorldRenderer's first
rendered frame), the build-once analysis/prepare/barrier caches, and the
build-once declaration reuse (checkpoint C — `NewFrame` no longer clears the
pass list; `AddPass` reuses the pass at the declaration cursor, and the
`FrameDataTable` rides `AppArena`). **The way forward, in order:**

1. **Checkpoint C — renderer split for "zero builds" (remaining half).**
   The pass list + per-flight slots are now stable, but renderers still call
   `AddPass` + re-apply the declaration every frame (the graph reuses them).
   The RFC acceptance ("zero graph builds/sorts/heap packs on a cache hit")
   additionally wants the renderers to skip declaration re-application
   entirely: split each renderer's `AppendPasses` into a **build declaration**
   phase (`AddPass` + `SetRecordFn`, run once / on config change) and an
   **update per-frame data** phase (`PassFrameData<T>(pass)` fill, run every
   frame). The arena-backed `FrameDataTable` (now `AppArena`) already
   supports this. This is what makes "precompile N permutations at appload"
   fully real (today only the launch permutation + its async twin are warmed).
2. **Checkpoint D — ASAP reordering.** Compile the timeline over the ASAP /
   schedule-aware order (currently the topological order feeds `CompileGraph`).
3. **Checkpoint E — bounded permutation caching/prewarm (remaining).** The
   cache + `PrewarmCompiledGraph` + first-frame prewarm LANDED. Remaining:
   prewarm the *other* feature permutations (SSR on/off, quality presets)
   at app load / level load — gated on checkpoint C's build phase to build
   each config before compiling it.
4. **Checkpoint F — validation + benchmark.** Run the full GPU test matrix and
   bench the compiled executor against the pre-change (dynamic per-pass
   barrier) baseline. DONE so far: ~950 checks green across 8 GPU suites +
   8 more executables, and A/B benches on sponza + bistro show GPU parity with
   a constant ~0.07 ms CPU execute overhead (the Plan-driven emission), ~1% of
   a GPU-bound frame.

### P0 — production correctness and architecture cutover

- [ ] **Shared tiled WorldSerialization service (PARTIAL; #375).**
  Design contract LANDED (`docs/gi_assets_tiled_world_contract.md`); the
  service itself does not yet exist. One content-addressed, transactional
  serialization/artifact service for world resources (GI, terrain, scene,
  environment, fields) with shared keys, sparse tile indices, hash/ABI
  validation, atomic generation publication and Pak/VFS readback — while each
  provider keeps its own codec, grid and bake algorithm. Implement in the
  doc's sequence (service contract → characterization tests → GI-set plumbing
  → world-GI tile bake format → runtime streaming bridge → dynamic updates),
  migrating terrain/GI/Map/env providers incrementally without changing their
  payload ABIs.
  **Non-goals (do not fold these into the service):** the service does NOT bake
  GI transport / generate terrain heightmaps / interpret a provider's
  GPU-native payload; does NOT own cameras, streaming interests, frame budgets,
  async residency policy or GPU-fence retirement (WorldPartition/providers do);
  does NOT force one codec / atlas / cell dimension / coordinate cardinality;
  and never treats a package as a world (one world may span paks; one pak may
  hold several worlds). GI remains both finite authored `.givolume` sets AND
  an infinite logical tiled field (never a world-sized dense grid).
- [ ] **GPU-driven sphere visibility hierarchy + multi-view (PARTIAL; #372/#431).**
  RFC LANDED (`docs/gpu_scene_visibility_hierarchy_proposal.md`). A flat
  multi-view GPU classify/compact/fused path exists, but it is validation-only
  (`engine/include/Engine/Renderer/gpu_visibility_runtime.h`), not the
  production path. #431 adds cooked spatial leaves, a conservative PVS proof
  primitive, and authored HLOD recipe/fusion foundations; none is adopted by
  the production visibility path. The GPU-resident balanced BVH4 sphere
  hierarchy replacing the CPU visibility traversal and the fixed
  `kMaxRasterDrawGroups = 65535` raster geometry table (which today spills
  ~62% of the island's draw items to the
  legacy direct path). Byte-level layouts, VRAM cost models and rollout gates
  are specified in the RFC; keep #371's shader integration and measured
  regression in view.
- [ ] **Pak-precounted linear PSO bins + per-flight scene layout (PARTIAL; #365).**
  CPU-only histogram/prefix/scatter contract + frame-flight descriptor
  `LANDED` (`pak_linear_pso_bins.h`, `gpu_scene_pipeline_registry.h`,
  `PakLinearPsoBinsTests`, `GpuScenePipelineRegistryTests`). The live pak
  loader and Main renderer are NOT switched: the runtime still allocates the
  eight fixed-class raster indirect buffers reactively (per-flight `Ensure`
  growth) instead of pak-precounted bump allocation. Follow
  `docs/pak_linear_pso_flight_scene.md` for pak enumeration, runtime re-plan,
  frame-flight publication, consumer parity and rollback gates.

- [ ] **GPU-scene physical geometry ownership (PARTIAL; #294/#295/#356/#358).**
  Stable generation/LOD-indexed descriptor identities, per-flight publication,
  transient-ID aliasing, and live raster-command handoff **LANDED**.
  **#356 and #358 LANDED:** indexed indirect descriptors use World-owned
  physical Surface ranges; resident LODs without meshlets receive native-only
  IDs; failed metadata publication retries; Vulkan 1.3 indexed-only devices
  avoid duplicate cooked registration; GPU-driven LOD selection feeds streaming
  demand/touch. Still replace revision-local work IDs end to end and validate
  fence-safe retirement on Vulkan.
  Generation-aware descriptor-slot recycling **LANDED**: retired keys tombstone
  (zeroed row) for `MaxFramesInFlight`, then their slots are reused, so the
  `rows_` array no longer grows to the 65,535 cap. Validate eviction,
  re-registration, multiple flights, and streaming on Vulkan. See
  `docs/gpu_scene_persistent_geometry.md`.
- [ ] **GPU-scene raster/culling parity (PARTIAL; #280, #282–#293, #299).**
  Eligible static GPU-scene raster is default ON (#280); dynamic GfxFilter
  draw/candidate capacities LANDED. GPU projected-error resident LOD selection
  (#286), double-sided indexed bins (#287), eligible alpha-masked bins (#292),
  temporal seed/remainder + Hi-Z, and final-visibility kept-bit history (#299)
  LANDED. Still prove hardware image correctness across masked A2C, shadows,
  G-buffer, multi-flight/temporal transitions, sparse LOD residency, hysteresis,
  motion stability, material revisions, and mixed legacy/GPU ownership.
  #299 reports 117/117 ctests and pinned static-camera capture parity; that
  does not close the wider device/scene matrix. Keep GfxFilter/legacy fallback
  for unsupported and failed-admission sources. Remaining legacy-admission
  sources (the direct-path spill; the one-shot
  `[GpuScene] ... spill to the legacy direct path` log reports the count):
  - GPU-skinned meshes (no GPU-scene deformed-geometry fetch yet),
  - masked/blended layered materials (opaque 2–4-layer materials now GPU-scene eligible; per-layer coverage remains a deferred nice-to-have),
  - ProjectLit-family materials (`MaterialProjectFamily`) — LANDED: eight
    raster classes (bit 2 = family); ProjectLit materials bin into classes
    4-7 with the project lit FS, admitted only when that program is loaded
    (never rendered with StandardLit),
  - material instances (`materialInstance != 0`) and per-material userData —
    LANDED: the resolved userData is baked into Instance.userData (128-byte
    row) and forwarded to the lit location-9 input; a change re-runs the
    topology reconciliation (a dedicated material-state revision path that
    avoids the full rebuild is the remaining optimization),
  - multi-surface meshes (`surfaces.size() != 1`) — LANDED: one Submesh row
    per primitive range, one descriptor per surface, all-or-nothing
    admission (a single unresolvable surface keeps the whole instance on the
    direct path),
  - packed-vertex lightmapped meshes (chart-xform/lightmap stream),
  - closeup-dither nodes (`IsDitherCloseupNode`) — partial: the instance
    flag + vertex varying already exist; remaining = mask/depth pipeline
    parity, admission, regression tests,
  - unregistered / nonresident geometry (streaming gaps, incomplete LOD
    bounds — `RasterIndexedInstanceReady`).
  Closing any of these first needs a matching GPU-scene variant (skinning
  deformed-geometry consumption, masked-layered coverage, lightmap admission,
  residency guarantees).
- [ ] **Production Map and World asset pipeline (PARTIAL; #231/#232/#272).**
  Authored Map identity, SMPA packaging (the SMP8 paging layout), scene tile
  providers, world-owned direct
  scene instances, leases, and the **default direct** `MapSceneStreaming`
  adapter LANDED. #272 supersedes the old claim that the default adapter still
  calls `ProjectScenes::LoadClusterFromPak`. The off-thread tile read +
  scene-resolution worker LANDED for the direct path (`DirectMapSceneStreaming`,
  28421019). Still open: the host cooked-scene
  decoding/resource-component resolver, independent physical asset pools and
  GPU-resident bindings, full async decode/publication, dependency/byte/upload
  budgets,
  predictive prefetch/hysteresis, cancellation-safe completion, transactional
  activation/retirement and GPU-fence-safe release. The opt-in legacy adapter
  remains for compatibility. See `docs/world_tile_streaming_epochs.md`,
  `docs/map_streaming_integrator.md` and
  `docs/incremental_world_scene_instances.md`.
- [ ] **Distant packed-grid sky-only output (#234; regression status
  UNVERIFIED on current master).** Reproduce near/far cases on Vulkan with
  synchronized *complete* indirect-command and counter readback, determine
  whether the regression remains after newer GPU-scene default/admission and
  GfxFilter capacity changes, fix only the confirmed cause, then rerun
  visually valid `TOURMALINE_MESH=0`/mesh and grid/grid32 captures.
  Historical sky-plus-sliver timings are not full-scene benchmarks.
  See `docs/renderer/gfxfilter_far_view_investigation.md`.
- [ ] **Cooked static mesh BVHs and spatial integrity (#231/#232/#431).**
  #431 landed deterministic count-bounded GLF1 spatial leaves, a bounded
  parser/writer, conservative certified-rectangle PVS proof primitives, and
  authored HLOD recipe/fusion foundations. Still integrate/adopt the leaves
  against live scene-instance generations, extract and validate real occluders,
  and prove invalidation across mutation and streaming. Continue to
  cook/serialize/reuse multi-LOD scene/static mesh BVHs with conservative
  transforms/cross-cell bounds and deterministic recooks; validate malformed
  leaves, finite transforms, CRC/endian/alignment, tall objects and shared
  asset lifetimes across tile/pak unload. Existing placement codecs and lease
  unit tests do not establish production acceptance.

### P1 — incomplete integration and design work

- [ ] **Integrate four-class GPU-scene PSO submissions (#301; PARTIAL).**
  The atomics-free count/prefix/scatter kernels, CPU oracle and device-free
  tests are already implemented in #301; the superseded #296 wave-atomic
  design is NOT a work item. Wire conservative per-source/per-flight budget
  accounting, barriers and count-buffer indirect submissions; migrate
  temporal/depth/Hi-Z consumers; provide a no-dropped-draw overflow path;
  then pass DXC/Vulkan and frame-time/image parity gates before enabling.
  See `docs/gpu_scene_pso_prefix_compaction.md`.
- [ ] **Scene mutation journaling (#182).** Complete remaining direct
  local/global transform caller classification/migration and deterministic +
  randomized CPU/GPU parity for reparent, remove/reuse, transform, visibility
  and binding mutations. The checked setter/animation migration are LANDED.
- [ ] **WorldRenderer and public RHI boundary (#191/#298 merged; namespace migration landed).**
  #191's config/pass-descriptor extraction is **merged**. Finish orchestration
  extraction, public API/interface ownership, and renderer/RHI seam. The
  `engine::` consolidation, flat `tour::` namespace migration, and R7 compat
  re-export retirement are landed; do not reopen them as migration tasks.
  #298's CPU debug-draw producer
  decoupling is **merged** (experimental), but it does **not** move the GPU
  debug-draw consumer; keep that half open until it is also moved and validated.
- [ ] **Tile/scene world-cutover acceptance (#231/#232/#272).**
  Exercise real Map cook/load/reload/corrupt-page, rapid movement/Map switch,
  delayed callback cancellation, shared physical resources, gameplay and
  non-render component lifetimes, LOD/shadow/GPU-scene deltas, GPU fences,
  CPU/GPU upload/page/memory budgets and before/after performance fixtures.
  Do not infer these from headless API tests alone.
- [ ] **Editor and content workflows (#153, #157, #187, #188, #193).**
  Complete Map editing, prefab stable authoring undo/reimport/identity migration,
  direct World editor integration, and runtime session/docking interaction
  validation (moved/floating viewport, DPI, selection, save/revert/failed-open,
  keyboard focus). The #193 F1/F2 issue remains unverified.
- [ ] **Build publication and tooling (#186/#189/#190/#201).**
  Automate release/installer publishing; test the real TLS gateway; exercise
  receipt/lock handling and interrupted-publication recovery on Linux and
  Windows (power-loss durability is not fsync-guaranteed). Define a
  golden-sequence baseline policy and perform multi-machine aggregation.
  Do not re-implement #190's landed receipt generation or recovery guidance.
- [ ] **Particle/placement feature tail (#137/#141/#199; legacy PR07).**
  Soft-depth dust fading, terrain-following emission and dense-alpha ordering;
  particle typed-graph/editor workflow, material-aware PBR mesh-particle draw
  and prototype UI; placement shadow-view policy, optional HZB/LOD and
  placement perf/golden acceptance. Treat these as separate scoped workstreams.

### P2 — hardware validation and deferred quality

- [ ] **Fine-grained per-triangle backface culling in the GPU-scene mesh
  shader (proposal only; not implemented).** Per-primitive `SV_CullPrimitive`
  (`CullPrimitiveEXT`) rejection of back-facing triangles *inside*
  mixed-orientation meshlets — where the meshlet cone test cannot reject
  them — by reusing the already-transformed clip-space `xyw` per workgroup.
  Default **off** behind `TOURMALINE_GPU_SCENE_TRIANGLE_BACKFACE`; fail open
  on near-plane / non-finite / degenerate triangles; never cull two-sided
  raster classes. Technique reference: Arseny Kapoulkine, *Fine-grained
  backface culling* (2023),
  <https://zeux.io/2023/04/28/triangle-backface-culling/>. Full rollout and
  parity/perf matrix: `docs/gpu_scene_triangle_backface_proposal.md`.
- [ ] **Nice to have / long-term — masked layered materials.** Keep layered
  materials **opaque-only** for the current GPU-scene migration. In a future
  feature pass, consider masked (and optionally A2C) layered materials with a
  shared per-layer alpha/coverage evaluation across Main, depth, G-buffer,
  shadow casters and temporal passes. Preserve vertex-color RGBA as blend
  weights rather than treating its alpha as ordinary vertex opacity. Require
  visual parity and coverage/shadow regression tests before enabling; not a
  blocker for opaque layered GPU-scene support.
- [ ] Validate real tablet pen input (#177), VRR on supported monitor (#194),
  TLAS/BLAS inspector on Vulkan (#145), editor solar/day-night lifecycle (#139),
  HDR distortion/heat shimmer (#136), thin-surface rear lighting (#140),
  terrain NaN-hole and cooked object-height shadow quality (#152/#227),
  world-map/viewport live visual behavior (#153/#159/#193), and MSAA coverage
  silhouettes (#198). Separate code defects found from mere missing GPU runs.
- [ ] Revisit legacy deferred items **only with a current reproducer**:
  pak overflow guards, missing barrier diagnostics, remaining caller-side
  bindless exhaustion propagation (the RHI empty-handle and freed-slot null
  writes already landed), avoid the `gfxLodFilterable` per-frame copy (the
  inspected prepass call is already null-guarded), transient graph reuse,
  skinned filter
  diagnostics, two-sided shadow policies, Forward+ optimizations, per-draw
  animation palettes, audio upgrades, and namespace/API cleanup.

---

## Historical merged-as-draft audits (2026-11-04 to 2026-11-06)

The sections below are an **audit trail at their stated commit/date**, not
the current priority ordering. Older “remaining” and “not implemented”
claims can be superseded by the dated 2026-11-12 status above. Preserve
historical failure diagnoses, test evidence and engineering decisions rather
than blindly deleting them.


PRs #136–#142 and #145/#148/#151/#152/#153/#157/#159 were merged
while still drafts (owner request, 2026-11-04).
Each entry records the work the PR author explicitly flagged as incomplete
in its own description. Local gates (full all-targets build + ctest +
Python tooling tests) verified compilation and existing regressions; the
items below are the remaining author-declared gaps.

## #136 — HDR screen distortion / heat shimmer
- GPU validation not run in the authoring environment: Vulkan validation
  layers, resize/reformat lifecycle, and identity/neutral-map behavior
  need a GPU-capable pass.
- Output-quality and performance validation (pre-bloom/tonemap insertion
  point, optional flow-map binding) still to be reviewed on real scenes.

## #137 — Ground dust cloud particles
- Soft depth *fading* is not implemented (depth testing exists; the
  fragment shader needs a graph-safe sampled-depth path).
- Ground height assumes a locally flat plane at the emitter position;
  terrain-following heightfield sampling is a follow-up.
- Overlapping alpha sprites are not depth-sorted; consider sorting or
  weighted blended OIT for dense clouds.
- Native build, GPU validation and capture tests were never run by the
  author (static source review only) — the local merge gate compiled and
  ran the CPU suite; visual validation remains open.

## #139 — Day/night solar preview
- Save/reopen persistence and scrubbing interaction not yet validated.
- Shadow behavior when the sun is below the horizon not yet validated.
- Editor preview only: no cooked-runtime serialized cycle or gameplay
  clock — the app runtime will not autonomously advance time; a scene
  directional light override path needs defining.
- (Merge note: the standalone smoke test was unregistered and
  assert-only; it is now `EditorDayNightTests` with `#undef NDEBUG`.)

## #140 — Opaque thin-surface backlighting
- HLSL variant compilation verified by the merge gate, but render
  validation of sun/point/spot rear contributions on leaves, cloth and
  paper is still open.
- Rear-light contribution is unshadowed by design — verify strength
  stays modest on real assets.
- Author's C++/test-run checklist items beyond the merge gate (render
  tests) remain open.

## #141 — Particle source graph
- Stacked on #137; merged last after retarget. Author-declared validation
  gaps: see the PR body's checklist (typed graph topology coverage and
  editor brush workflow validation were not completed).

## #142 — Scoped 15-frame GPU snapshot capture
- **Runtime validation DONE (2026-11-04, post `438cd288`)**: the full
  capture matrix records + verifies clean with pixel checks —
  {scoped, legacy} × {png, raw} × {1080p, 4K render-scale 2} ×
  {15, 16, 30} frames, including the 4K raw 30-frame worst case (the
  >256 MiB staging-split path). Same-mode reruns are near-identical
  (avg channel delta 0.23) — determinism holds.
- (Superseded by #148 for the aggregated-readback item.)

## #148 — Scoped snapshot single-batch readback + raw output
- (Resolves the #142 aggregated-readback TODO item above.)
- **Runtime validation DONE (2026-11-04, post `438cd288`)**: all matrix
  legs above record + verify clean; the 4K staging split works.
- **RESOLVED — capture-mode divergence was measurement noise**: on the
  fully-pinned `sponza-atrium` scenario camera (AA off, auto-exposure
  off, fixed cam), scoped vs legacy are pixel-identical across 30
  frames (avg/max delta 0.000) and scoped reruns are bit-identical.
  The earlier ~5.45 avg-delta reading came from unpinned ad-hoc runs
  (AA jitter phase + auto-exposure convergence drift between separate
  App launches), not the capture path. Both modes are interchangeable
  baselines under pinned environments.
- (Merge note: the branch never compiled — the RHI call was declared
  only on the private VulkanResourceManager; the public
  `ResourceManager::RecordSnapshotImageCopy` facade + forwarding impl
  were added in the merge.)
- **The entire matrix was blocked until `438cd288`**: master's App
  crashed on every workload (see the #151 entry — the DS-viz
  shader-define regression) — the crash was found BY this validation
  run, GPU-bisected over 53 revisions, and fixed.

## #145 — TLAS/BLAS debug inspector
- No local C++ compile, CI or Vulkan GPU run by the author; the merge
  gate compiled it and the CPU `SdfTests` assertions pass, but a real
  GPU session (RT sun shadows on, inspector panel open, collapsed-view
  no-scan claim verified) is still open.
- Counts are CPU build CANDIDATES only — Vulkan may further reject
  geometry; GPU AS memory/compaction/build timings are not reported.

## #151 — Zero-off-state tile diagnostics
- Author never built or GPU-tested; the merge gate compiled both the
  production and `.viz.spv` instrumented variants. Still open: Debug
  and Release Editor runs toggling Off → count heat → light-scoped →
  Off, shader hot-reload of both variant sets, and verifying the
  shipping profile still excludes diagnostics.
- **REVERTED on master (`438cd288`)**: the commit `b640cf15` (merged
  via this PR) broadened `DS_VIZ_ON` to every top-level non-shipping
  tree, which force-compiled `DS_DEBUG_VIZ` into EVERY shader of plain
  Release App builds while App's C++ never allocates the viz telemetry
  buffers — the shaders' out-of-bounds telemetry stores corrupted host
  memory (heap corruption / access violations at load or teardown,
  100% reproducible; GPU-bisected over 53 revisions and isolated with
  5/5-crash vs 5/5-clean repeat runs). The default is back to
  Debug-auto + explicit opt-in. The editor-Release-diagnostics goal
  needs TARGET-SCOPED instrumentation (viz shader variants + Editor-only
  C++ define; never a tree-wide shader define) before it returns.

## #152 — Terrain NaN-clipped holes + RGBA vertex attributes
- Author never built or ran tests; the merge gate compiled the shaders
  and runs `TerrainBlocksTests` (one far-grid expectation fixed in the
  merge: the 16m far step keeps vertex 1 inside the 32m hole texel).
- NaN clip-space vertex handling is DRIVER-DEPENDENT — the fragment
  alpha `clip` fallback exists, but a near/far LOD visual pass on the
  real GPU (NVIDIA + the Linux/AMD matrix if applicable) is open.
- Holes affect visual terrain only; heightfield collision and
  raymarch shadows unchanged — verify a holed tile still collides.

## #153 — Dockable top-down terrain World Map pane
- Author never compiled or GPU-tested; the merge gate built it clean.
  Still open per the author's checklist: multi-tile terrain creation,
  painting across seams, undo/redo, save/reload, pan/zoom/fit, dock
  layout reset integration, and View > Panels wiring.
- First slice edits procedural TerrainGroupData only — the streamed
  world H/S atlas, material painting and streamed world tiles are
  declared follow-ups.

## #157 — Modularize editor UI panels/widgets/actions
- Author never compiled (no local toolchain); the merge gate built it
  and its structural test runs, plus the conflict resolution note:
  the branch's "Render Settings" PanelRegistry entry was dropped to
  preserve #155's Options-window consolidation, and the #153 World
  Map panel keeps a standalone Begin/End block until registry
  migration.
- Author's manual runtime regression checklist remains open: saved
  dock layouts + View menu persistence, viewport hover/capture,
  outliner/inspector selection sync, property undo/redo + drag
  coalescing, asset navigation/import/DCC/thumbnails, modals and
  keyboard focus.

## #159 — Docked live scene composite offsets
- Author never ran a native Vulkan build or visual smoke test; the
  merge gate compiled it and the source-level regression check passes.
  Still open: visual verification of scene content in a docked
  Viewport at desktop origin AND after moving the editor window,
  including splitter resize and inactive-tab behavior.

## 2026-11-04 (evening) — audit-fix + wizard + asset-repo barrage

PRs #177–#182, #186, #188–#192 were merged on owner request the same
evening (several still drafts, all titled "implementation planned" in
the audit series). Local gates (full all-targets build + ctest + the
Python tooling tests) verified compilation and regressions on every
merge; the items below are the author-declared gaps from each audit
doc's STATUS line, plus the defects the blind merges introduced that
were fixed post-merge.

**Run-here validation battery (2026-11-05)** — every automated check
that could run on this dev box has run; the corresponding bullets are
removed from the entries below. Done and green: #199 (build + DXC +
107/107 ctest with its own particle regressions), #198 (the Vulkan
validation-layer session with the custom AA mode — clean, no VUID
errors, capture produced), #201 (an end-to-end single-machine
scenario_matrix run — `pass` record), #192 (the
TOURMALINE_SHADER_SWAP=20 frame-safety pin — 0.00% differing pixels),
#191 (bit-exact pre/post decomposition parity), #198 parity gate
(custom resolve vs hardware average: mean 0.001, 0.37% differing).

## Remaining work — classified

**EASY MECHANICAL TARGETS (no big design; safe to pick up next):**
1. ~~scenario_matrix extensionless-exe tolerance~~ **DONE (`7c675b01`)**:
   resolve_exe + unit tests; the example matrix spelling works on
   win32.
2. ~~Declare the hot-reload pins in RunConfig~~ **DONE (`7c675b01`)**:
   TOURMALINE_SHADER_RELOAD/_SRC/_SWAP join kKnown — the "unknown var
   (typo?)" warning is gone (verified live: clean swap-arm messages
   only).
3. Reproduce/recheck the legacy proofread backlog before coding: pak.cpp
   overflow guards, impl.cpp barrier diagnostics/SDSM flight indexing,
   ForwardPlus `gfxLodFilterable` callback copy/lifetime, and NewFrame
   transient reuse. Bindless RHI empty-handle/null-slot behavior is
   already implemented; only separately reproduced caller failures remain.
4. [Audit 01] #182's remaining CALLER MIGRATION — ~80 direct
   localTransform/globalTransform write sites (engine/editor/tests),
   each needing the loader-vs-live-writer classification from the
   scene.h contract; mechanical but substantial. The randomized
   snapshot-parity tests are the bigger half, see below.

**DESIGN / MAJOR WORK (needs an owner plan, not a quick pass):**
- [Audit 01] randomized CPU/GPU snapshot-parity test harness (#182).
- [Audit 09] crash recovery for interrupted publications (#190 — the
  receipt/staging side landed; recovery semantics are unwritten).
- [Audit 10] orchestration extraction stages beyond the landed
  config/descriptor collaborators (#191).
- [Audit 08] the real TLS gateway deployment/validation (#189 —
  environment work, not code).
- #201's golden-sequence comparisons + cross-machine aggregation
  (blocked on a baseline policy decision).
- #186's automated release pipeline (replaces the manual dispatch +
  tag steps).
- #199's material-aware PBR particle draw + prototype registration UI.

**MANUAL / HARDWARE-DEPENDENT (cannot run headless here):**
- #187 editor-session checklist (save/revert/close/failed-open, resize).
- #193 F1/F2 repro + the detached-lane manual smoke (moved window,
  splitter drags, non-100% DPI).
- #194 VRR behavior on a VRR-capable monitor (pair with --vsync on).
- #177 pen-input on real tablet hardware.
- #199's GPU runtime smoke + perf bench (needs authored mesh-emitter
  scene content, which no release pak currently carries).
- #198's silhouette/coverage eyeball (the A/B captures exist under
  out/msaa-ab* — a human review away from closing).


## #177 — SDL3 tablet pen input
- Merged as a draft with no completed CI. Post-merge master runs
  (CI + Tests + Shared asset repository on `3343a0f3`) were all green.
- No author-declared validation checklist was published; pen-input
  behavior on real hardware remains unverified.

## #178 — classic Transpose action line
- Merged as a draft with no completed CI; covered by the green
  post-merge runs above.

## #180 — shared asset installation hardening
- Merged with CI pending; the Shared asset repository workflow went
  green on the follow-up head.

## #181 — server-side user registry + permission groups
- Author note: "Tests were not executed locally because this
  environment cannot resolve GitHub; please confirm CI before merging."
- (Merge note: `test_asset_permissions` failed on windows-latest only —
  GitHub runners expose TEMP via the 8.3 short name `RUNNER~1` while
  configure_host normalizes to the long form; the reinstall-preservation
  assertion now compares resolved paths, `15ab8f3a`.)

## #182 — [Audit 01] scene mutation journaling (partial)
- STATUS: generation-checked transform setter, animation migration and
  dynamic-root journal fix committed. **Complete caller migration and
  integration tests remain.**
- Acceptance criteria not yet met: randomized + deterministic CPU/GPU
  snapshot parity tests for reparent/remove-reuse/transform/visibility/
  binding mutations.
- (Merge note: the new SetLocalTransform joined scene.h's GLOBAL compat
  bridge, growing R9's baseline 66→67; the re-export was retired and the
  11 call sites now spell `tour::scene::SetLocalTransform`, `f43c5059`.)

## #186 — project setup wizard + installer
- (Merge note: the generated `tools/setup_wizard.py` carried literal
  `\n` sequences instead of line breaks — a SyntaxError on import; fixed
  in `d18d93ba`. The shared-asset workflow union also had to be resolved
  by hand against #181's additions.)
- The GitHub Release / Windows-installer automation documented on the
  branch is MANUAL dispatch + post-merge git tag steps until the release
  workflow merges; no automated release pipeline exists yet.

## #188 — [Audit 07] stable prefab node identity (partial)
- STATUS: UUID-first preview matching and authoring, fail-closed
  duplicates, legacy fallback committed. **Identity migration and editor
  verification remain.**

## #189 — [Audit 08] asset repository transport (partial)
- STATUS: integrated onto per-user ACL-enabled master. **Real TLS
  gateway validation still required.**
- (Merge note: this PR's `_ALLOWED_ACTIONS` guard is what makes
  `source.write`/`product.write` fail closed — #181's test expected it
  but #181's own implementation lacked it; the failing assertion only
  passed once this PR landed.)

## #190 — [Audit 09] transactional publication (partial; status corrected)
- STATUS: unique staging, publish lock, corrupted-dedup refusal,
  multi-manifest safe cleanup, **immutable provenance receipts and operational
  crash-recovery instructions** committed. Remaining: execution of
  Linux/Windows ProjectPipelineTests and interruption/recovery validation;
  power-loss fsync durability is not guaranteed. See PR #190.
- (Merge note: `executor.pak-args` still asserted the pre-isolation
  `.staging` path; publication now stages under
  `.staging/build-<nonce>/` so the test pins the contract instead,
  `f43c5059`.)

## #192 — [Audit 05] single-source shader variants
- **Validation DONE (2026-11-05)**: the manifest test suite passes, CI
  green from `3343a0f3` onward, and the TOURMALINE_SHADER_SWAP=20
  frame-safety bench pin reproduces the documented contract with the
  new manifest — 0.00% differing pixels vs the no-swap reference.
  (Out-of-band note: RunConfig warns "unknown TOURMALINE_* var" for
  TOURMALINE_SHADER_SWAP because the reload service reads it directly —
  harmless; declaring it in RunConfig.h is on the easy-target list.)

## #193 — docking overlays + camera mouse ownership
- **Detached scene-viewport LANDED (`4cf3b716`)**: the Viewport panel can
  undock into a secondary OS window — the live view's inline LDR target
  is bound as an ImGui user texture and presented by ImGui's backend in
  the detached window's swapchain (the offscreen scene render target
  the PR's scope note deferred). Diagnostic view modes (the legacy
  editor passes) remain main-window-only with an in-panel hint; camera
  pick/orbit math still assumes the primary window's input space; the
  inline extent still clamps to the main swap extent.
- Still open: the reported F1/F2 disappearance is neither reproduced nor
  fixed (the PR body's own disclaimer), and the author's manual smoke
  list (moved window, floating/re-docked splitter drags, non-100% DPI)
  has not been run against the detached lane.

## #194 — VRR-aware frame pacing + VSync controls (merged as draft)
- (Merge note: `app/src/Host.h` carried the same literal-backslash-n
  generation artifact as the setup wizard — the `vrr` member was
  swallowed by the previous line's comment and PakAppArgs/PakApp failed
  C2039; fixed in `2a68dd34`.)
- Hardware validation NOT run: VRR cap behavior (refresh-detect, the
  2-FPS margin, mode-change updates) needs a real VRR-capable monitor
  with matching OS/driver settings, paired with `--vsync on` — see
  docs/vrr_frame_pacing.md. CPU-only cap-selection tests pass.
- Merged as a draft with CI pending; post-fix master runs must confirm
  both platforms (the breakage above would have failed them).

## #183 — [Audit 02] GPU scene record readiness
- Author note: "Tests were added but not executed here" (integrator-owned
  validation). Done post-merge: full build + 107/107 ctest green
  (`a06a7bec` era).

## #185 — [Audit 04] WorldPartition provider contracts
- Same author note; same integrator validation (green post-merge runs).

## #187 — [Audit 06] per-world editor session state (recovery/selection)
- Still open (author checklist): validate save/revert/close/failed-open
  paths and resize on the actual editor — source-level review only, no
  native/GPU editor session was run.
- (Merge note: the branch conflicted with #188's test tail in
  test_prefab_live_sync.cpp; resolved as the union of the
  LegacyIdentityCandidates and RestoreSelection coverage.)

## #198 — opt-in programmable MSAA 2x HDR resolve (merged uncompiled)
- The PR's own gate said "not GPU-validated or locally compiled. Do not
  merge until build, DXC shader compilation, validation layers and
  parity checks pass" — merged on owner request anyway.
- (Merge note: two compile breaks fixed in `a06a7bec` — a duplicated
  Msaa2xCustom case label in the AA switch and a nonexistent readFile()
  call in MsaaCustomResolve::Ensure, now the shaders::Read pattern.)
- Post-merge validation: build + DXC + 107/107 ctest green; the
  sponza AA A/B (msaa2x vs msaa2xcustom, benchmarks/msaa_ab.json)
  captured headlessly. **A second defect was found and fixed by exactly
  that gate (`7c611a0d`)**: ApplyHeadlessPostfxOverrides' AA switch
  lacked the Msaa2xCustom case, so scene seeds silently reset the mode
  to Off — the first A/B capture was pixel-identical to AA off. After
  the fix the custom resolve engages at near-bit-exact parity with the
  hardware average resolve (mean 0.001, max 1.0, 0.37% differing).
- **Validation-layer session DONE (2026-11-05)**: App + msaa2xcustom +
  sponza headless bench with the engine's validation layers on — exit 0,
  zero VUID/validation errors, capture produced. Remaining: the
  silhouette/coverage EYEBALL (the A/B captures exist under
  out/msaa-ab*).

## #191 — [Audit 10] WorldRenderer decomposition (partial, config + descriptors)
- Author STATUS: "frame-pass preset policy and pass-descriptor
  configuration are extracted; **orchestration extraction, native
  tests, and GPU parity remain integrator follow-ups.**"
- Integrator validation done post-merge: full build + 107/107 ctest, and
  a BIT-EXACT behavior-preservation proof — the MSAA A/B captures are
  pixel-identical pre/post decomposition (0.000 delta both modes; the
  custom-vs-hardware parity contract still holds at mean 0.001).
- (Merge note: the earlier msaa_custom_resolve.h `program = {}` broke
  the LINUX CI leg only — the documented GCC/ShaderProgram brace
  landmine, MSVC accepts it; fixed in `84180b24` with the paren form +
  the WSL g++ syntax sweep now part of the pre-push ritual for engine
  headers.)
- Still open: the orchestration-extraction stages, and the AGENTS.md
  "god objects are INTENTIONAL" owner note stands — this lands as
  narrow-collaborator extraction, not a file split.

## #199 — GPU mesh-instance particles (merged with tests unrun)
- **Integrator validation DONE (2026-11-05)**: full build + DXC +
  107/107 ctest (the PR's own CPU regressions: mesh ABI, emitter
  compilation, schema compatibility, invalid bins, mixed budgets).
  (Merge note: the prototype-bounds loop indexed PrototypeTable with
  operator[] — fixed to the size()/at() pattern, `f3caa27e`.)
- Remaining: a GPU runtime-rendering smoke with AUTHORED mesh-particle
  content (no scene with mesh emitters exists in the Sponza release)
  and a perf benchmark once such content exists.
- Known v1 limitations (author-declared): diagnostic unlit draw path;
  material-aware PBR and a prototype registration UI are follow-ups.

## #201 — local-first multi-machine scenario correctness records
- **Single-machine validation DONE (2026-11-05)**: tools compile, the
  test_scenario_matrix suite passes, and an end-to-end local matrix run
  (sponza-atrium, snapshot mode) produced a `pass` record under
  out/scenario-matrix-records/.
- Found + pending: the example matrix's extensionless `exe` spelling
  fails on Windows (the perf harness's `[.exe]` tolerance is not
  inherited by the matrix tool) — see the easy-target list below.
- Remaining: real multi-machine GPU runs (needs other machines) and the
  author's follow-up (golden-sequence comparisons + cross-machine
  aggregation — blocked on a baseline policy decision).

## #204 — Unicode corruption guard (checker + CI + AGENTS protocol)
- (Merge note: the checker and its test BOTH carried the literal
  backslash-n generation artifact — the THIRD occurrence of that
  disease: the is_powershell assignment was swallowed into a comment
  (NameError) and two test methods merged into one broken line. Also
  the scan flagged its own fixtures and exited 1 on a clean tree,
  which would have kept the workflow permanently red. Fixed in
  `ea079324`.)
- **Reshaped per owner direction (`4a704ab9`)**: the verification is
  JUST A TEST now — `test_tracked_tree_is_clean` scans the whole
  tracked tree inside the unittest suite (one command = fixtures +
  enforcement), the CI workflow runs exactly that suite, and AGENTS.md
  carries a five-line pointer instead of the 28-line agent checklist
  (AGENTS.md itself is back in the CHECKED set, clean).

## #205 — contaminated-benchmark failure + CPU/GPU/RAM telemetry
- CPU-side validation: tools compile, the perf_harness suite passes.
- **Contamination guard validated LIVE (2026-11-05)**: two bench
  attempts on this dev box were REFUSED at preflight ("other
  3D/compute GPU processes >= 5%") — exactly the designed behavior
  while the GPU is busy. The telemetry RECORD itself needs a quiet GPU
  window on a real machine (the harness output + result.json shape are
  covered by the unit tests).

## Audit-series snapshot (historical; superseded by newer merges)
- #184 [Audit 03] double-precision transforms was docs-only/unstarted
  at this snapshot; confirm present status before scheduling.
- #191 [Audit 10] WorldRenderer configuration/descriptor decomposition
  **MERGED**; the remaining extraction is tracked in Current priorities.

## Legacy engineering backlog (migrated from `todo.txt`)

The following older audit notes, decisions, and deferred engineering work were
kept intact while consolidating tracking into this file. Some historical
"LANDED" status notes reflect their original audit context; recheck current
code before starting an item.

```text
TODO
====

(Proofread backlog — highest value first)

1. `pak.cpp`: TOC/blob `u64` overflow checks remain. `Payload` entry-provenance
   and the `ThreadPool(0)` hardware-concurrency edge case are fixed with
   regression coverage for copied and cross-reader entries.
2. `impl.cpp` barrier collection: `continue`-on-missing skips (assert+log
   instead); `%2` SDSM slots vs 3 flights (verify/convert to flight count).
3. Bindless: RHI pool-full returns an empty handle and deferred slot removal
   writes the nil descriptor (IMPLEMENTED; do not duplicate). If a caller
   still assumes registration succeeds, track that caller with a reproducer
   and its own failure-path test.
4. `AppFrameContext::gfxLodFilterable` (`std::function`, nullable): the inspected
   ForwardPlus prepass call is already null-guarded; remaining work is to
   avoid its per-frame `std::function` copy while preserving RenderGraph
   deferred-recording lifetime safety.
5. `RenderGraph::NewFrame` pool growth: free/reuse transients, don't
   `AddImage` per frame without free.


(Engine, landed 2026-11) Two-sided materials (CullMode::None): the
runtime honors the cooked Material::doubleSided flag —
MakePipelineStateForMaterial gains the flag (Cull None raster), the
lit FS family already flips the shading normal on !SV_IsFrontFace,
the GPU filter's per-triangle backface stage spares flagged draws
(DrawFlagBit_DoubleSided on the draw ring, both the indexed and mesh
legs), the F+ prepass/motion solid phases follow the material raster
per item (ensureSolidPipeline twins), the mesh-shader spans dispatch
the span material's raster, and the GPU-scene admission gate keeps
double-sided materials LEGACY-owned (its single Cull-Back command
list has no per-material split yet). The seed/remainder opaque depth
stays Cull Back by design (temporal-reuse depth: missing backface
depth only relaxes HZB occlusion — the conservative direction). Still
open from the original entry: the shadow-depth policy for two-sided
casters (opaque shadow legs stay Cull Front — thin-shell self-shadow
acne accepted; the masked shadow phase already follows the material
raster), and the importer's --strict doubleSided assert (if any
remains) should drop now that the flag is real. The meshlet cones
stay safe either way (facing-mixed -> degenerate -> keep); the
per-triangle homogeneous backface filter flag needs no change.

(Engine, standing decision) Skinned-mesh culling runs CONSERVATIVE by
default: the cone test and the HZB occlusion test are SKIPPED for skinned
draws/clusters (sphere + frustum + contribution only). The fit is verified
honest (TOURMALINE_SKINBOUNDS_DUMP's CPU-reference cross-check agreed
2000/2000) and ~42% of the knight's posed clusters degenerate their cones
anyway — but the fog evidence (a complete depth silhouette while Main
misses meshlets) pinned the visible-chunk drops on the lossy filter
stages, so skinned geometry stays off both until the residual dropper is
isolated (the shipped-alan-wake-2 precedent: cones rebuilt, culling
disabled). HZB skip for skinned has no lever yet — add one if the
occluder leg is ever exonerated. The SkinDump diagnostic stays until the
investigation fully closes (remove in the squash).

(Engine, standing decision) Skinned-mesh self-shadowing on thin
double-skin meshes (the knight's shield): the residual acne is GEOMETRIC,
not a bias bug — shadow depth renders with Cull Front, so on a THIN OPEN
shell (~2mm skins) the stored back skin sits 2mm behind the receiver skin
and grazing sun angles unbound the required detachment. RIDE WITH IT.
Content-side fixes: close the shell rim (solid edge strip) or widen the
skin gap beyond the bias budget (~>1 cm). Engine-side answer if it ever
matters: EVSM (leaks light through tiny overlaps natively).

(Editor, future) The editor's meshlet debug (F4 "Cone-cutoff heat") reads
its own cooked STATIC meshlets — bind-pose cones, no deformed source. The
engine's gfx cull chain rebuilds deformed cones on GPU (GfxSkinBounds +
the runtime GfxConeDebug overlay); the editor preview is the remaining
place a skinned mesh shows bind-pose cone data. Revisit if the editor
ever runs the skinning preview / the gfx filter chain.

(Engine, next-PR) PR07 — THE PLACEMENT SHADOW-VIEWS + OCCLUSION/LOD +
THE PERF/GOLDEN CONTRACT. PR01-PR06 left the chain MAIN-VIEW-ONLY and
FRUSTUM-ONLY: PlacementWorldRuntime records one cull chain + one draw
per tile (viewBudget defaults 1) and the cull verdict is the cooked
sphere-vs-frustum + species distance + constraint-alive
(placement_cull.hlsli; PLACEMENT_CULL_FRUSTUM) — no occlusion, no LOD,
no shadow views. Four scoped gaps, in dependency order:

  - Shadow-view cull policies: the per-(slot, view) machinery is
    ALREADY THERE (the vis array strides [slot * viewBudget + view],
    PlacementVisibleSet is per view, and placement_cull.cs takes
    (renderViews, renderViewIndex)) — what is missing is the POLICY +
    the wiring. Shadow cascades need placed geometry too but should NOT
    pay the main view's cull shape: (a) one shared conservative
    FRUSTUM-ONLY visible set recorded for the union of the shadow
    views (viewBudget 2: main + one shared shadow set), or (b)
    per-cascade sets (viewBudget 1 + cascadeCount). Decide with the
    per-pass timings from the perf scene below, then wire the shadow
    draws into the cascade views' command recording (the renderer's
    shadow-view list joins RecordCullChain).
  - HZB/LOD: every placed instance today draws its BASE proto mesh —
    no LOD tier, no occlusion rejection. Borrow the mesh side's halves:
    the HZB pass + its per-view occlusion walk, and World::SelectLodIndex
    (LOD sibling errors stay MESH-LOCAL — never bake a scene transform
    into the serialized error). Shape: a placement-tier LOD per proto
    (selection needs the instance's world scale + the VIEW's distance —
    a per-view distance band picking the tier in the cull/build pass)
    and OPTIONALLY one HZB sample against the placement sphere.
    A/B both on the perf scene before either becomes load-bearing —
    the skinned-mesh lesson says prove the occluder leg exoneration
    FIRST, pin with a lever, ship conservative by default.
  - Perf scenes: a placement-heavy bench target under the --bench +
    TOURMALINE_CAPTURE contract with the per-pass timings
    (scatter/prefix/cull/drawbuild/draw) in the stderr table — the
    chain needs ONE scene it is tuned against, the role sponza played
    for the octree/volumetrics A/B matrix.
  - Golden captures: the capture + diff protocol as the placement
    regression gate — a golden per PIN-MATRIX (the TOURMALINE_* pin
    set -> one screenshot, re-captured on shader/runtime changes),
    compared with the NOISE-FLOOR contract (identical-source runs
    differ ~11.5k-12k samples / sum ~15.0-15.6k / max ~20 at 4 px
    stride; any honest "unchanged" verdict must sit BELOW it).

(Engine, deferred) Forward+ hierarchical tile-light culling follow-ups
(TOURMALINE_FP_MASKS, default ON, validated: the invariant suite + a
byte-identical sponza A/B capture; under DS the F+ light leg stays
linear by design — the DS lists own the lights, the decal/probe/volume
legs still run):

  - GPU-side phase-1: the sort + DsBuildZBins + DsBuildTileMasks run on
    the CPU every frame (~0.15 ms at 96 lights / 1080p). If heavy-dynamic
    scenes push that past ~0.5 ms, move the zBin/mask BUILD to compute
    (the paper does phase 1 on GPU; the light sort itself can stay
    CPU-side — the builder order is the zBin index space).
  - Occupancy batching: forwardplus.cs.hlsl still dispatches [1,1,1]
    workgroups. Batching 8x8 tiles per workgroup (64 lanes) is
    mechanical and should pay on the depth-preload + candidate walk;
    keep the [1,1,1] shape as the A/B reference.
  - Compact per-tile arena lists: deliberately NOT ported — the
    fixed-stride rows with count-gated consumers ARE the guide's
    "fixed capacity first version". Revisit only if a profile pins
    list-read bandwidth in the lit body.
  - DS-off caveat: m_dsEnabled defaults TRUE, so the masks pay on the
    DS-off path (H toggle / TOURMALINE_DS=0) until DS flips default-off.

(Entity model, next) THE PER-DRAW PALETTE TABLE — one rendered POSE per
cluster today (World::Update flushes the FIRST animator per target
cluster; every animator's STATE is already independent + exact). The
renderer generalization: a palette per DRAW, not per cluster — the
skinning pass grows a palette table (per-entity ranges keyed by draw),
SkinPush gains the per-draw palette index, and GFX_DRAW_SKINNED fetches
its own palette. Unblocks N knight entities sharing one cluster with
independent poses. See docs/entities_and_animators.md (v1 limits).

(Entity model, next) THE ASSET-MANAGER SURFACE — the typed-key MESH lane
is LANDED (AssetManager::LoadMesh over the project MeshKeys +
SpawnMesh(handle)); the remaining halves:

  - the AnimationClipKey + SkeletonKey CATALOG BUCKETS (0x5xxx ranges:
    .anim classification in recipes, the asset-db kind, the bucket
    emission, the [ids] rows — the .anim blobs already embed as
    Texture-kind at VFS paths so ReadAsset serves the text;
    LoadTourAnimText parses). Clips today pass as loaded
    touranim::Clip values.
  - one skeleton per cluster (the importer's first-skin-wins contract)
    — a mesh-keyed skeleton table is the deeper unblock for
    multi-character clusters.

(Audio, future) Spatial audio v1 scope upgrades: cones/occlusion,
emitter orientation (nodes are omnidirectional today), compressed +
streaming formats (WAV/SDL only), more than the first autoplay slot,
and the audio layer's per-process pak-image cost note (the shared
apphost->game runtime seam — RunPakApp handing its preloaded backends
to the AudioRuntime's ProjectRuntime).

(Namespace/RHI boundary audit, REMAINING — the stages LANDED so far
live on feature/namespace-rhi-boundary; work in order:) THE tour::/
smvk:: SPLIT. TARGET: tour:: = the public engine API (apps, scenes,
assets, camera, world, audio, gi, placement, mem, profiler); smvk:: =
the RHI ONLY; smvk::detail::vulkan = the private impl. Remaining:

  4. THE PRIMARY MIGRATION (engine-owned definitions OUT of smvk:: ->
     tour::: App/app.h, App/world.h, App/world_page.h -> tour::(scene);
     Asset/pak.h + Asset/tour.h's smvk::tour -> tour::asset;
     smvk::audio/gi/placement/mem/profiler -> tour::*) — compat
     using-aliases keep the tree compiling; retire as call sites
     migrate. The giants' order: placement (13 headers, same shape
     as gi), the global-namespace cleanup (NodeId/scene tables/
     payloads/Camera/Input -> tour::(scene)), App/world/cluster+
     pak+tour.h.
      LANDED (finding-3 declaration moves, each with its R7 compat
      record): the engine shader library (Utils/shader_library.h +
      src/Utils/shader_library.cpp) -> tour::shaders, alias
      smvk::shaders; the geometry streaming policy layer
      (Renderer/geometry_streamer.h) -> tour, per-name aliases (the
      block is std-only — the cleanest move); the texture streaming
      family (Renderer/texture_streamer.h + .cpp) -> tour, RHI types
      spelled smvk::-qualified, no broad import; mesh.h's material data
      model trio (MaterialValues/ShadingModel/AlphaMode) -> tour with
      smvk re-exports; the gfx cull/filter family
      (Renderer/gfx_types.h + gfx_types.cpp) -> tour::gfx, namespace
      alias smvk::gfx, the header FULLY QUALIFIED after the broad-import
      form's transitive lookup proved ambiguous (tour::gfx::Cluster vs
      tour::Cluster for using-namespace-gfx consumers — the recorded
      lesson: qualify in headers, TU-local using-directives in .cpps).
      LANDED (the two giants): (a) mesh.h's whole renderer DATA MODEL
      -> tour:: (Material/StaticMesh/MeshData/MeshVertex,
      the packed-vertex + terrain/skin streams, ShaderLod*,
      MaterialCreateInfo, the material flags/word helpers — 35 smvk
      re-export rows; mesh.cpp follows) — the vertex-INPUT contract
      (VertexLayoutId + the layout constants + GetVertexLayoutDesc,
      defined against smvk.h's VertexLayoutDesc and consumed by the
      Vulkan backend) deliberately STAYS smvk::; the three cross-file
      `struct MeshData;` fwd decls (meshlet.h/lightmap.h/
      gfx_types.h) became using-declarations so they cannot collide
      with mesh.h's compat block. (b) THE GLOBAL-NAMESPACE CLEANUP IS
      COMPLETE: bvh.h -> tour + the global bridge, dxc_integration.h
      -> tour::dxc + bridge, and the stale GLOBAL `struct Scene;` fwd
      decls in tour.h/touranim.h (a ::Scene DISTINCT from
      tour::scene::Scene — a C2874 landmine against scene.h's global
      alias) are gone; NO engine type is declared at global scope
      anymore (NodeId/scene tables/payloads/Camera/Input/BVH/DXC all
      live in tour::(scene|dxc|...), bridged by the audited global
      re-export rows). R9 gates it: new global declarations fail
      outright, the bridges are shrink-only per-file counts.
      NEXT in the same shape: placement's 13 headers + the remaining
      smvk::-owned asset family (pak_pager, appmanifest, vfs, the
      node schemas) — the placement headers already carry their
      compat blocks; finishing is call-site spelling + alias
      retirement.
  5. P0 INTERFACE REDESIGNS (the real boundary work):
     - smvk::App exposes GetResourceManager/GetSwapchain/
       GetRendergraph + stores RHI members -> tour::App owns the app;
       the concrete rendering context moves behind an impl/bridge.
     - engine::ElementFrame carries smvk::Framebuffer*/Extent2D ->
       a tour::RenderFrame hiding swapchain + command ownership.
     - GfxRenderer publicly inherits smvk::IFrameRenderer + exposes
       shader programs/handles; WorldRenderer.h ~4000 lines ->
       a compact public renderer API vs private pass state.
     - engine/core.h: the umbrella header - split it.
     Whole-tree sequence note: impl.cpp's App::Initialize BOOTS the
     whole renderer — moving that behind a bridge is a rearchitecture
     of the 14k-line backend file, sequenced first among these.
  6. P1s: WorldField's smvk::Format/ImageHandle/ImageRegion3D
     exposure; dlss.cpp's direct VkFormat/VkImage/
     VkPhysicalDevice use (Streamline adaptation -> a backend file);
     RHI's SetImageViewVkView opaque-pointer API + swapchain
     GetImpl()/GetVulkanOpaque() -> internal backend accessors.
  7. Downstream: Host.h's callback mixes smvk::App/World +
     engine::WorldRenderer; editor_app.h includes everything;
     01_triangle is a DELIBERATE low-level RHI sample (opt in
     explicitly); 04_project_game should demonstrate the
     engine-only surface.
     LANDED (the finding-7 consumer migration, app + editor): the
     audit-named sites + the whole migratable surface moved to
     canonical spellings - Host.h's extraElement callback
     (tour::App/tour::World*), ProjectScenes' signatures (the
     smvk::Cluster fwd decl that would collide with tour.h's compat
     using-decl is gone; clusterLoader takes tour::World/
     tour::Cluster/tour::asset::PakReader), editor_app.h's
     EditorApp base (tour::App), PakApp's LOD-page-source install
     (tour::SetLodPageSource), AudioRuntime/AssetStore/
     AssetManager/PakWorldLoader (tour::World/Cluster/
     TextureStreamer/mem), the smvk::shaders -> tour::shaders call
     sites (DeployCheck, main, matball, editor_render, editor main),
     and the editor TUs' Cluster/World/mem spellings (~130 sites).
     Remaining downstream: the engine-internal TUs (WorldRenderer/
     impl.cpp spellings retire with the 8.5 interface redesigns);
     tools + samples + tests keep the alias spellings until their
     own passes; 01_triangle stays DELIBERATE.
  8. Deep follow-ups (block only on real need): the three-target
     build split (tour_engine + smvk_rhi + smvk_vulkan — blocked on
     impl.cpp's App coupling), the null/mock backend test, the
     AST SIGNATURE-WALKING namespace scanner (the compile-level CI
     battery is R1-R9 + header smoke: R6/R7/R8/R9 LANDED as the
     baseline-ratchet form - R6 is now ABSOLUTE (the remaining-changes
     item 1 landed: ZERO broad using-namespace-
     ::smvk imports in public headers; the last ten removed with their
     RHI names qualified - the impl TUs that still spell them
     unqualified carry the documented TU-local using-directive
     (impl.cpp, pak.cpp, mesh.cpp, gfx_types.cpp) and the R6 baseline
     is EMPTY, any new public-header import fails outright. Recorded
     lesson: placement_pass.h silently leaned on placement_terrain.h's
     directive through the shared enclosing namespace), R7 confines the
     smvk::-compat re-export blocks to the audited per-file counts,
     R8 freezes the RHI implementation-state exposure shapes
     (App's getters/LinearPtr members, ElementFrame's Framebuffer*,
     gfx::State, the raw RHI pointer types), R9 gates the GLOBAL
     namespace (new global engine-type declarations fail outright;
     the global re-export bridges: input.h/scene.h/scene_tables.h/
     scene_payloads.h/scene_node_id.h/camera.h/envzones.h/bvh.h/
     dxc_integration.h, shrink-only counts), and R2/R4/R5 now see
     QUOTED include paths while R5 walks past Renderer/. Every
     baseline is exact BOTH ways: growth AND silent staling fail
     (retiring compat surface requires deleting its baseline row in
     the same commit). What still needs the AST walker: signature-
     walking exported-API analysis (fields/params/returns/inheritance
     of RHI types beyond R8's regex vocabulary; the declaration-level
     finding-3 work above is DONE by hand), and the bridge-call-site
     retirement (mechanical, endless, opportunistic).

(Content architecture, LANDED + the deferred tail — the content-session
branch) The consolidated content architecture landed: tour::asset::
ContentRegistry (the ONE resolution authority — id and path forms
converge), ProjectRuntime as the SESSION over it, per-pak "#ids"
identity tables (the build appends them post-cook), the multi-pak/
--scene .tapp-free lanes, the overlay no longer a content source on
any runtime path, app::RunGame (the run<Game> boundary, the FATAL
compiled-catalog gate, composed element lists), pakIndex gone from
the catalog (identity is id+kind+path), and appmanifest 2 (the .tapp
is a six-line RELEASE POINTER: entry + [paks]; the [ids] mirror died
loudly). DEFERRED, deliberately:

1. The SHADER LIBRARY keeps its own OverlayVfs (a protected-domain
   decision: the dev override tree + engine-shaders.pak + MountPak mod
   packages, precedence -20..0 — shader paths never collide with the
   catalog's resolution domain, so the overlay is not competing with
   the registry's authority. Migrating it onto the provider mechanism
   wants a session available at engine-init time; block on real need).
2. MeshPlanRef still keys by MOUNT INDEX (project_plans.h's pakIndex
   → the manifest's [paks] order). It is a PRIVATE contract, validated
   fail-closed (AttachCompiledPlans folds the deployed layouts; a
   count or fold mismatch is a loud abort, never a dynamic fallback) —
   the compiled plans never claimed to be identity. The
   provider-relative hint shape (resolve the provider first, validate
   kind + layout, then the direct slot) is the follow-up if modded
   content ever needs to invalidate plans without recompiling.
3. LIVE MOD TOGGLING: providers toggle by name with generation bumps
   (between-launches semantics; loaded resources never mutate), but
   the coordinator that applies a toggle to a LIVE scene at a safe
   boundary (scene replacement, in-use resource reloads) is not built
   — the ownership registry (ProjectScenes) + the provider generation
   are the machinery that would drive it.
4. INSTALLER-LEVEL RELEASE MANAGEMENT: appmanifest 2 IS the atomic
   pointer to a complete generation (entry + [paks], written last,
   renamed over atomically) — the release-root/pointer-file
   indirection (an installer's current-release directory or an atomic
   pointer file) composes on top of exactly that shape when
   multi-generation deployments need it.

Standing pre-merge gate for the branch: the golden/dev-GPU pass
(bistro/sponza captures + the sample's visual launch) — the headless
suite + the live smokes on the dev machine covered everything else.
```

## 2026-11-06 — latest 30 master commits audit (through `011bb351`)

Scope: the 30 most recent commits on `master`, from `021ed9169` through
`011bb351`. The checklist below reconciles newly merged work with the
open gates in PRs #227, #231, #232 and #234. **Merged does not imply
complete, and a test added does not imply a test executed.** Existing
long-term work elsewhere in this TODO is not duplicated here.

### Renderer — #234 / `bd83e1ed` (OPEN: distant-view sky-only output)

- [x] Harden the filtered-index ring bounds check against unsigned wrap;
  add distinct gated/empty/overflow/allocated batch diagnostics and
  document reproduction and the audit decision tree.
- [ ] Reproduce near and far packed-grid views on Vulkan hardware; read
  **all** indirect commands and outcome counters *after synchronized
  filter completion* for the same frame/slice. Distinguish triangle
  rejection, gating, overflow and stale/partial readback before changing
  clip math. See `docs/renderer/gfxfilter_far_view_investigation.md`.
- [ ] Fix the confirmed cause of sky-only distant views; validate both
  mesh-shader and `TOURMALINE_MESH=0` indexed rendering against actual
  output. The earlier claim that all near-view indexed commands are
  zero was based on incomplete readback and is **not proven**.
- [ ] Remove temporary per-batch atomics/readbacks once diagnosed and
  rerun *visually valid* grid/grid32 performance captures. Existing
  far-view 79.9/95.6/320 ms readings are sky-plus-sliver, not valid
  full-scene comparisons. Separately address the 4,096-draw cap with
  the instancing work tracked by #224.
- [ ] Audit the compute filter's static-position versus deformed/skinned
  vertex-position mismatch before claiming skinned-path parity.
- [ ] Run native build, shader compilation, and GPU/validation testing;
  none was claimed by #234.

### Map-authoring and tile streaming — #231 (PARTIAL; epochs 2–7 open)

- [x] Add authored Map IDs/transforms, map text/MTL2 codecs, SMP8
  map/persistent pages, TOC discovery, cooker and `.tourrecipe` map
  packaging, renderer interest, synchronous ProjectScenes bridge and
  headless map/provider tests. The later fixes correct a map-test
  newline escape and a required forward declaration.
- [ ] Cook, serialize and consume reusable static mesh BVHs, including
  conservative LOD/cross-cell bounds and deterministic recook coverage.
- [ ] Replace the synchronous, Cluster-backed ProjectScenes tile bridge
  with production cooked-scene dependency loading, asynchronous
  IO/decode, budgeted publication, retry/hysteresis and GPU-fence-safe
  retirement; validate shared assets across tiles/paks.
- [ ] Deliver GPU-scene deltas and tile-local spatial traversal instead
  of whole-scene draw-item scans; validate multiple views, skinning,
  LODs, shadows, the packed-grid draw cap and the large-grid performance
  target. Coordinate with #224.
- [ ] Add automatic apphost Map discovery/selection, Map editing UI,
  full cutover/removal of legacy cluster paths and end-to-end tests.
  See `docs/world_tile_streaming_epochs.md` and
  `docs/map_streaming_integrator.md`.
- [ ] Run the prescribed build/CTest matrix and real Map cook,
  reload, corrupt-page, rapid-movement and GPU lifetime tests; the
  author did not report running those integration gates.

### World-owned direct scene instances — #232 (PARTIAL, not Cluster-free)

- [x] Introduce independently leased asset backing, direct
  generational World scene-node instances, single-active-Map guards,
  source resource remapping, incremental mesh/material render-item
  insertion/retirement, and focused headless tests. Later commits
  harden invalid hierarchy/transform handling and resource cleanup.
- [ ] Populate World resource records from independent page-backed
  asset pools rather than existing Cluster-owned location entries.
  Supply the cooked-scene loader and runtime resource/GPU residency
  provider needed to switch the production map bridge.
- [ ] Publish non-render component lifetime/bindings (animation,
  audio, physics, GI/schema) and implement bake/lightmap/LOD parity,
  direct GPU scene updates, static BVH reuse and safe delayed releases.
- [ ] Finish the legacy-Cluster coexistence/cutover, including
  incremental Cluster append/remove, entity ownership and eventual
  dynamic-Cluster retirement; do not remove fail-closed protections
  before the replacement is ready. See
  `docs/incremental_world_scene_instances.md`.
- [ ] Run the documented native build, `world_scene_instance_tests`,
  related CTests, sanitizers and integration/GPU lifetime checks.
  Tests are added and registered, but the author did not execute them.

### Cooked terrain+object height envelope — #227 (CODE LANDED; GPU gate OPEN)

- [x] Cook maximum-height terrain/placed-static-mesh tiles and the
  packed cross-tile hierarchy; load/upload the R16 hierarchy and
  implement coarse-to-fine directional terrain shadow traversal with
  old-pak fallback. Add `TerrainOcclusionTests` source and wiring.
- [ ] Compile PakLib/Pak and terrain HLSL on Linux and Windows; run
  `TerrainOcclusionTests` and end-to-end terrain-only/placed-mesh
  cooking with verification, rotated transforms and cross-tile cases.
- [ ] GPU-compare old-pak fallback, hierarchy shadows, seams, low sun,
  silhouette/over-shadowing and under-roof views; profile fragment
  cost. Current 4m height-column reduction can over-shadow and
  texel-center mesh rasterization can miss subtexel geometry.
- [ ] Consider coverage-conservative voxelization or 1m leaf
  verification and horizon filtering if those visual limitations
  prove unacceptable; these are quality follow-ups, not claims that
  the landed 2.5D algorithm is broken.
  See `docs/cooked_world_height_envelope.md`.

Audit note: the remaining individual commits in this 30-commit window
are implementation, test, diagnostics and compilation fixes within
these four tracks. Their completed changes are represented by the
checked items above; they do not independently establish that the
still-unrun integration/GPU gates have passed.

## 2026-11-06 — latest 100 master commits audit (through `aa2ad7c883`)

Scope: `750cab9575` through `aa2ad7c883`, including the merged
30-commit audit PR #236. The 70 additional earlier commits mainly
establish Map/Scene identity, per-world tile isolation, SMP8 Map
packing, synchronous runtime streaming and shared direct-instance
groundwork (#231/#232). These features are already covered as landed
by the checklist above; **do not re-open them as TODOs**. The
`docs/world_tile_streaming_epochs.md` checklist was also reconciled
to distinguish landed standalone APIs from production cutover.

Additional **specific open acceptance gates** from the epoch roadmap
(not satisfied merely by the merged feature commits):

- [ ] Establish the Epoch-0 fixture/performance baseline: shared mesh
  across cells, skinned and decal/audio instances, nested prefab,
  tall cross-cell object, startup/resolve timings, CPU/GPU stages,
  upload bytes, page reads and memory; retain before/after records.
- [ ] Make tile residency predictive and measurable: add velocity
  prefetch, eviction hysteresis, dependency resolution, byte/IO/
  upload/memory budgets and telemetry. Existing request-count budget
  and priority ordering do not satisfy these limits.
- [ ] Prove that a host callback arriving after cancellation, tile
  retirement or a Map switch cannot resurrect old content, including
  the actual async worker/host integration. Generation-checked provider
  tickets are landed, but asynchronous end-to-end completion is not.
- [ ] Validate complete scene/tile spatial-record integrity: finalized
  transformed multi-LOD static bounds, tall/cross-cell ownership,
  deterministic cooked BVHs, invalid leaf references, finite
  transforms, endian/alignment/CRC checks and repeatable recooks.
  The existing MapTile placement codec tests are not BVH acceptance.
- [ ] Verify independent asset pins for borrowed texture/pak pages
  during unload, plus shared IDs across multiple tiles/paks and GPU
  flight-safe destruction; standalone `AssetResidency` lease tests do
  not establish production Cluster-free asset lifetimes.
- [ ] Complete standalone prefab authoring undo/reimport and Map
  editing with stable document identities separate from runtime
  generational node slots. Switching runtime Map IDs is already
  implemented in the bridge, but the editor cutover is not.

Detailed gates: `docs/world_tile_streaming_epochs.md`,
`docs/map_scene_world_architecture.md`, and
`docs/incremental_world_scene_instances.md`. This is a source/docs
audit; no native build, CTests, cooker integration or GPU session
was executed for the expanded review.
