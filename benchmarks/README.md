# Source-controlled benchmark scenarios

The canonical scenario catalog is [scenarios.json](scenarios.json). It is **tracked in git**: the viewer's **TAB → Benchmarks → Export for benchmark** control appends a labeled entry directly to this file. Review and commit the diff like any other renderer performance change; no hidden user profile database is involved.

Each scenario includes `id` (stable agent selector), `label` (human-friendly), `subsystem` (the stressed system, e.g. SSR, foliage, Forward+, fog), `notes`, `source_args` (cooked pak paths or a `.tapp` manifest, plus optional scene selector), `camera.position`, `camera.forward`, `environment` (replayable `TOURMALINE_*` startup pins), `app_args` (host and pass-graph options), and the measured `frames` budget (120 by default). The catalog uses `schema_version: 1`.

Source paths in `source_args` are relative to the executable's build directory, not the repository root. The included `bistro-ssr-stress` scene is the known position in `docs/headless_bench.md`; its cooked bistro pak must exist in the build directory. The catalog must not contain machine-specific absolute paths when checked into shared source control.

## Workflow

1. Build/run the **App** viewer with a cooked pak, fly to a costly camera location, tune renderer options, and press **TAB**, select the **Benchmarks** tab, and press **I** to enable the UI cursor (if still in FPS mode).
2. Type a descriptive **label**, **subsystem**, and optional **notes**. Press **Export for benchmark**. The UI slugifies the label into a stable ID, appending `-2`, `-3`, etc. when needed (there is no separate ID field). Commit the resulting JSON change.
3. Build the dedicated, sample-free `Benchmark` CMake target. Use the Python harness to list and run the saved location.

```powershell
cmake --build out/build/x64-Release --target Benchmark
python tools/perf_harness.py list
python tools/perf_harness.py bench --scenario bistro-ssr-stress --exe out/build/x64-Release/Benchmark.exe --repeat 5
python tools/perf_harness.py trace --scenario bistro-ssr-stress --exe out/build/x64-Release-ShaderDebug/Benchmark.exe --shader-debug --ngfx "C:/path/to/ngfx.exe"
```

You can keep separate entries for shadow draw-call stress, alpha/overdraw, fog/volumetrics, texture streaming, and large light counts, then call each by its stable ID from an agent or local test run. The runner refuses malformed/duplicate IDs, unsupported scene flags, and missing pak files before launching the executable. An extra `--env TOURMALINE_X=value` can override a saved pin for a deliberate A/B variant, which is recorded in each run's result JSON.

**Reproducibility boundary:** The export captures the camera, cooked launch identity, viewer launch flags, startup pass-graph `--with`/`--without` lists, and supported `RunConfig` settings (AA/AO, texture filtering, SSR/SSGI, GI, volumetric fog, contact shadows, terrain, DLSS, render scale, and selected postprocessing). Not every advanced live-only UI slider has an equivalent startup pin. The exporter must not pretend those unpinned controls are reproduced: add their `RunConfig` counterparts before relying on them for a benchmark. The benchmark host pins auto-exposure off to avoid run-to-run adaptation. Nsight tracing is instrumented; compare uninstrumented `bench` outputs only.

## Validation and measurement notes

