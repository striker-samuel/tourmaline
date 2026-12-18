# GPU-driven transparent geometry: coarse tile/depth buckets

The current [sorted indirect path](gpu_scene_task_mesh_raster.md#sorted-transparency)
uses a stable full-key GPU sort with a CPU fallback. This proposal covers
approximate GPU ordering. Its historical baseline and rollout gates refer to
that work.

**Status: DESIGN PR / implementation and integrator validation pending.** No renderer code is changed by this document. The integrator must implement the stages, attach evidence and close the gates below before enabling the path. Proposed knobs and shader names are not existing APIs.

## Motivation and scope

The reported bistro-grid32 capture has ~2.6M static instances, ~350k transparent items (~64k called GPU-compatible, ~286k legacy) and ~60–65 ms Main CPU record time after accounting for the reported profiling denominator issue. These figures are supplied observations, not measurements performed for this PR. The reported ~107 ms accumulator must not be used as a normalized baseline.

Current master inspection:
- [WorldRenderer.cpp:12008–12041](../engine/src/Renderer/WorldRenderer.cpp#L12008-L12041): RecordMain collects both transparent lists, merges and sorts them.
- [WorldRenderer.cpp:14046–14104](../engine/src/Renderer/WorldRenderer.cpp#L14046-L14104): CollectGpuSceneTransparentDraws is still a CPU source walk, LOD-union frustum test, squared distance to node origin and stable sort. The name does NOT mean GPU indirect transparent submission. The current opaque work selector excludes this lane.
- [WorldRenderer.cpp:12145–12198](../engine/src/Renderer/WorldRenderer.cpp#L12145-L12198): per-item pipeline selection, push constants and indexed draws remain.
- [WorldRenderer.cpp:16189–16205](../engine/src/Renderer/WorldRenderer.cpp#L16189-L16205): admission already distinguishes compatible transparent sources from opaque ones.
- [GPU-scene geometry paths](gpu_scene_geometry_paths.md) documents the shared cull, work selection, prefix/scatter and indexed/task-mesh publishers.

The CPU walk is not a requirement of alpha blending. Move visibility, LOD, ordering, material selection and draw publication to GPU. Preserve hardware triangle rasterization, lighting, opaque depth test, and standard alpha compositing. Do not disturb the opaque or shadow paths. Use a single compatible transparent raster pipeline first; do not claim arbitrary-material support or exact per-pixel OIT.

Inspiration: Frostbite's *Every Strand Counts* (Taillandier/Valdes), and [Frostbitten Hair WebGPU](https://github.com/Scthe/frostbitten-hair-webgpu) demonstrate local depth binning for hair. This PR adapts depth buckets to hardware-rasterized triangles, not a port of its software rasterizer or early transmittance termination. [EA hair overview](https://www.ea.com/frostbite/news/frostbite-hair-rendering-and-simulation).

## Deliverables and staged rollout

1. **A — GPU global sorted control:** persistent transparent inputs, GPU cull/LOD/submesh resolution, exact GPU sort of the legacy squared-distance key plus stable identity, indexed indirect-count publication. Same shading/depth/blend semantics as supported legacy items. This control isolates removal of CPU work from changes in ordering.
2. **B — GPU global depth buckets (1 tile):** count/prefix/scatter, deterministic tie policy, no mandatory full radix sort on the fast path. Compare against A.
3. **C — coarse tiled depth buckets:** 4x4, 8x4 and 8x8, at most 64 screen tiles; test 32/64/128 depth buckets per tile (initial experiment 4x4, 64 buckets). Local depth ranges, conservative coverage, ordered per-tile indirect ranges and scissor.
4. **D — optional quality refinement:** per-bin depth refinement or meshlet granularity, only if captured quality or performance justifies it. Separate commit/knob; not a prerequisite for C. Task/mesh ordered transparency and true OIT are separate follow-ups.

Proposed opt-in controls: TOURMALINE_TRANSPARENCY=direct|gpu_sorted|gpu_bucket|gpu_tiled (default direct), TOURMALINE_TRANSPARENT_TILES=16|32|64, TOURMALINE_TRANSPARENT_DEPTH_BINS=32|64|128. Integrate with RunConfig and existing benchmark scenario/replay conventions, log requested and actual modes and rejection reason. Invalid settings fail clearly or select direct with an explicit reason. No default change in this PR. Keep stages independently bisectable.

## Architecture / implementation contract

### 1. Ownership, input and culling

Extend the existing GPU-scene ownership/admission and persistent source tables; do not create a second scene graph or walk hierarchy every frame. Reuse transforms, generational IDs, resident geometry, material tables, conservative bounds, current view and work-select logic. Transparent work is a distinct stream and must not enter opaque/alpha-MASK or shadow consumers accidentally. Preserve temporal identity and LOD streaming contracts.

A source is (stable source ID, generation, node/instance, mesh, material); output is a visible work item with selected resident LOD, submesh/surface, bounds, geometry offsets and resolved bindless material. Preserve the legacy base/selected-LOD union cull and material overrides; fail open for unknown bounds, never reject a potentially visible source solely because its projected bounds are invalid. Use view-relative coordinates for large-world precision. Initial implementation uses conservative frustum culling only; optional opaque HZB rejection requires separate conservative current-frame proof. Transparent surfaces are not opaque occluders.

The existing ~64k compatible sources are a starting point, not the target. Audit why the reported ~286k remaining sources are legacy; expand supported static alpha-BLEND cases using persistent registration, not a per-frame CPU bridge. Report the breakdown (geometry, state, shading, LOD, residency, skinning, other). A mode that leaves the expensive Bistro walk running is NOT a successful implementation.

### 2. State and ordering: hard requirement

Ordinary source-over alpha blending is not commutative. Do not group overlapping items by material, cull mode, mesh backend or PSO before depth. Use a single indexed vertex/pixel pipeline, shared geometry bindings, bindless material lookup and per-work identity via firstInstance; preserve existing material parameters and alpha convention. If one compatible pipeline can express backface behavior (e.g. no hardware cull + audited front-face test), validate coverage and shading against legacy. Do not silently drop double-sided or backface semantics.

For initial release, admission is whole transparent compositing domain (view/layer): if unsupported overlapping materials or geometry cannot be represented, keep the ENTIRE domain in the existing sorted legacy path. Separate explicitly noninteracting layers only with a documented compositing contract. Never draw the GPU subset then the legacy subset merely because each is sorted. Device-generated commands for ordered PSO transitions are a future optional extension, not a dependency. Dithered transparency, refraction/scene-color reads, custom/project shaders, shader-LOD variants, special blend modes, skinned/nonresident geometry, debug views, MSAA modes and other incompatible cases retain the direct path until parity and admission are proven. Preserve hide-transparent behavior and secondary pane/depth/SSR consumers; inventory these consumers and do not claim Main speedup as whole-frame speedup if another pass repeats the walk.

Choose legacy squared distance from node origin for A to match the existing reference. Preserve surface order within a source and specify a stable ID tie-break, including across source families (existing legacy std::sort equal-key ordering is not a defined cross-path contract). For B/C use positive view-space depth, far-to-near traversal, with conservative min/max bounds and local range normalization. Document and test the difference from radial distance. Hardware source-over stays back-to-front, depth test on, depth writes off, same blend factors and attachments as direct. No relaxed raster order. See [Vulkan primitive order](https://docs.vulkan.org/spec/latest/chapters/drawing.html) and [rasterization order](https://docs.vulkan.org/spec/latest/chapters/primsrast.html). Indexed indirect command sequence is the ordering authority; do not assume arbitrary task/mesh dispatch reordering is safe.

### 3. Tile and depth bucketing

Use fixed half-open disjoint integer pixel rectangles from the actual render extent: x0=floor(i*W/Nx), x1=floor((i+1)*W/Nx), likewise y. 4x4 / 8x4 / 8x8 configurations; clamp or disable impossible grids for very small extents. Use identical viewport, projection, jitter, sample positions and depth attachment for all tiles; only scissor changes. Clip bounds conservatively against near plane, guard w<=0, NaN/Inf, camera inside bounds and offscreen geometry. If projection is uncertain, assign all potentially affected tiles, not zero tiles. Include raster/MSAA conservative expansion where needed. Each visible work item is referenced exactly once per overlapped tile; no fragment can contribute twice at a tile boundary.

Pass graph (proposed, reuse existing scan/compaction kernels when appropriate):

    persistent transparent source stream
      -> cull / select resident LOD and surface work
      -> bounds + tile overlap + tile-local min/max depth reduction
      -> clear / count tile-depth bins
      -> exclusive prefix (per tile, including sentinel)
      -> scatter work references to ordered bin ranges
      -> optional deterministic intra-bin refinement
      -> build indexed commands and per-tile indirect counts
      -> Main: viewport once, scissor + indirect draw per tile, restore scissor

For tile t, compute positive view-depth near/far from finite conservative bounds using parallel reductions; do not normalize device reversed-Z as linear depth. Use a documented representative depth per work/tile (initial center-depth clamp; candidate tile-dependent estimate based on clipped geometry/bounds). For near==far assign a fixed bucket. Clamp normalized value into [0,B-1], invert bucket order so bin 0 is farthest. binID = t*B + farToNearBin. Count/scan/scatter is O(E+T*B) where E=sum overlapped tiles for all work records; no claim that total work decreases with more tiles. 64x64=4096 counters (16 KiB per uint32 counter array; scans and other buffers are additional).

Do not advertise tile-local ordering improvements if all tiles use the same center key; local ranges improve quantization, but a tile-dependent representative or finer geometry is needed to change relative order. Intersections and long slanted surfaces can still require per-fragment sorting. This is approximate ordered transparency, not exact OIT. Track depth bucket occupancy and intra-bin depth span.

Atomic append alone makes ordering inside a bucket nondeterministic. Use stable count/scan/scatter (e.g. deterministic block histograms and stable per-bin ranks) or a bounded local stable refinement with an explicit tie key; do not use racing atomics as the final ordering authority. Implement and measure contention/memory of the selected variant rather than allocate unbounded per-group histograms. Preserve deterministic same-frame order for static scenes; if refinement is required for correctness, it is not optional for that content.

### 4. Indirect ABI, capacity and overflow

Use VkDrawIndexedIndirectCommand-compatible 20-byte rows (static_assert layout), firstInstance references the stable work record or explicit remap, instanceCount=1, correct firstIndex/vertexOffset/indexCount for the resident surface. The draw count is published on GPU. No host readback/wait to discover visibility or offsets. A single packed list does NOT permit the CPU to use GPU-computed offsets in vkCmdDrawIndexedIndirectCount: its command-buffer offset is a host-recorded value. First implementation uses fixed-address per-tile command arenas and fixed-address count slots; count/scan/scatter can use dense scratch independently. Size arenas with checked 64-bit arithmetic, device limits, per-view/per-flight ownership and a documented VRAM budget. Do not allocate 64 full-world command buffers as the default strategy. Split fixed regions into legal maxDrawIndirectCount chunks if necessary; verify multiDrawIndirect/drawIndirectCount/drawIndirectFirstInstance support, stride and buffer usage. For global mode use one fixed arena; if features unavailable, choose legacy before submission.

Preflight hard admission bounds (work expansion, surface count, global fallback capacity, device limits). If a tiled arena cannot hold its actual count, set a frame-level overflow flag BEFORE any tile commands are consumed. Build a full globally sorted GPU fallback in a separately reserved fixed-address arena for that frame, e.g. GPU-conditional indirect dispatch; publish every tile draw count as zero and the global fallback count as live. On a normal frame the global fallback count is zero. Record both bounded tile calls and global fallback call; restore full viewport/scissor for fallback. No partial tile rendering plus fallback, silent clamping, dropped work, duplicate work or asynchronous next-frame fix. If a valid same-frame GPU fallback cannot be guaranteed, use a proven conservative admission bound to select direct for the whole domain before recording; do not discover overflow after selecting a path with no recovery. Global fallback itself must be sized for the admitted worst case; test forced overflow, exact cap and cap+1. Report allocation, peak usage, required vs published entries, overflow count and fallback reasons. Future compact-offset publication via DGC can be explored separately.

Memory example (illustrative, not a budget): 350k work rows at 1.3 tile references per row = 455k entries, 3.47 MiB for 8-byte key/index records and 8.68 MiB for 20-byte live command rows, excluding reserved arena slack, fallback commands, scans, sorting, per-flight copies and other resources. Report allocated bytes, not just live entries. Initial experimental budget: <=128 MiB extra allocated per active view/flight on Bistro unless owner explicitly approves measured need. Never resize in a way that invalidates in-flight BDA.

### 5. Rendergraph / barriers / ownership

Place producers in the rendergraph before Main; reuse established GPU-scene barriers and graph dependency contracts. Declare transfer/clear -> compute, compute write -> compute read/write, compute write -> DRAW_INDIRECT/INDIRECT_COMMAND_READ for commands/counts, and compute write -> actual vertex/fragment SHADER_READ for payload/material/identity. Index/vertex uploads need their own publication edges. GPU-generated dispatch arguments also require indirect dependencies. BDA-only resources need explicit publication audit even if Vulkan validation is clean. No CPU readback or device idle on the steady-state path; debug readback only from completed flights. Reset counters and sentinels each frame/view, including zero-work frames. Maintain lifetime/generation validation for streamed or evicted meshes, view/flight isolation, camera cuts, resize and mode transitions. Restore scissor/pipeline/viewport assumptions for subsequent debug and downstream passes. Do not change global barriers for unrelated passes.

## Source seams (inspect before editing)

- engine/src/Renderer/WorldRenderer.cpp and engine/include/Engine/Renderer/WorldRenderer.h: admission, persistent source sync, RecordGpuSceneCullChain or sibling transparent producer, RecordMain consumer, pane/depth paths and stats.
- engine/include/Engine/Renderer/gpu_scene*.h and engine/shaders/gpu_scene*.hlsli: existing work/geometry ABI, readiness, residency, prefix, indirect builder.
- Proposed shaders: gpu_scene_transparent_select, _bounds, _bin_count, _bin_scan, _bin_scatter, _build (and control sort/refinement); reuse existing kernels if ABI fits.
- Existing Vulkan command-buffer wrapper: indexed indirect count, scissor, device limits; add narrowly scoped capability only if missing.
- RunConfig / benchmark catalog, docs/gpu_scene_geometry_paths.md, relevant native CPU validation tests plus GPU parity diagnostics. Respect AGENTS.md; keep WorldRenderer.cpp intact, no unrelated refactor or cook format change.

## Integrator validation: mandatory correctness gates

All unchecked until evidence attached. Test on a real GPU, with validation/synchronization enabled for correctness, disabled for timed runs.

- [ ] Build C++ and shaders in supported configurations; run existing GPU scene/world readiness, ownership, work-prefix, indirect, rendergraph and text integrity tests. Add a CPU oracle for rectangle partition, near/far quantization, prefix/scatter, stable tie, command generation and overflow policy. Run python -m unittest discover -s tests -p "test_text_integrity.py" -v and python -m unittest discover -s tools/tests -v.
- [ ] Compare A vs direct on supported deterministic scenes with same visible ID multiset, LOD/submesh, geometry offsets, material identity, command fields and depth order for unique keys. Compare B/C vs a CPU oracle implementing the same bin/tile rules: exact per-tile reference sets, count/prefix sentinel, bucket membership/order, no duplicates/missing references, exact indirect counts and valid remaps. Include zero-count and equal-depth ties.
- [ ] Coverage stress: 0/1/63/64/65 and 255/256/257 work entries; max work, surface expansion, forced overflow, cap+1; empty and saturated tiles; giant screen-filling geometry, near-plane crossing, camera inside bounds, behind-camera, thin slivers, tile edges/corners, odd and non-power-of-two extents, viewport resize, MSAA if supported. Validate every expected sample exactly once, no tile seams. Check full-frame fallback and subsequent empty frame reset.
- [ ] Blend oracle: isolated translucent quads with different colors/opacities, known back-to-front Porter-Duff source-over result, 2/4/16 overlapping layers, opaque occlusion, alpha near 0 and 1, equal depth, long slanted/intersecting triangles, camera motion across bucket boundaries. Verify no blend-state/material reorder and no mixed legacy/GPU double-render or missing sources. For exact/order-preserving tests use decoded 8-bit output tolerance <=1 code value/channel (or justified format-specific FP tolerance) and exact opaque depth/coverage; deterministic scenes repeat identically. Compare A to direct (tie caveat documented); B/C to A and an independent per-pixel sorted reference on synthetic fixtures, not to legacy as an exact OIT oracle.
- [ ] Approximate quality gate (proposed, freeze before timing): capture deterministic HDR pre-tonemap and LDR final output; report MAE, p95/p99 per-pixel max-channel error and changed pixel percentage on a transparent-region mask (not whole image). On nonintersecting Bistro representative views require masked LDR mean absolute error <=1/255 and p99 <=4/255 vs A, plus no visible new seams or popping in camera sequences. On deliberately intersecting stress fixtures report error vs per-pixel reference and compare to A; no new missing coverage, catastrophic inversions or temporal flicker, manual integrator review of heatmaps required. If a mode fails quality, keep it experimental, refine buckets or reject it; do not loosen thresholds after seeing results without explicit owner approval.
- [ ] Dithered/hide-transparent/debug views, mixed PSO/material families, unsupported shader-LOD/refraction/skinning, indexed/native geometry and task/mesh opaque mode, streaming/eviction and stale generation, multi-world/multi-view, multiple flights, resize, camera cuts, runtime mode switching. Require correct whole-domain fallback where unsupported; unaffected opaque/shadow/masked/pane/SSR outputs must remain equivalent with deterministic settings.
- [ ] Vulkan validation: zero new sync/layout/indirect/bounds errors, no hangs/device loss, no BDA lifetime hazards. Capture actual command order, fixed offsets/counts, barriers, scissor restoration, and blend/depth state in RenderDoc/Nsight where available. Stress >=1000 frames with camera motion, resize and repeated mode changes.
- [ ] Prove engagement on Bistro-grid32: actual GPU command counts, eligible source counts, CPU collector calls/items, rejected reasons, full-domain fallbacks and per-mode timing. A silent legacy fallback is a correctness safety mechanism but NOT evidence of a working GPU mode.

## Integrator validation: benchmark protocol and merge gates

Use AGENTS.md and [perf harness](perf_harness.md). Build Benchmark explicitly:
    
    cmake --build out/build/x64-Release --target Benchmark
    python tools/perf_harness.py list
    python tools/perf_harness.py bench --scenario <catalog-id> --exe <build-dir>/Benchmark[.exe] --repeat 5 --output out/perf/<label>

Resolve real scenario IDs from the catalog; add/export Bistro-grid32 and a repeatable camera scenario if absent. Same commit/build type, shader config, cooked pak hash, camera, fixed resolution, warmup, bench budget, flight count, feature settings and driver; vary ONLY explicit mode/tile/bin pins. Harness scrubs inherited TOURMALINE_* environment; pin via supported --env and record the full effective settings. Its compare rejects mismatched environments, so if mode pins differ use the existing sanctioned variant-comparison mechanism if available, or compare separately recorded raw results with documented single-factor difference; do not bypass general reproducibility checks. Rebuild shaders if changed. Follow AGENTS.md for capture / pixel_compare and deterministic parity pins.

At least 5 independent runs of >=300 measured frames per configuration after warmup. No startup or warmup totals divided by benchmark-frame count. Reset counters/timers at measured interval or divide by exact invocation/frame count; log counts; separate RecordMain CPU, transparent preparation/registration/collector/sort/record CPU and entire CPU execute/frame critical path. Include one-time upload/rebuild cost separately and streaming/moving stress. Capture GPU timestamps for cull, bounds, count, scan, scatter, refinement/sort, command build, raster, pane/depth passes and total GPU frame. Report median of run means, frame p50/p95/p99 (if available; add instrumentation if absent), variability, CPU/GPU bottleneck, per-view flight memory, tile occupancy max/p95, duplicate ratio E/N, draw calls, live commands and triangles, overflow/fallback frequency. GPU capture is diagnostic, not FPS baseline.

Matrix:
- Bistro-grid32 fixed camera (reported heavy transparent case), camera flythrough/turn, ordinary Bistro or smaller scene, opaque-only control, synthetic transparent stack/giant overlaps, mixed unsupported materials and dynamic/streaming case.
- direct, A global sorted, B 1 tile buckets 32/64/128, C 16/32/64 tiles x 32/64/128 bins. Run A first; sweep B/C on primary scene, then take best quality-passing configurations to all other scenarios. Optional refinement independently measured. At least one Vulkan GPU; second vendor strongly recommended before default change.

Proposed performance acceptance targets (NOT measured claims):
- Bistro-grid32 steady-state supported view: >=90% reduction in total transparent CPU preparation + record cost vs corrected direct baseline (e.g. <=6–6.5 ms if reported baseline is reproduced), and no O(visible transparent items) collector/sort/push/draw on that path. Include any cost moved outside Main; no hiding CPU work under another pass. Record count scales with tiles and bounded legal chunks, not live items.
- Bistro-grid32 total CPU execute/frame critical path improves materially (target >=30% median improvement) and p95 improves; no unexplained remaining transparent CPU walk. Report total frame/fps rather than only Main.
- No meaningful opaque-only or small-scene regression: median and p95 CPU/GPU frame time <= baseline + max(2%, measured run-to-run noise floor). Retain direct admission on small scenes if overhead dominates; document crossover.
- On Bistro-grid32 total GPU frame median/p95 no worse than global sorted control A by more than max(5%, measured noise floor), unless owner approves explicit quality/performance tradeoff. To select tiled buckets over A/B, demonstrate a repeatable net benefit (GPU build+draw or total frame, not just cheaper sort), or measurable visual improvement without material frame regression. If tiling loses due to geometry duplication or overdraw, keep the simpler winning global mode. Report direct vs GPU total GPU time too; do not trade a CPU win for an unreported GPU bottleneck.
- Zero unexpected overflow/fallback on primary admitted benchmark; forced overflow test must recover same frame. Document memory budget, device support, thresholds, and measured scaling.

## Required PR evidence / handoff

Integrator attaches actual commit SHA, hardware/driver, build/config/pak hashes, exact commands, scenario IDs, baseline and variant JSON/CSV paths, capture/diff images and motion sequence, validation log, CPU oracle/native test results, and engagement proof. Fill table with measured results; use N/A with reason, never invented timings.

| Variant | Main CPU ms | All trans CPU ms | CPU execute ms | GPU build ms | GPU trans raster ms | GPU frame ms | E/N | Allocated MiB | Quality / overflow |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| Direct | | | | | | | | | |
| A global sorted | | | | | | | | | |
| B global buckets | | | | | | | | | |
| C tiled (winning configuration) | | | | | | | | | |

Do not merge implementation as ready until correctness and engagement gates pass. Keep direct default until the owner reviews performance/quality evidence; default change is a separate decision. Document rejected configurations as results rather than silently tuning them away. Out of scope: generic software triangle rasterizer, per-pixel linked lists, WBOIT, fragment interlock, new global material architecture, opaque/shadow optimization, automatic VRAM manager and unrelated refactors.

**Integrator TODO:** implement A/B/C, run all applicable gates, record deviations and evidence, report blockers. This design PR alone does not establish correctness, performance or successful integration.
