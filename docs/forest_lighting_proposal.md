# Forest Descent lighting proposal

**Decision requested** Approve a small offline experiment to measure directional self-shadowing on distant trees. Keep runtime changes opt-in until the image and cost gates below pass. All thresholds are proposed budgets. No measurements have been taken.

## Why start with the sun?

Rotate the sun around a fixed tree at dusk. Branches on the light-facing edge should brighten while needles behind the trunk stay in shade. Tourmaline's normals respond to the rotation, but the baked estimate of how much light reaches a visible branch stays fixed. Look for an abrupt change in crown contrast as the last mesh gives way to an impostor. First establish whether this error is visible at shipping distances.

[Meyer, Neyret and Poulin, Interactive Rendering of Trees with Shading and Shadows (2001), sections 3–5](https://diglib.eg.org/server/api/core/bitstreams/627c379d-c5b9-4c56-843d-eb1131d74c19/content) separate illumination within a represented object from occlusion by its surroundings. They store images indexed by view and light direction and combine visibility across scales. We can test that separation while retaining runtime materials. A full table multiplies image storage by the number of light directions. The compact fit below is a proposed adaptation.

| Existing path | Consequence for the experiment |
| --- | --- |
| [Raster baker](../tools/import/raster_impostor.cpp) reconstructs each hit before flattening and multiplies surface red by `0.30 + 0.70 * SkyAccess` using a zenith height map. | Fit visibility at the real hit. Red already includes authored occlusion. |
| [Placement vertex shader](../engine/shaders/placement_instanced.vert.hlsl) selects octahedral views, including a separate direction for cascade draws. | Reuse the selected view and instance basis. Leave caster selection and coverage unchanged. |
| [Placement fragment shader](../engine/shaders/placement_surface.frag.hlsl) scales impostor diffuse by `saturate(occlusion * 1.12)` and later uses `sky * occlusion`. Occlusion also affects transmission and snow. | Preserve sky shading. Replacing the whole red channel or multiplying ambient again would change several unrelated terms. |
| [Island placement and fog](nvforest_scene.md) use a stand area atlas and tile-local canopy heights. | Test stand coverage and fog separately. Neither can tell which branch shadows a particular texel. |

## Experiment 1 — establish the value before changing the asset format

1. Select one sparse conifer and one dense broadleaf. Bake the same dry prototypes and cutout thresholds used by the island. Freeze wind, exposure, temporal jitter and placement for reference captures. Include a rotated copy of each tree.
2. Render alpha-tested orthographic depth from 16 approximately uniform upper-hemisphere directions per prototype. Reuse these maps across camera views. At each covered supersample, project the reconstructed local hit into each map. Average depth comparisons over a small footprint. Measure bias in light texels and sweep it on a single leaf and two overlapping cards to detect self-hits and leaks.
3. Save a floating-point reference for additional sun directions excluded from fitting. Compare today's scalar, a fitted constant, and a four-coefficient linear fit on identical hits. Use the same light samples for both fits. Evaluate the held-out directions after quantization, filtering and clamping. If the constant performs as well, stop before adding an atlas.
4. Fit `V(L) = saturate(c0 + dot(cxyz, Llocal))` by regularized least squares with a small penalty on the three directional coefficients. Record the penalty, sample vectors and bias in the bake manifest. Check low sun separately because the fit cannot resolve narrow gaps. Only test a higher-order fit offline if the residuals justify the added bandwidth.

**Offline gate** At 10°, 35° and 75° elevation with eight staggered azimuths each, require at least 15% lower coverage-weighted mean absolute visibility error than the better scalar baseline across the suite. Report each species and elevation separately. Reject any group with more than 0.02 absolute error increase. When baseline error is zero, require equality. Inspect a grazing view for lost transmission before proceeding.

## Experiment 2 — integrate the smallest successful model

- Start with a separate linear signed RGBA coefficient atlas per prototype. Use the same tile selection, gutters and mip policy as the color atlas. Average coefficients over covered hits, dilate empty borders and prevent cross-tile filtering. Record clipping before selecting a scale for signed storage. A 2048² RGBA8 atlas costs 16 MiB at mip zero and about 21.3 MiB with all mips, per atlas. Measure actual resident bytes before considering compression or half resolution.
- Add an optional versioned reference and include source geometry, cutouts, fit settings and encoding in the cook fingerprint. Verify idempotent recooks. Bind only when the matching page and mip chain are ready. Missing, stale, evicted or unsupported data must use the exact legacy path. Keep old packages readable. Never repurpose roughness, snow or tint channels.
- Transform the normalized direction toward the sun into prototype space using the inverse instance linear transform and renormalize. Test yaw, mirror and scale. Sample once at the same stochastic UV as the surface. Keep depth, motion, reflection coverage and cascade draws consistent. Leave near meshes unchanged.
- First isolate the direct reflected term. Keep authored material AO separate during the trial, preserve the current sky, transmission and scatter contributions, and replace the zenith-derived direct attenuation only on supported impostors. Instrument the direct, transmitted and indirect terms separately, including the existing indirect dependence on diffuse. Avoid dividing the combined red channel by a guessed sky value.
- Cascade maps can already include the receiving tree. Compare an isolated tree with cascades off and on, then add a second tree and an opaque wall. Inspect raw cascade visibility, fitted visibility and the combined result. If the crown darkens twice, restrict the trial to the far cascade fade using the existing fade weight. Reject the change if the transition becomes visible or external blockers stop casting.

## Independent follow-ups

| Trial | Method | Decision |
| --- | --- | --- |
| Crown area from coverage | Integrate alpha times world area per texel over the original undilated projections. Average side views by azimuth and retain overhead separately. Apply squared uniform scale once and preserve stand weights and live density. Feed the existing [RG8 stand lookup](../engine/shaders/canopy_lighting.hlsli). | Compare predicted cover against high-resolution overhead and oblique renders of held-out mixed stands. Require 10% lower mean absolute error, zero contribution after clearing paint and unchanged atlas size. Check overlap and saturation. |
| Fractional canopy fog | Add an optional density field alongside tree tops. Bound the foliage interval with crown base or a validated depth estimate. Integrate `T *= exp(-sigma * ds)` only within the crown, with extinction in inverse metres. Preserve terrain blockers. One R8 field at 64 × 192² costs 2.25 MiB before padding. Account for any extra height field separately. | Compare against supersampled cutout transmittance in a small grove. Require 10% lower absolute error, less than 0.02 mean change when doubling march samples, no stale shade after eviction and no change with canopy fog disabled. |
| Distant groups of trees | Defer until traces show distant placement or draw cost dominates. Compare groups of 8, 16 and 32 against individual impostors. Include transparent overdraw, tile edits, streaming, snow and wind. | Proceed only if median frame time improves by at least 3% on the flight and canopy stress runs with no visible silhouette or transition regression. |

## Image validation

Use matched full-mesh, current impostor and candidate captures. Keep the camera and sun fixed while forcing each representation in a diagnostic build. Save linear pre-tonemap direct light, sky, coverage, visibility and final display images. Record the mask and exposure with each capture. Use [snapshot verification](agent_snapshot_cli.md) for matching world state and [pixel comparisons](agent_cli_tools.md) for rendered output.

- Compare direct luminance against full geometry on the common crown mask. Normalize absolute error by mean reference luminance with a fixed 0.001 floor in scene-linear units. Require at least 10% lower aggregate error and report front-lit and backlit views separately. Compare silhouette coverage separately so missing leaves cannot improve the score.
- Traverse the last mesh transition in both directions, orbit across atlas seams and sweep the sun across a cascade boundary. Report the 95th percentile of absolute frame-to-frame changes in mean tracked crown luminance. Require no increase versus baseline. Review synchronized clips for flicker and ghosting with production temporal AA restored.
- Repeat with rain, snow, wind, reflections and low texture budgets. Require identical masks at fixed deterministic samples, no invalid descriptors, NaNs or Vulkan validation errors, and identical legacy captures with the feature disabled or data missing. Exercise reload and forced eviction.

## Benchmark protocol

Use the [tracked scenarios](../benchmarks/scenarios.json) and [performance harness](perf_harness.md). The cooked island packs must be available relative to the Benchmark executable. Record their hashes, source revision, shader configuration, hardware, driver, actual scaler, texture budget and cache state. Keep the shared pipeline cache enabled. Record first-use runs separately, then repeat with the saved cache. Do not preload pipelines.

| Scenario | Frames | Purpose |
| --- | ---: | --- |
| `island-release` | 600 | Fixed camera, lighting cycle and volumetrics, using ForestDescent-recooked.pak |
| `island-flight` | 600 | Moving canopy, streaming and volumetrics, using ForestDescent-gi.pak |
| `island-canopy-stress` | 600 | Dense placement without GI or volumetrics, fog negative control |
| `island-meadow` | 360 | Eye-level turn, near-field control with volumetrics off |

Build the same Release configuration for each revision. For comparable runs use identical catalog pins, arguments, executable location and pack contents. For a runtime trial, use a common dual-path pack and two builds differing only in the selected default. Verify which path ran and log the number of eligible and fallback draws. Measure the shipping pack size and residency separately against the old pack. If pins or inputs differ, label the runs exploratory and retain both manifests.

```bash
cmake --build out/build/x64-Release --target Benchmark
python tools/perf_harness.py list

# Run once per build after first-use recording. Change the label for the second build.
label=base
exe=out/build/x64-Release/Benchmark  # append .exe on Windows
for scene in island-release island-flight island-canopy-stress island-meadow
do
  python tools/perf_harness.py bench --scenario "$scene" --exe "$exe" \
    --env TOURMALINE_BENCH_OUTPUT=3840x2160 \
    --env TOURMALINE_RENDER_SCALE=0.75 --repeat 5 \
    --output "out/perf/$label/$scene" || exit 1
done
```

Verify `[EXTENT] render extent 2880x1620 -> swap 3840x2160` for every run. Repeat with `label=candidate` and the candidate build. Compare each scenario individually.

```bash
for scene in island-release island-flight island-canopy-stress island-meadow
do
  python tools/perf_harness.py compare \
    --baseline "out/perf/base/$scene/result.json" \
    --candidate "out/perf/candidate/$scene/result.json" --max-regression 2
done
```

**Proposed runtime gates** Allow at most 2% regression in the median of per-run average frame times on each scenario. Repeat in reverse order when noise approaches the limit and mark unresolved results inconclusive. Require no new draws for directional visibility, no texture budget overflow or sustained mip loss, and no new fallback spikes. Collect placement and fog GPU timings in separate diagnostic runs. Keep instrumented results out of baseline frame times.

### Evidence to attach to each implementation PR

| Scenario and variant | Base / candidate median ms | Delta % | Peak resident MiB delta | Fallback draws | Image metric and verdict |
| --- | --- | --- | --- | --- | --- |
| Pending measurement | — | — | — | — | — |

Attach raw logs, result JSON, first-use timings, bake time, package byte delta, paired crops, difference images and transition clips. Include failed cases. Report each experiment alone before testing a combination.

**Rollout** Keep the legacy path as default through review. Land the reference fixture first, then the optional bake and shader together. Enable only on tested prototype families after the image, compatibility and runtime gates pass. Roll back by selecting the legacy path without a recook. Review fog and stand estimates independently.
