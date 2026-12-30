# TEditor lighting cost and affected tiles

**Implementation and validation record for #523**

The [editor guide](editor_light_tile_diagnostics.md) describes the current
controls. The live GPU view works with readback off. Pinning, comparisons
and tile statistics require explicitly enabling CPU readback.

A level artist widens a spotlight and sees a frame-time spike. Can they identify which tiles gained the light, see where other lights overlap, and check whether reverting the edit consistently improves GPU time? The proposed workflow keeps the camera fixed and answers those questions separately.

## Goals

- Locate dense screen regions and distinguish candidate overestimation from final shading work.
- Follow one authored point or spot light across sorting changes. Quantify its footprint before and after an edit.
- Give reviewers a reproducible way to verify a performance change and quantify the diagnostics' own overhead.

Build on [Live Lit tile diagnostics](editor_light_tile_diagnostics.md). Retain the existing count glyphs, heat controls, cull stages, list membership and visibility. The first release covers the deferred-shadow path in Fully Lit (F1). Exclude classic Forward+, baked GI analysis, automatic light edits, new culling rules and per-light time attribution.

## Editor workflow

1. Under **View → Light tile diagnostics (Live Lit)** choose **Lighting cost**. Show a labeled scale, render resolution, sample frame and age. Keep **Overlay on lit** and a standalone view. Use a fixed ceiling across comparisons, with a marker for values above the scale.
2. Select a light in the Outliner and choose **Affected tiles**. Outline its final footprint over the density map. Hover a tile to see its zero-based render coordinates, approximate, accurate and final counts, signed candidate difference and selected-light membership. Link to the existing visibility view for pixel-level checks.
3. **Pin baseline**, change radius, cone or transform, then **Compare**. Show added (+), removed (−) and retained (=) tiles with distinct patterns and a legend. Report counts and signed changes. Pinning stores diagnostic data only. **Clear** releases it.
4. Use **Performance** to inspect available GPU pass timings and total GPU frame time with sample count, median and p95. Show the timing source and whether instrumentation is enabled. Mark missing timestamps unavailable. Verify any suspected gain with diagnostics Off.

## Measurement contract

Use the renderer's actual 8×8 shadow tiles. For render dimensions W and H, the denominator N is ceil(W/8) × ceil(H/8). Include empty tiles and count partial edge tiles once. Exclude padding. A zero-sized target has no sample.

| Readout | Definition | Interpretation |
| --- | --- | --- |
| Affected tiles | Set S of tiles whose final list contains the selected light. Show size and 100 × size / N. | A list entry can contribute zero visible pixels. |
| Overlap | Number of tiles in S with at least two final lights. | Shows where reducing range may reduce shared work. |
| Density | Mean, nearest-rank p95 and maximum final count over N tiles, including zeros. | Use full counters before glyph saturation. |
| Candidate difference | Approximate minus accurate count per tile, signed. | Flag unexpected negatives. Never wrap or silently clamp them. |
| Work estimate | Sum of final list lengths over all tiles, in light–tile pairs. | A proxy for list traversal. Shadow filtering, material work and pixel coverage can differ. |
| GPU cost | Resolved GPU timestamp intervals in ms for available named passes and the frame. | Overlapping intervals cannot be added to recover total frame time. |

For a pinned set B report added S ∖ B, removed B ∖ S and retained S ∩ B. A light moving across the screen can change every tile while the net count stays flat. Require identical scene, light identity, view/projection, render extent and pipeline settings. Invalidate comparisons on mismatch and show the reason. Keep light property edits comparable. Label live scene animation as a possible confounder.

## Implementation plan

