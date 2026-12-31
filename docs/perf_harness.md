
## Scenario export and replay

A catalog record may name a `required_host` (the executable stem without a
directory or extension). `list` reports this field. Replay checks it before
opening the scene. When exporting a scenario that uses a project driver,
set this field while reviewing the catalog entry. For example, live Bistro
detail, Bistro terrain placement and Cinder Sound use the
[external sample host](map_nodes.md#which-host-to-use). Supply its path with
`--exe` and the original scene working directory with `--workdir`.
The ordinary `island-meadow` camera turn runs in `Benchmark`.

## Exclusive performance measurement and environment telemetry

Uninstrumented `bench` measurements must run on a quiet machine. The harness
checks system CPU, RAM and other GPU processes before priming, after priming,
and before and after **each** measured invocation. A busy or unverifiable
environment causes a nonzero exit, `"ok": false` and an `invalid_reason`
in `result.json`; **no valid benchmark summary is emitted**. Each
`environment_checks` entry includes its phase, CPU utilization, RAM
availability/usage, GPU process utilization (where supported), and reasons for
rejection. The comparison command rejects invalid benchmark reports.

Default fail thresholds are **20% system CPU**, **90% physical RAM used**,
or **5% utilization by an external GPU 3D/compute process**. These are
conservative hygiene thresholds, not a guarantee that the machine was idle
through every millisecond of the run. Browsers count whenever a browser GPU
process is doing significant 3D/compute work; an idle open browser does not
automatically invalidate results. GPU activity might also occur between
samples, so close games, browsers with GPU-heavy tabs, renderers, streaming
software, and other jobs before benchmarking.

Windows uses OS GPU Engine performance counters, Windows CPU counters, and
physical memory telemetry. Linux uses `/proc/stat`, `/proc/meminfo`,
and NVIDIA `nvidia-smi pmon` process utilization. Missing permissions,
unsupported GPU tooling (including non-NVIDIA Linux adapters), or unavailable
counters fail closed with `status: "unknown"`: do not treat those runs as
clean. Run on a supported telemetry setup for measured results. The gate
does not attempt to terminate unrelated applications.

# Agent performance harness (Benchmark + Nsight Graphics)

Tourmaline's `App` viewer and dedicated `Benchmark` executable share the same measured-frame contract: 10 internal warmup frames, a fixed benchmark timestep, and an explicit measured-frame budget. The Python standard-library harness `tools/perf_harness.py` runs this contract; it does **not** invent a second timing loop. It forces `--disable_control --bench <frames> --present immediate` for each invocation.

Requirements: Python 3.9+, a built `App` or `Benchmark`, cooked scene pak (or `.tapp`), and a GPU/driver capable of rendering it. Launch the harness from the repository root. The executable runs with its **build directory** as the working directory so staged shader and pak files resolve correctly (`--workdir` overrides this). Use `--exe` for the binary and either `--scenario` or `--pak` / `--project` for scene input. `Benchmark` has no viewer gameplay/audio extensions and refuses to start without `--bench`.


Build the dedicated CMake `Benchmark` target explicitly. It is separate from `App` and requires a cooked source; a graphical GPU session is still needed for measurements.

```powershell
cmake --build out/build/x64-Release --target Benchmark
python tools/perf_harness.py list
python tools/perf_harness.py bench --scenario bistro-ssr-stress --exe out/build/x64-Release/Benchmark.exe --repeat 5 --output out/perf/bistro
```

### GPU pass breakdown

Add `--bench-passes` to an App or Benchmark run with a positive `--bench`
budget. Through the Python harness use `--app-arg=--bench-passes`. Read the
`[gpu-passes]` JSON lines in each measured run's log after shutdown.
`frame` is the one-based measured submission index. `gpu_ms` is the GPU
frame duration. `passes` lists `[name, milliseconds]` pairs in execution order.
Keep duplicate names when summing work across cascades and mip levels.
A null duration means the timestamp pair was unavailable.

The recorder buffers samples in memory until shutdown and uses the existing
Vulkan timestamp queries. It skips warmup and leaves the last submissions in
flight. Check `[gpu-pass-coverage]` for the number of retired samples.
Passes on different queues can overlap. Compare whole-frame GPU time and
`Main` against a matched baseline to include work done inside the lit shader.
Use the separate `[perf] loop` distribution for end-to-end frame pacing.

**The bundled `bistro-ssr-stress` entry needs a separately cooked `content/paks/bistro.pak` next to the benchmark executable.** It is not provided by the Sponza demo release. In the App viewer, load your cooked scene, select a costly view, press **TAB**, enable UI cursor with **I** if necessary, select the **Benchmarks** tab, enter a label, subsystem and optional notes, and click **Export for benchmark**. The UI derives a stable slug from the label (adding `-2`, `-3`, … to avoid collisions) and appends to tracked `benchmarks/scenarios.json`; it does not let you type an arbitrary ID. Review and commit the catalog entry.

The exporter records the cooked launch identity (`--pak` with an optional `--scene` or `--scene-index`, or `--project` with the manifest’s entry scene), camera position/direction, supported `TOURMALINE_*` renderer values, optional viewer host flags, `--with=<csv>` and `--without=<csv>` pass-graph selections, and a measured-frame budget (120 by default). The exported pass list consolidates each direction into **one** argument because the CLI retains only the last occurrence of each option. It includes SSR, SSGI, volumetric fog, contact shadows, terrain, filtering, and postprocessing where matching startup controls exist; advanced live-only sliders are **not** replayed. Benchmark runs force auto exposure off. Check the JSON for missing settings before treating two exports as equivalent. See the [scenario catalog guide](../benchmarks/README.md) for schema details and source-controlled review practices.

During a scenario replay, the harness clears inherited `TOURMALINE_*` variables, applies the catalog pins, then applies any explicit repeated `--env TOURMALINE_NAME=value` overrides. It validates the scenario ID, its source flags, the scene files relative to the binary's working directory, and basic catalog structure before launch. `--scenario` cannot be combined with `--pak` or `--project`. The `--catalog` option selects a different JSON file; the default is the tracked catalog. On Linux, use the corresponding built `Benchmark` path and executable name (without `.exe`).

## Settings and comparisons

Benchmark logs a `[Settings] resolved` JSON record after the renderer
applies presets and startup overrides. The harness stores the selected
source, content digest, quality and GI presets, and effective settings
in `result.json`. It checks repeats at each resolution separately.
A changed INI file at the same path invalidates the comparison. Record
fresh baselines for results that predate this metadata.

## Optimized benchmarking

```powershell
python tools/perf_harness.py bench --exe out/build/x64-Release/App.exe --pak out/build/x64-Release/content/paks/bistro.pak --frames 120 --repeat 5 --output out/perf/base --env TOURMALINE_SSR=1
```

After a run begins, writes `result.json` and one `bench-NN.log` per invocation. The JSON contains the command, environment pins, raw per-run timings, median/mean/min/max frame milliseconds, and estimated FPS. Exit is nonzero if App fails, times out, or doesn't emit the expected `[perf]` line; agents must never treat empty results as success. Do not benchmark under a debugger, a capture tool, or with different shader optimization flags and compare as if the measurements were equivalent.

The per-run `loop_ms` object records wall-clock p50, p95, p99 and max
including presentation. `over60_frames` counts frames slower than
1000/60 ms. The GPU timer reports a separate `gpu_ms` distribution
with a mean and the same percentiles. `gpu_retired_frames` shows how
many measured frames actually retired with a fresh timestamp. For
example, a run of 356 frames with two still in flight normally has
354 GPU samples. Warmup submissions, missing measurements and frames
still in flight are excluded. With zero valid samples, the count is
zero and `gpu_ms` is absent.

The host uses the existing per-flight timestamps without enabling
per-pass instrumentation. The `[perf] cpu … wait … gpu …` line is
the final HUD moving average. Use `[perf] gpu retired` for the
distribution over the route. The host prints both after timing ends.

When all repeats include a distribution, `summary.median_loop_ms`
and `summary.median_gpu_ms` give the median of each reported statistic
across runs. Each run has equal weight. For example, the median GPU
p95 is calculated from one p95 per run. Older logs can omit these
fields. The `compare` threshold still applies to `summary.median_ms`.

Use the *same* scene, camera, workload pins, GPU, and build flavor when benchmarking A/B changes; record hardware and driver information separately.

```powershell
python tools/perf_harness.py compare --baseline out/perf/base/result.json --candidate out/perf/change/result.json --max-regression 5
```

Comparison returns exit code 2 if median frame time regressed more than 5% (or the provided threshold); mismatched frame budgets, scenario IDs, scene inputs, pins, and app arguments fail closed. The statistic is the median of the per-run **average frame times**, not per-frame GPU durations. To use `compare` for A/B code changes, keep the workload configuration identical. For regression tests on CI without a GPU run `python -m unittest discover -s tools/tests`.

## Faster development launches

Use `--lean` with App or Benchmark, or set `TOURMALINE_LEAN=1` for pak hosts.
This skips NVIDIA Streamline initialization (including DLSS and Reflex) and all
disk pipeline cache reads and writes, even with a custom cache directory.
The in-memory Vulkan pipeline cache, adapter capability checks, asset CRCs
and normal render passes remain active. A cold driver may spend more time
creating pipelines on first use. Exported benchmark scenarios record the flag.

Native `--bench` runs skip NVIDIA Streamline and its latency markers while
retaining the disk pipeline cache. Request a mode such as
`--env TOURMALINE_DLSS=quality` to benchmark DLSS. Interactive launches
keep the live DLSS selector available unless disabled with
`TOURMALINE_DLSS=off`, `--no-dlss`, `--lean` or `--capture`.
Record the startup path alongside timings when comparing older runs.
To keep DLSS available and skip only the disk cache, set
`TOURMALINE_PIPELINE_CACHE_DIR=off`. Normal startup validates the cache while
creating the device. Changes are saved once on clean device teardown.
A forced exit loses cache additions from that session.

Measure startup separately from the benchmark's steady-state frame times.
Set `TOURMALINE_HITCH_LOG=0.1` and time from before process creation through
the first `[HostHitch] f1 ` line on stderr. The line follows the first host
present call. It does not measure display scanout. Use the same pak, camera,
render settings and cache seed across repeated launches. Report warm and cold
cache runs separately.

## Warm runs (priming)

The first invocation after any shader or pipeline change pays **pipeline compilation** and first-use driver caches inside its measured frames — observed as 6.2 ms vs 1.6 ms medians on otherwise identical content. Bench mode therefore runs one **unmeasured priming invocation per distinct environment** before the measured repeats (a 12-frame run: enough for every pass to execute and compile, cheap enough to discard; see `PRIMING_BENCH_FRAMES`). Priming entries land in `result.json` under `"priming"` with their own logs (`warmup-*.log`) and are **never summarized**; a failed priming run fails the whole bench (the measured runs never start). The disk pipeline-cache save happens at process shutdown, outside the measured window.

Priming and measured launches must exit successfully and print one frame
average for the requested frame count. A host that logs pipeline statistics
at startup must also report shutdown. If a driver worker faults after the
frame average, check the raw exit code and log in `result.json`. A Windows
access violation (`0xC0000005`) invalidates the batch even when all timing
lines are present.

## Diagnosing a visible-window hitch

For a separate diagnostic run, append `--env TOURMALINE_HITCH_LOG=16.66`
to a bench command. Repeat in a different output directory with
`--env TOURMALINE_BENCH_HIDDEN=1` added. This second run starts with a
hidden SDL window and keeps the Vulkan surface, swapchain, acquire,
render, present, camera motion and frame budget. It requires a windowed
benchmark. Interactive sessions stay visible. A hidden run still needs
a graphics session. Its timing cannot establish visible frame pacing.
Keep the visible run as the player-facing result and use separate runs
without logging to measure throughput.

Editor and interactive hosts accept the same `TOURMALINE_HITCH_LOG`
threshold in milliseconds. `[FrameTiming]` splits a slow loop into event
and input processing, game update and drawing. The `poll` section includes
input tape playback, the timestep update and the frame arena reset. The
editor runs its tool update inside drawing. When SDL event polling and
handling exceed the threshold, match `[PollHitch]`
on the same frame. `pump` includes all SDL polling calls, including a
final empty poll. `dispatch` includes ImGui and host event handlers.
The two maxima show the longest call and handler. The hexadecimal event
type identifies the slowest handler. No input payload is logged.
Disable tracing for the final timing runs.

`[HostHitch]` reports host milliseconds for the current draw. The frame
number includes the ten warmup frames. `fence`, `readback` and `image`
are parts of `acquire`. Two GPU values describe the older flight that
retired during this acquisition.

- `retiredGpu` spans the frame's first and last GPU timestamps.
- `retiredGap` measures the time between the previous frame's final
  timestamp and this retired frame's first timestamp. A negative value
  means the measurement is unavailable. This interval can include queue
  waits, uploads and gaps in CPU submission.

The CPU and GPU intervals overlap. Adding them double-counts time.
If `fence` and `retiredGap` grow together while `retiredGpu` stays near
baseline, compare window visibility and submission timing before tuning
a shader. A short host `present` call can still be followed by a delay
on the GPU queue.

## Resolution scaling (`--resolutions`)

```powershell
python tools/perf_harness.py bench --scenario sponza-atrium --exe out/build/x64-Release/Benchmark.exe --resolutions 720p,1080p,1440p,4k --repeat 3 --output out/perf/scale
```

Runs one repeat-set per resolution and prints a `resolution_scaling` table: extent, render scale, median ms, estimated FPS, and **ms per megapixel** — how render time grows with the render extent. Presets: `720p 1080p 1440p 2160p 4k`; explicit 16:9 `WxH` values are accepted (the headless window is the 1920×1080 `FrameConfig` default and `TOURMALINE_RENDER_SCALE` is a single scale, so non-16:9 extents are refused, as is anything outside the engine's 0.25–2.0 clamp).

Two defaults make the study **measure pixels, not asset work**:

- **MSAA 2x** is the default AA load (`TOURMALINE_AA=msaa2x`), deliberately overriding a scenario's AA pin — the sponza-atrium canon pins `AA=off` for golden determinism, but a scaling study fixes its AA. An explicit `--env TOURMALINE_AA=...` wins.
- **Asset quality is pinned to the 1080p reference**: the texture streamer's wanted-mip demand scales with the render extent (higher resolutions legitimately demand higher-quality textures), so each resolution pins `TOURMALINE_TEXSTREAM_MIP_BIAS=log2(render_scale)` to cancel that. Override with `--env TOURMALINE_TEXSTREAM_MIP_BIAS=...` (e.g. `0`) to measure native per-resolution quality instead.

`compare` understands multires results: it compares **every** resolution and fails (exit 2) if any one regresses beyond the threshold — exactly the behavior scaling studies exist to protect. `result.json` carries per-resolution groups under `"resolutions"` (runs, per-res environment, summary); the headline `"summary"` is the native-scale (1080p) entry.

## Cull baselines (`cull` mode) — GPU-driven renderer correctness

The cull mode checks the Main GPU Scene candidate verdicts of a saved
scenario. Pin a static camera and keep the cook, backend and startup
settings fixed. To record a private baseline and compare it again, run

```powershell
python tools/perf_harness.py cull --scenario sponza-atrium --exe out/build/x64-Release/Benchmark.exe --baseline-dir out/perf/cull-check --update
python tools/perf_harness.py cull --scenario sponza-atrium --exe out/build/x64-Release/Benchmark.exe --baseline-dir out/perf/cull-check
```

The renderer records frame 12 by default (`--cull-frame`, minimum 2).
Allow at least one full flight rotation after that frame. When its fence
signals, the renderer reads that flight's verdicts before reusing storage.
A missing dispatch, unwritten verdicts or absent readback fails the run.

The `gpu-scene-candidates-v1` schema records the path, frame, candidate
count, visible count and ordered `[slot, generation, visible]` triples.
Rejected dense entries can carry the invalid-slot sentinel. The path is
`leaf-ranges`, `fused` or `hierarchy`. The scope ends before meshlet and
temporal Hi-Z rejection. Use pixel checks for final image correctness.

The default location is
`benchmarks/cull_baselines/gpu-scene-candidates-v1/<scenario>.json`.
The parent directory retains historical filter push-order baselines.
Review any `--update` diff before committing it. Exit codes are 0 for
match or update, 2 for mismatch and 1 for missing data or failed runs.

Direct `--pak` and `--project` runs also scrub inherited `TOURMALINE_*`
variables. Use explicit `--env NAME=value` pins or saved scenario settings.

## Nsight GPU Trace

```powershell
python tools/perf_harness.py trace --exe out/build/x64-Release-ShaderDebug/App.exe --pak out/build/x64-Release-ShaderDebug/content/paks/bistro.pak --ngfx "C:/Program Files/NVIDIA Corporation/Nsight Graphics/host/windows-desktop-nomad-x64/ngfx.exe" --frames 120 --shader-debug --output out/perf/trace
```

The harness starts NVIDIA's **GPU Trace Profiler** after ten presents.
It passes one frame limit (`--limit-to-frames=10` by default) and
`--auto-export`. Use `--trace-frames 2` for a short trace. Nsight selects
the local target by default. An explicit `--platform Windows` selects
`Windows (x86_64)` in the profiler.

Check `trace-01.log` for the export location or a counter access error.
The harness reports the process exit status. Inspect the exported trace
for occupancy, stalls and shader activity, and use a separate uninstrumented
benchmark for frame times. See [NVIDIA GPU Trace CLI](https://docs.nvidia.com/nsight-graphics/UserGuide/gpu-trace-overview.html).

## Nsight Graphics frame capture / shader debugging

```powershell
python tools/perf_harness.py capture --exe out/build/x64-Release-ShaderDebug/App.exe --pak out/build/x64-Release-ShaderDebug/content/paks/bistro.pak --ngfx-capture "C:/Program Files/NVIDIA Corporation/Nsight Graphics/host/windows-desktop-nomad-x64/ngfx-capture.exe" --capture-frame 20 --shader-debug --output out/perf/capture
```

`ngfx-capture` requests one frame after warmup, saves into the chosen output directory and produces the accompanying process log. Open the graphics capture in Nsight Graphics to inspect Vulkan draw/dispatch resources, bound shaders, and source correlation. See [NVIDIA Graphics Capture CLI](https://docs.nvidia.com/nsight-graphics/UserGuide/graphics-capture-cli.html). Captures and GPU Trace are *different* Nsight activities.

**Shader symbols:** Before profiling, configure a separate optimized-symbol build:

```powershell
cmake -S . -B out/build/x64-Release-ShaderDebug -G Ninja -DCMAKE_BUILD_TYPE=Release -DTOURMALINE_SHADER_DEBUG=ON
cmake --build out/build/x64-Release-ShaderDebug --target App
```

This retains release `-O3` SPIR-V codegen but adds DXC `-Zi -fspv-debug=vulkan` debug tables. The CLI's `--shader-debug` **checks the build's CMakeCache**, it cannot switch debug info on at runtime. The engine additionally probes NVIDIA's device diagnostics extension for shader crash symbolication; `TOURMALINE_AFTERMATH=0` is its runtime kill switch. Some HLSL Debug builds retain optimized overrides due to known driver bugs; prefer the optimized shader-debug build for representative GPU performance.

## Agent contract and limitations

Use `--env TOURMALINE_NAME=value` repeatedly for controlled A/B pins; use `--app-arg=--no-vfs` etc. for extra App args. Once an invocation starts, the harness writes structured JSON even when the process fails or times out (argument/validation errors stop before report creation). This CLI invokes local proprietary Nsight binaries; it cannot run the GPU profiling stages on headless Linux CI without supported NVIDIA hardware. Do not compare performance reported during capture/trace against uninstrumented benchmark results. Artifact creation and source correlation must be verified by opening the captured trace; a launcher exit of zero is not proof that a valid GPU trace was exported.

The renderer's `--capture` option is the RenderDoc-safe Streamline/Optick
disable configuration, independent of Nsight's capture CLI. Nsight uses the
same benchmark startup policy. Use `--app-arg=--no-dlss` to suppress
Streamline even when a scenario explicitly requests DLSS.