The [packed Bistro recipe](../docs/gpu_scene_hlod.md#packed-bistro-benchmark)
builds `bistro-tight32` and two 30 km scenes. The latter pair,
`bistro-30km` and `bistro-30km-grouped`, have identical placements and
different distant meshes. Use `bistro-30km-overhead` to see the entire grouped
map at once. The older `bistro-grid32-tile` and `bistro-grid32-overlook`
use different layouts. Keep each workload's performance history separate.

For the [moving grid benchmark](../docs/gpu_scene_hlod.md#live-bistro-detail-and-moving-benchmarks)
use `bistro-30km-flight` (fixed detail) or `bistro-30km-live-flight`
(camera-relative detail). Both fly 3 km over 600 frames. Override the latter
with `--env TOURMALINE_DETAIL_RADIUS=65` to change the radius in metres.

The [40 km heightfield workload](../docs/bistro_terrain.md) uses
`bistro-terrain-40km-flight`. Its camera crosses GPU placement tiles with a
single shared exterior mesh. The `bistro-terrain-40km-river` variant adds
a carved channel and reflected water at 29 m. Keep these results separate
from the live grid.

- A scenario uses either `--project <manifest.tapp>` or one or more `--pak <path.pak>` launch pairs. Optional `--scene <name>` / `--scene-index <n>` selectors are allowed. **Source paths in the catalog are relative to the benchmark binary's working directory**, typically its build directory; they are not searched relative to `benchmarks/`.
- The harness always supplies `--disable_control --bench <frames> --present immediate` and fixes its warmup to 10 frames. The dedicated `Benchmark` executable refuses runs without a positive `--bench` argument. A GPU-capable graphical session is required for real frame timings.
- For a scenario, the harness removes inherited `TOURMALINE_*` shell pins, then applies the JSON environment and explicit `--env` overrides. The runner's `compare` mode rejects differing scenario IDs, frame counts, scene args, app args, or environment pins; keep the workload identical when comparing code revisions.
- Results are written under `--output` (default `out/perf/`): `result.json` plus numbered benchmark logs. The median aggregates **per-run average frame times**. Record the executable, commit, cooked assets, GPU, driver, and resolution separately.
- The GPU-less workflow `.github/workflows/perf_scenarios.yml` runs `compileall`, Python `unittest` checks, and `perf_harness.py list`; it **does not** execute GPU benchmarks or Nsight. Locally run `python -m unittest discover -s tools/tests -v` and `python tools/perf_harness.py list` to validate the tracked catalog.

See [docs/perf_harness.md](../docs/perf_harness.md) for `bench`, `compare`, `trace` and `capture` CLI usage.

## Scenario matrix regression runs

`tools/perf_regression.py` runs a whole `scenarios × setups` matrix (see
[scenario_matrix.example.json](scenario_matrix.example.json)) through the
harness, archives every run in a git-ignored, datestamped folder, and diffs
it against a tracked historic baseline:

```powershell
python tools/perf_regression.py run --matrix benchmarks/scenario_matrix.example.json --exe out/build/x64-Release/App.exe --capture
python tools/perf_regression.py record   # promote the latest run to benchmarks/results/baseline.json (commit it)
python tools/perf_regression.py compare  # re-diff the latest run against the baseline
```

Each `run` archives to `out/historic-runs/<datestamp>/` (git-ignored):
`candidate.json` (consolidated results), `summary.json` (index + verdicts),
`results/<setup>/<scenario>/` (per-cell `result.json` + bench logs), and
`screenshots/<setup>__<scenario>.png` (one scene capture per cell with
`--capture`, via the engine's one-shot `TOURMALINE_CAPTURE` pin). The
historic baseline is the only tracked artifact; the run archives stay local.

## Forward+ light crowd and feature-toggle matrix

The `bistro-fp-*` entries share the documented Bistro camera and require
`content/paks/bistro.pak` in the benchmark executable's working directory.
The camera was documented for SSR; it is **not** guaranteed to frame the
procedural crowd, which is centered at world origin with the renderer's
default 10 m radius. Use the Forward+ counters or capture a frame to check
visible light coverage before drawing image-quality conclusions.

| Scenario ID | Crowd | Key difference |
| --- | ---: | --- |
| `bistro-fp-lights-off` | 0 | Stripped feature/control run |
| `bistro-fp-lights-32` | 32 | Moderate procedural point-light cost |
| `bistro-fp-lights-96-masks-on` | 96 | Max crowd; hierarchical tile-light masks |
| `bistro-fp-lights-96-masks-off` | 96 | Same workload; linear-scan tile cull |
| `bistro-fp-lights-96-ssr-ao` | 96 | SSR, SAO, bloom, SMAA T2x |
| `bistro-fp-lights-96-ssgi` | 96 | SSGI diffuse enabled |
| `bistro-fp-lights-96-fog` | 96 | Volumetric fog, 96 steps |
| `bistro-fp-lights-96-full` | 96 | Combined SSR/SSGI/fog/contact/DOF/bloom |
| `bistro-fp-lights-96-deferred` | 96 | Deferred-shadow alternative |
| `bistro-fp-lights-96-msaa` | 96 | MSAA 2x instead of SMAA |

The renderer's existing `TOURMALINE_LIGHT_CROWD` pin supports **0–96**
procedural point lights. Requests outside this range are rejected; this
catalog deliberately does not pretend to spawn hundreds or thousands.
Crowd lights are animated deterministically using benchmark frame time,
append to scene lights, and may be clamped if the scene has already used
the shared light budget. The Forward+ per-tile surface list holds 16
lights, so the dense test stresses selection and overflow behavior.
Crowd shadow casting is a live UI control and **not** headlessly pinned by
these scenarios; do not treat the deferred case as a 96-shadow-caster test.

Run, for example:

```powershell
python tools/perf_harness.py list
python tools/perf_harness.py bench --scenario bistro-fp-lights-96-masks-on --exe out/build/x64-Release/Benchmark.exe --repeat 5 --output out/perf/fp-masks-on
python tools/perf_harness.py bench --scenario bistro-fp-lights-96-masks-off --exe out/build/x64-Release/Benchmark.exe --repeat 5 --output out/perf/fp-masks-off
```

Use **same-ID runs** to compare code revisions with
`tools/perf_harness.py compare`; that command intentionally rejects
different scenario IDs, including masks-on versus masks-off. For
feature-toggle A/B results, compare the reported medians manually with
the differing pins recorded in each result JSON. Some features require
scene-authored inputs (e.g. nonzero fog density) to produce a visually
meaningful result. These entries are workload presets, **not** GPU test
results; a built Benchmark target, cooked Bistro pak, and Vulkan-capable
GPU remain necessary.

## Short Nsight GPU Trace (10 frames) and custom disk destinations

When built with `-DTOURMALINE_BUILD_PROFILE=dev` or `diagnostics`,
the Windows `NsightTrace.exe` convenience target wraps the existing Python
harness and selects its adjacent `Benchmark.exe` automatically:

```powershell
cmake --build out/build/x64-Dev --target NsightTrace
out/build/x64-Dev/NsightTrace.exe --save-paths --capture-dir "D:/captures" --scratch-dir "E:/nsight-temp"
out/build/x64-Dev/NsightTrace.exe --scenario bistro-ssr-stress --dry-run
out/build/x64-Dev/NsightTrace.exe --scenario bistro-ssr-stress --trace-frames 10
```

GPU Trace starts after 10 warmup presents, captures 10 frames by default,
then lets the bounded Benchmark exit. Run `--show-paths` to see personal
preferences. One-run `--capture-dir` and `--scratch-dir` overrides are
not saved unless you also specify `--save-paths`. Nsight's
`--output-dir` directly controls trace exports; scratch placement uses
standard temp environment variables (best-effort for internal NVIDIA
caches). Trace captures and their shader metadata are private artifacts.
See [Nsight profiles](../docs/nsight_profiles.md).

## Synthetic hardware limits

See [Hardware profiles](HARDWARE_PROFILES.md) for PS4, PS5, RTX 4060 and custom CPU/VRAM ceilings.