1. In the editor, resolve the selected scene instance and light component to the phase-1 sorted index for each submitted frame. Carry the identity and frame token through completion. Keep manual index inspection available. Distinguish a known culled light (empty set) from unresolved identity (unavailable). Never reuse an index after deletion.
2. Reuse final membership and phase counts from [deferred-shadow visualization](../engine/shaders/deferredshadow.hlsli). Match the existing [App controls](../app/src/RenderSettingsUi.cpp) where shared. Derive statistics from renderer data, never from heatmap colors or a second editor-side culler.
3. Gate summary reduction and optional footprint bitsets behind active diagnostics. Register any extra GPU work through the render graph. Use bounded asynchronous staging, poll completed slots and skip samples when full. Discard out-of-order or incompatible results. Never wait for GPU completion in the UI. Keep timestamps and counters tagged by frame.
4. Clear live values on view changes, incompatible pipelines, baked irradiance override or scene unload. Explain unavailable states in the panel. Off restores clean phase-2/3 shaders, requests no diagnostic work and retires outstanding buffers safely. Keep all controls session-only and exclude diagnostics from shipping.

## Acceptance tests for implementation

| Case | Required result |
| --- | --- |
| Synthetic 17×9 target, row-major final lists [A], [A,B], [], [B], [], [A] | Six tiles, A covers 3/6 (50%), one overlap, five pairs, mean 5/6, p95 and max 2. Bottom-right partial tile counts once. |
| A moves from tile IDs {0,1,5} to {1,2,5} | Added {2}, removed {0}, retained {1,5}, net zero. Undo restores the original set. |
| Empty frame, fully culled light, then missing selection | Empty frame has zero pairs. Known culled selection has 0% coverage. Missing selection clears scoped values. |
| Point and spot lights cross sort order, then one is deleted | Compare every selected tile against a captured final-list scan for the same frame. Require exact equality and no selection transfer. |
| Dense scene, negative synthetic difference, count above 999 | Counters retain full precision. Display saturation and negative differences remain distinguishable. |
| Resize, camera motion, scene reload, baked override, DS disabled, delayed completion | No incompatible baseline or stale overlay survives. An unavailable timestamp never appears as 0 ms. |
| Debug and Release editor, then shipping | Exercise Off → cost → affected → Off. Verify clean shaders and no diagnostic dispatch or readback when Off. Shipping requires no visualization modules. |
| Edit isolation | Toggling, pinning and clearing leave scene serialization, dirty flag and undo history unchanged. Actual light edits remain undoable. |

## Performance validation and evidence

Use an optimized build on a quiet machine. Record commit, GPU, driver, resolution, camera, scene revision, light settings, shadow settings, render scale, sync and frame cap. Freeze animation and dynamic resolution. Test sparse lights, heavy overlap and a shadowed spotlight near a screen edge.

- **Tool overhead.** Compare master Off, branch Off, cost view and affected tiles in the same editor workload. Warm each mode for 120 frames, then sample 600 frames per run across five alternating runs. Record per-run CPU and GPU frame median and p95, diagnostic pass time where available, staging bytes and skipped samples. Check a trace for blocking waits.
- **Proposed budgets.** Compare medians of the five per-run p95 values for both CPU and GPU. Branch Off may regress by at most the greater of 0.10 ms or 1% of master Off. Each enabled view may add at most 1.0 ms over branch Off at 1920×1080 on the agreed reference GPU. Establish repeatability with two unchanged controls. If control spread exceeds the budget, mark inconclusive and rerun. These targets await reviewer agreement.
- **Content change.** Compare original and edited light settings with diagnostics Off using the same sampling procedure. Report the signed frame and pass deltas beside the separately captured tile deltas. Only claim improvement when it exceeds control variation and repeats in at least four of five paired runs. A smaller footprint alone proves no speedup.
- **Independent runtime check.** For reproducible cooked scenes use the [performance harness](perf_harness.md) and matched App scenarios. Reject invalid environment reports. Keep App results separate from editor overhead measurements.

## Editor validation, December 2026

The editor test used the f1878adbc baseline and the lighting changes in the
same working tree. These are isolated lighting measurements, not an island
benchmark or a packaged game run. A local harness kept the editor UI
panels hidden and the Lit view at 1920 × 1080 at 1×. It froze shader time,
parked the orbit camera at target (0, 1.3, 0), yaw 0, pitch -0.45 radians,
distance 16 m, and used immediate present, no cap and the shared pipeline
cache. Release with visualization enabled, RTX 5070 Ti, driver 621.47,
GPU Scene task/mesh, SDSM off. Results predate the final legend layout.

Five interleaved runs per condition, first 120 frames excluded after each
switch, 600 samples per run. Each number is the median of per-run values.
CPU covers DrawFrame including acquire and present. GPU total and report
plus overlay use retired Vulkan timestamps. Pass intervals may overlap.

| Lights | View | CPU p50 / p95 ms | GPU p50 / p95 ms | Overlay GPU p95 ms |
| --- | --- | --- | --- | --- |
| Two points | Baseline off | 3.581 / 4.207 | 2.542 / 2.961 | — |
| Two points | Off | 3.620 / 4.278 | 2.550 / 2.955 | — |
| Two points | Repeat off | 3.608 / 4.305 | 2.546 / 2.962 | — |
| Two points | Cost | 3.660 / 4.402 | 2.573 / 2.988 | 0.020 |
| Two points | Affected | 3.655 / 4.221 | 2.574 / 2.986 | 0.020 |
| Two points | Affected with readback | 3.720 / 4.392 | 2.579 / 2.985 | 0.031 |
| 98 points | Baseline off | 5.818 / 6.601 | 4.527 / 5.165 | — |
| 98 points | Off | 5.856 / 6.638 | 4.533 / 5.172 | — |
| 98 points | Cost | 5.821 / 6.618 | 4.568 / 5.204 | 0.020 |
| 98 points | Affected | 5.905 / 6.721 | 4.570 / 5.216 | 0.020 |
| 98 points | Affected with readback | 5.915 / 6.763 | 4.572 / 5.249 | 0.170 |
| Point + shadowed edge spot | Baseline off | 3.596 / 4.218 | 2.528 / 2.944 | — |
| Point + shadowed edge spot | Off | 3.591 / 4.291 | 2.534 / 2.933 | — |
| Point + shadowed edge spot | Cost | 3.650 / 4.340 | 2.556 / 2.973 | 0.020 |
| Point + shadowed edge spot | Affected | 3.643 / 4.335 | 2.556 / 2.976 | 0.020 |
| Point + shadowed edge spot | Affected with readback | 3.679 / 4.317 | 2.562 / 2.969 | 0.031 |

The two identical sparse Off controls differed by 0.026 ms CPU p95 and
0.007 ms GPU p95. All three Off differences stayed under 0.10 ms. The
GPU-only views added at most 0.124 ms CPU and 0.044 ms GPU p95. A report
used two 129,600-byte buffers. Off required none. Readback discarded up
to two incompatible frames on switching, with no blocking download in
the panel. Reading mapped upload memory had cost about 2.4 ms per frame
in the original experiment. Optional statistics now use host-cached
storage, separate from the default device-only path.

| Selected light | Affected / 32,400 | Overlap | Pairs | Sorted slot |
| --- | --- | --- | --- | --- |
| Point at (2,2,0), 8 m | 11,400 | 1,825 | 13,225 | 0 |
| Same point, 4 m | 2,386 | 1,081 | 4,211 | 1 |
| 8 m point plus 96 more | 11,400 | 11,400 | 781,959 | 40 |
| Edge spot at (9,2,-5), 9 m, 15°/35° | 180 | 0 | 2,005 | 1 |

The other point is at (-2,2,0) with range 6 m. Reducing the selected
range removed 9,014 tiles. With diagnostics off, CPU p95 changed by
-0.090 ms and GPU p95 by -0.011 ms. Main p95 changed by -0.017 ms
and the sum of DS pass intervals by -0.007 ms. The smaller footprint
does not establish an end-to-end speedup.

An independent test harness read the raw states and final lists from
the same submitted frame after presentation. No mismatch in 9,512 tiles
per checked 650 × 922 dual view, including the partial edges. In one
spotlight test, frame 109 was pinned and frame 121 reported 26 added,
47 removed and 8 retained. Mouse input and authenticated TCP both
exercised creation, dual view, pinning, comparisons, undo and redo. The
test-only synchronous downloads were excluded from the timing runs.
