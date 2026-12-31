# Agent CLI manual: inspection, pixels and comparisons

This is the discoverable CLI entry point for coding agents. Read it before
inspecting cooked content or interpreting rendering regression results.
Commands are run from the **repository root**. Paths below are examples.

For offline asset hulls, tree normals and placement stamps, see the [isosurface baker](isosurface_baker.md).

For headless `.tour` edits over stdin or authenticated TLS, see the
[editor CLI](editor_cli.md).

For offline Level editing, local commits and sparse page history, see
[WorldPages](world_pages_cli.md).

For solar cubemaps, authored pin positions and sparse DDGI district jobs,
see [World probe baking](world_probes.md).

## Principles

- Prefer headless queries. Do not launch the editor, GUI pak browser, or
  Vulkan renderer just to enumerate packaged content.
- stdout carries results; stderr carries diagnostics. Use `--json` for one
  structured document and `--jsonl` for a stream of independent records.
- Quote patterns (especially `*`, `**`, `?`, `|`) so the shell does not
  expand them before the tool receives them.
- A zero exit code means success; inspect nonzero exits rather than ignoring
  them after pipelines. Bash: `set -o pipefail`. PowerShell: check
  `$LASTEXITCODE` for native processes. Empty matches are not corruption.
- `.tapp` is an appmanifest v2 **release pointer**; `#ids` asset identities
  live in each SMPA `.pak`. Distinguish logical assets (`assets`) from
  physical TOC pages (`entries`); one logical identity need not map to
  a single TOC page.
- Listing metadata is cheap relative to decoding payloads; `validate
  --deep` explicitly walks every stored page CRC.
- Tools do not modify source assets or cooked packages. The project
  pipeline's `Project ids` and `Project explain` may reconcile asset
  registry state: they are **not** equivalent to these read-only queries.

## Vegetation alpha coverage

Build the standalone engine tool with Ninja. Building `Import` also builds
`CutoutMips`. Use a source image with an alpha channel and the cutoff the
material will actually test.

```powershell
cmake --build out/build/x64-Release --target CutoutMips
out/build/x64-Release/CutoutMips.exe Sprays.png Sprays.coverage.ktx2 --grid 4x2 --cutoff 0.41 --min-cell 4 > coverage.csv
out/build/x64-Release/CutoutMips.exe BeachGrass.png BeachGrass.mask.ktx2 --grid 2x1 --cutoff 0.38 --alpha-mask 256
```

The grid counts columns and rows, defaulting to a single sprite. It must
divide the input exactly. Each sprite has an independent reference area
measured at mip zero. The tool builds an ordinary sRGB colour chain, then
uses a histogram of bilinearly filtered alpha to match that area at each
eligible level. The CSV lists the target, original and adjusted fractions
and applied gain for each cell. The reported values precede optional block
compression and exclude trilinear interpolation between levels.

- `--min-cell 4` corrects down to four texels on the shorter cell axis.
  `1` includes single texels and `0` disables the correction. The base image
  and merged atlas tail retain their original alpha. A constant cell can
  only pass or fail as a whole.
- `--samples 4096` sets the longest side of the sampling grid across the
  whole atlas. The supported range is 1–8192. `--cutoff` defaults to 0.5.
- `--format rgba8` is the default. `bc3` and `bc7` also carry alpha.
  Point the material at the generated KTX2 before importing. Use `--force`
  to replace an existing output.

- `--alpha-mask 256` writes only the alpha of the corrected RGBA8 chain
  to a linear R8 texture. Use this option on its own without `--format`.
  It keeps the largest mip whose longer side fits the limit, then all
  smaller levels. A 1024×512 source yields 256×128 and uses 43,691 bytes
  of texels including mips. The top output level must still have separate
  cells. CSV levels count from the output base. Sample **red** for opacity
  and keep the original colour texture for shading and close detail.

See [grass and canopy settings](ecotope_palette.md#vegetation-cutouts) for
the terrain cook and the optional depth mask.

## Geometry visual search and image fabbing (Pillow, offline-first)

Generate signed-axis material capture atlases with
`tools/geometry_capture_atlas.py` (PR #89), then build a descriptor index
and query it using `tools/asset_reverse_search.py`:

```bash
python tools/geometry_capture_atlas.py content/models --output out/geometry-atlas
python tools/asset_reverse_search.py index --atlas out/geometry-atlas --output out/search.json
python tools/asset_reverse_search.py search --index out/search.json --geometry content/models/rock/rock.geometry --size-ratio 1.5 --json
python tools/asset_reverse_search.py describe --index out/search.json --asset rock.geometry
python tools/asset_reverse_search.py fab --index out/search.json --asset rock.geometry --output out/fab/rock
```

Search accepts `--geometry`/`--mesh`, an indexed `--asset`, or a
single-view `--image`. Its ranked output includes eight dimension scores
(shape, color, normal, roughness, metallic, occlusion, emissive, size).
`fab` generates a local JSON description/prompt plan by default; only
`--execute` invokes a paid image API with `OPENAI_API_KEY`. See
[geometry capture](geometry_capture_atlas.md) and
[reverse search/fabbing](asset_reverse_search.md) for limitations and
data contracts. These commands are asset analysis tools, not cooked
package inspectors or 3D mesh generators.

## tourinfo: package explorer

`tools/tourinfo.py` reuses the SMPA and IDTR readers/decoders in
`tools/pak_browser.py`. Python standard library is sufficient for package
metadata, identities, and CRC validation; optional `pip install lz4`
is needed to inspect a compressed payload. No Qt or Vulkan needed.

```bash
python tools/tourinfo.py build/content/paks/game.tapp
python tools/tourinfo.py summary build/content/paks/game.tapp --section entry,paks,kinds --json
python tools/tourinfo.py paks build/content/paks/game.tapp --json
python tools/tourinfo.py assets build/content/paks/game.tapp --kind texture -g 'textures/**' --jsonl
python tools/tourinfo.py entries build/content/paks/game.tapp --regex 'terrain|foliage' -i --paths
python tools/tourinfo.py entries build/content/paks/game.tapp --kind mesh --sort size_stored --desc --limit 15
python tools/tourinfo.py inspect build/content/paks/game.tapp --path '#ids' --jsonl
python tools/tourinfo.py validate build/content/paks/game.tapp --deep --json
```

`-g/--glob` matches the **entire logical path**: `*` stops at `/`,
`**` crosses directories, and `**/` also matches zero directories.
`--regex` searches the logical path (Python regular expressions);
`-i` affects both. Repeated filters within a family are OR; glob,
regex and kind families combine with AND. `--kind` accepts repeated
or comma-separated names; `--fields` selects record columns.
`--sort`, `--desc`, and `--limit` constrain output.

For Unix pipelines:

```bash
python tools/tourinfo.py entries game.tapp --jsonl |
  jq -r 'select(.kind == "texture") | .path'
python tools/tourinfo.py assets game.tapp --paths |
  rg -i 'metal|roughness|normal'
python tools/tourinfo.py entries game.tapp -g '**/normal*' --jsonl |
  python tools/tourinfo.py inspect --stdin --jsonl |
  jq -c 'select(.decoded.ktxMagicOk == false)'
```

`inspect --stdin` accepts a JSONL record with `pak` and one of
`slot`, `path`, or `id`; the `entries --jsonl` output contains
both `pak` and `slot` for unambiguous inspection. Other records
may not resolve one-to-one; prefer slots when inspecting pages.

Data shape: `assets` carry catalog `id`, `kind`, `path`, `scene`,
pak name and mount index; `entries` carry page `slot`, `offset`,
`size_stored`, `codec`, `content_crc`, and VFS visibility. JSON
record commands emit `{"schema_version":1,"command":"...","items":[...]}`;
JSONL emits one record per line. A single summary/validation emits a
JSON object. The schema is v1; integrations should use field names, not
text-column positions. CLI errors are emitted to stderr, exit 2; deep
validation failure exits 1. `--jsonl` is line-delimited output, not a
promise of O(1) archive memory use: current parser reads each pak image.

The old `python tools/pak_browser.py --cli-dump|--cli-validate <path>`
remains available and is useful as a compatibility reference. The
optional GUI needs PyQt6. See `docs/pak_vnext.md`.

## Project and provenance tooling

```bash
Project validate --project ./mygame --recipe game.tourrecipe
Project status --project ./mygame
Project explain --project ./mygame --recipe game.tourrecipe --id 0x1234
```

These commands are part of the C++ project pipeline (see
`tools/project/main.cpp`, `docs/content_as_code.md`).
`Project validate` resolves ownership and mount order without cooking;
`Project status` reports imported-source freshness. `explain` resolves
the asset's origin and stale causes but **may reconcile/tombstone registry
entries**, so do not run it as a supposedly pure read-only operation.

## Pixel inspection / screenshot comparisons

Use `tools/pixel_compare.py` when comparing images cross-platform.
It uses Pillow to decode RGB pixels. PNG byte hashes are not a reliable
pixel comparison: two PNGs may encode identical pixels differently.

```bash
python -m pip install pillow
python tools/pixel_compare.py before.png after.png --json
python tools/pixel_compare.py before.png after.png --stride 1 --threshold 12 --diff-out out/diff.png
printf 'before.png\tafter.png\n' | python tools/pixel_compare.py --stdin --jsonl |
  jq 'select(.difference_fraction > 0.01)'
```

The threshold measures the *sum* of absolute RGB channel deltas per
sampled pixel (range 0..765). Default threshold is 6, stride is 2
(sample every other row and column); stride 1 examines every pixel.
`--white-min N` also counts reference pixels with every channel >= N.
JSON output includes decoded RGB SHA-256 for each image, dimensions,
sample counts, changed fraction, average delta and an optional map path.
The map marks changed sampled pixels red. Zero = no threshold-exceeding
pixel differences, 1 = differences, 2 = invalid input/IO, 3 = no Pillow.
Image dimensions must match.

**Existing Windows tool:** `tools/compare_screenshots.ps1` is
PowerShell/System.Drawing-only and remains supported on Windows for
historical runs, `-Reference`, `-Compare`, `-Threshold`, `-Stride`,
`-WhiteCount`, and `-DiffOut`. Prefer the new Python tool for
JSONL pipelines or cross-platform automation; do not silently change
the threshold or stride while comparing baseline results.

**Golden capture:** `tools/golden_capture.py` launches App to produce
a *fresh* screenshot, hashes **decoded pixels**, and compares against
GPU/driver-keyed `tools/golden_hashes.txt`. It needs a working GPU and
Pillow. Run it for GPU regression gates, not the static two-image
comparator. Update baselines only after reviewing visual differences.

**Benchmark comparison:** `tools/perf_harness.py compare --baseline
<result.json> --candidate <result.json> --max-regression 5`
compares medians of per-run average frame times while refusing
incompatible work configurations. It is not a pixel comparison. Its
`cull` mode compares exact cull verdict JSON baselines (see
`docs/perf_harness.md`).

**HZB visualization:** `tools/hzb_csv_to_images_v2.py` converts
captured HZB values to images, reports per-mip statistics, and can
verify MIN reduction. It is a diagnostic visualizer rather than an
A/B screenshot comparator; its NumPy/Pillow dependencies are separate
from `tourinfo`.

**Freeze culling** in App with **Tab → Freeze culling** or **Ctrl+F**.
For a moving benchmark set `TOURMALINE_FREEZE_CULL=1`. The selection
frustum and LOD eye stay at the start while the raster camera moves.
With Hi-Z enabled, the capture frame retains terrain-only depth for
placements and the scene seed for meshlets. Moving the camera reuses
those pyramids with their original projections and sample grid. Geometry
hidden at capture can stay missing when you fly around a ridge. Streaming,
animation, lighting and shadow views continue to update. The snapshot stores
visibility inputs. A render extent change or
world teardown releases the snapshot. Capturing can hitch on the first
use of the debug shader and allocation of a terrain pyramid (~24 MiB at
2880x1620). Live frames never build this extra snapshot.
Use this to inspect selection boundaries and return to live culling
before measuring normal frame cost. **Ctrl+T** splits scene, terrain
and placement depth costs from motion vectors.

For fog comparisons in App, choose **Tab → Quality → Atmosphere →
Fog mode**. Off, Analytic and On (volumetric) select the active mode.
Volumetric requires the pass at startup. The World tab contains the
parameters of the selected tier. Debug views suppress fog.

**Reimport island geometry** after updating the mesh processor with
`python tools/island_import.py --bin <build-dir> <path-to-Island.gltf>`.
This regenerates derived files beside the source using the same six
LOD targets as the island population tool. Run Cook and Pak for the
world afterwards. The command leaves the authored population alone.

## GUI input emulator: scriptable smoke tests

`tools/input_emulator.py` accepts **JSONL event scripts** or a pipe and
defaults to **validation only**, never desktop input. Use this to script
repeatable editor/viewer interaction, with a human-controlled active window.
Validation requires only Python; live execution currently requires Windows
and `pip install pyautogui pygetwindow`.

```bash
python tools/input_emulator.py validate tools/input_example.jsonl --json
cat tools/input_example.jsonl | python tools/input_emulator.py run --stdin --dry-run --jsonl
python tools/input_emulator.py run tools/input_example.jsonl --execute --window Tourmaline
```

Actions: `key`, `key_down`, `key_up`, `wait`, `move`,
`click`, `scroll`, `text`, and `screenshot`. Sample JSONL:

```jsonl
{"action":"key","key":"tab"}
{"action":"key_down","key":"w"}
{"action":"wait","seconds":0.25}
{"action":"key_up","key":"w"}
{"action":"screenshot","path":"out/input-smoke.png"}
```

Coordinate events use desktop screen pixels. `--execute` requires
`--window` and checks the currently foreground window before **each**
action. Input scripting has fixed action/field allowlists, 1000-event
and 60-second accumulated wait budgets, no shell execution, balanced
key-down/up validation, mouse-corner failsafe and key release in a
`finally` block. Do not use it to send input to unattended or unknown
desktop windows. If the process loses focus mid-script, it fails rather
than clicking the wrong target. Live input does not work in headless CI;
use `validate` there.

## project_init: name-and-path project scaffolding

Tourmaline already owns project creation in the **native** `Project init`
command: it mints and preserves the persistent GUID in `project.tourproj`,
creates `content/models`, `content/scenes`, `.tourmaline`, `paks`,
and writes native build defaults. **Do not implement a second GUID or
marker format.** The new `tools/project_init.py` is the agent-facing
scaffolding wrapper around that canonical executable.

```bash
# Preview a new named project at an arbitrary destination (zero writes):
python tools/project_init.py --name "My Game" --path ~/games/my-game \
  --recipe-name game --pak world --bake-gi off --bake-cubemaps off \
  --dry-run --json

# Create it (choose the native Project binary from your build):
python tools/project_init.py --name "My Game" --path ~/games/my-game \
  --project-exe out/build/linux-Release/Project \
  --recipe-name game --pak world --readme --gitignore --json

# Create and import a model plus its existing authored .tour scene:
python tools/project_init.py --name "Test World" --path ~/games/test-world \
  --project-exe out/build/linux-Release/Project \
  --from-gltf /assets/world.glb --from-scene /assets/world.tour \
  --bake-gi on --json

# Explicitly adopt an existing project (keeps identity and existing files):
python tools/project_init.py --name "Existing Project" \
  --path ~/games/existing --adopt --recipe-name game --json
```

The wrapper creates `<recipe-name>.tourrecipe` with recipe grammar v1,
`entry content/scenes/main.tour` and one `[pak world]` by default.
Flags `--name`, `--path`, `--recipe-name`, `--pak`,
`--entry-scene`, `--bake-gi on|off`, `--bake-cubemaps on|off`,
`--from-gltf`, `--from-scene`, `--readme`, `--gitignore`, and
`--no-recipe` customize the scaffold. On `--from-scene`, the entry
references the native seed destination `content/scenes/<source>.tour`.
Scene seeding requires `--from-gltf` because the native implementation
repoints the imported geometry. Without a real, valid entry scene, the
recipe is **only a scaffold**: `Project validate/build` will refuse
the unresolved artifact. The CLI reports `scene_ready=false`; it
does not claim a ready-to-cook project.

New projects may target a fresh directory or empty folder. Existing
projects require `--adopt` and a matching name/valid marker GUID;
the tool **never overwrites** existing recipes, README or .gitignore.
Use `--dry-run --json` first for unattended automation.
The native binary can be passed with `--project-exe` or found on
PATH / common repo build paths. Exit 0 = scaffold succeeded; 2 =
bad arguments, missing executable, native init error or unsafe write.
A failure during native import may leave a partly initialized project
from the canonical init; inspect it rather than blindly deleting it.


## tourinit: native C++ project scaffolding

`tourinit` is a **compiled native CLI** backed by the reusable
`tourmaline::tooling` **STATIC** CMake library. It calls the canonical
`project_pipeline` initialization/import/scene-seeding functions;
no Python or GUI is required to run it.

```bash
cmake --build out/build/linux-Release --target tourinit

out/build/linux-Release/tourinit \
  --name 'Forest Game' --path ../projects/ForestGame \
  --recipe forest --pak world --entry content/scenes/main.tour --json

out/build/linux-Release/tourinit \
  --name 'Forest Game' --path ../projects/ForestGame \
  --from-gltf /assets/forest.glb --from-scene /assets/forest.tour --json

# Inspect the creation plan without changing the disk:
out/build/linux-Release/tourinit --name Demo --path ../projects/Demo \
  --dry-run --json
```

Optional flags: `--bake-gi`, `--bake-cubemaps`,
`--no-gitignore` and `--adopt` (explicitly use an existing project
directory without rewriting authored files or a valid GUID).
CLI exits 0 success, 1 initialize/import error, 2 argument error.
The generated `.tourrecipe` is **syntactically valid** but an empty
scaffold is **not cookable** until a real scene `.tour` and referenced
glTF/geometry are authored/imported; `ready_to_build` only indicates
entry file existence, not successful plan resolution. Use
`Project validate --project <path> --recipe <recipe>` before cooking.

For a Python entry point, `python tools/project_init.py --name Demo --path ../projects/Demo --project-exe out/build/linux-Release/Project --json` delegates to the existing native `Project init` executable. That helper is useful for shell automation but **not statically linkable**; use `tourinit` or `InitializeProject` for native consumers.

## Statically linkable tooling functions (C++20)

For native code, use the `tourmaline::tooling` CMake target and
`#include <tourmaline/tooling.h>`. The public API provides:

- `InitializeProject` (project marker/recipe scaffold; canonical GUID)
- `ReadPackageSnapshot` (native file-backed SMPA TOC, IDTR, manifest)
- `DiffPackageSnapshots` (pure stable-ID/page comparison)
- `BuildCapturePlan` (validated invocation and renderer pin overrides)
- `CompareRgb8` (decoded RGB8 pixel-difference kernel)

**Complete API examples, failure contracts, and static-link caveats:**
[docs/tooling_api.md](tooling_api.md). This is an in-process, C++ API,
not a shell wrapper. Existing Python `tourinfo.py`,
`tourdiff.py` and `tourcapture.py` are still available; live
capture orchestration and JSONL frontends have not yet been ported
to C++.

## tourdiff: compare cooked releases without filename churn

`tools/tourdiff.py` compares SMPA `.pak` files or appmanifest v2
`.tapp` releases. Asset identities are matched by persistent `#ids`
ID (kind, path, scene, owning mount index); physical pages by mount
index, kind and TOC path (slot, CRC, codec, stored length). Changing
content-addressed pak filenames alone is ignored, but mount order
changes are meaningful. Page changes do **not** prove which logical
asset changed: query `--scope assets` and `--scope pages` separately.

```bash
python tools/tourdiff.py before.tapp after.tapp --json
python tools/tourdiff.py before.tapp after.tapp --scope assets --jsonl | jq .
python tools/tourdiff.py before.tapp after.tapp --scope pages -g 'textures/**' --jsonl |
  jq 'select(.status == "modified") | {path, before, after}'
python tools/tourdiff.py before.pak after.pak --regex 'mesh|lod' -i --kind mesh
```

Use `--scope all|assets|pages` (default `all`), `-g/--glob`,
`--regex`, `-i`, `--kind`, `--status`, `--limit`,
`--include-unchanged`, `--json` and `--jsonl`. Exit 0 = no matching
changes; 1 = changes; 2 = invalid/corrupt input. A `--limit` never hides
the exit status. **CRC metadata is compared, not independently verified**:
run `tourinfo validate <path> --deep` for full integrity checks.

## tourcapture: reproducible screenshot regression

`tools/tourcapture.py` launches the built `App` or `Benchmark`
using `--disable_control --bench N` and the pinned
`TOURMALINE_CAPTURE` frame. It runs from the executable directory,
scrubs inherited `TOURMALINE_*` variables, turns off AA and auto
exposure by default and records camera/renderer pins. It refuses
stale screenshot exports; Pillow hashes *decoded* RGB pixels.

```bash
python -m pip install Pillow
python tools/tourcapture.py --exe out/build/linux-Release/App \
  --project content/paks/game.tapp --frames 64 --capture-frame 48 \
  --camera-pos 0,2,-4 --camera-fwd 0,0,1 --gpu-tag 'GPU_driver' \
  --output out/captures/base --json

python tools/tourcapture.py --exe out/build/linux-Release/App \
  --project content/paks/game.tapp --frames 64 --capture-frame 48 \
  --camera-pos 0,2,-4 --camera-fwd 0,0,1 --gpu-tag 'GPU_driver' \
  --baseline out/captures/base/capture.json \
  --output out/captures/candidate --json

jq '.comparison.difference_fraction' out/captures/candidate/capture.json
```

Output: `capture.png`, `capture.json`, `app.log`, and optional
`diff.png`. If the renderer logs a streamed texture pool allocation failure,
the tool keeps the screenshot for diagnosis and returns 1 with `app_failed`.
That run cannot serve as a baseline. A strict `--baseline` requires matching frame budget,
capture frame, scene selection, renderer environment pins, extra App
flags and explicit GPU+driver tag. Releasing updated content remains
valid; unpinned GPU/driver baselines are refused. Alternatively
`--reference-image some.png` performs an **unverified manual** compare.
Use `--env=TOURMALINE_NAME=value` and `--app-arg=--no-dlss` for
explicit pins. `--dry-run --json` plans without launching or writing.
Existing output captures require explicit `--overwrite`.

Exit 0 = captured or equal; 1 = pixel difference or App failure;
2 = invalid/incompatible inputs; 3 = missing Pillow; 4 = no new
screenshot; 5 = timeout. Actual capture needs a real GPU/display.
Mocked capture tests in CI require no GPU.


## Suggested next agent CLIs (not yet implemented)

Ordered by value to the project; these are proposals, **not existing commands**:

1. **`tourdeps`** — query forward/reverse asset dependencies, with
   `why` and `affected` queries before recooking.
2. **`tourdoctor`** — read-only project diagnostics with structured
   source-location errors and suggested fixes.
3. **`tourshaders`** — enumerate SPIR-V bindings, metadata and variants
   without requiring a Vulkan device.
4. **`tourtrace`** — normalize Nsight, benchmark and cull artifacts into
   queryable JSONL without inventing GPU timings.
5. **`tourasset`** — bounded, typed extraction by persistent asset ID.

Keep implementations small, bounded and directly composable. Favor one
reusable core parser/decoder over multiple inconsistent pipelines.

## Testing

```bash
python -m unittest discover -s tests -p 'test_tourinfo.py' -v
python -m unittest discover -s tests -p 'test_tourdiff.py' -v
python -m unittest discover -s tests -p 'test_tourcapture.py' -v
# Native API (after configuring the CMake build):
cmake --build out/build/linux-Release --target ToolingApiTests
ctest --test-dir out/build/linux-Release -R '^tooling_api_tests$' --output-on-failure
python -m unittest discover -s tests -p 'test_project_init.py' -v
python -m unittest discover -s tests -p 'test_pak_browser.py' -v
python -m unittest discover -s tests -p 'test_pixel_compare.py' -v
python -m unittest discover -s tests -p 'test_input_emulator.py' -v
python -m unittest discover -s tools/tests -v
```

These tests run without a GPU. Install Pillow for the image tests.
A rendering regression run additionally needs a working graphics
environment, matching scene and driver, and a fresh capture.

## Replayable snapshot sequences

**Use the supported agent CLI:** [agent_snapshot_cli.md](agent_snapshot_cli.md)
documents all commands, machine-readable JSON, exit statuses, BYOC
boundaries, capture provenance, input replay and failure diagnosis.

```sh
# Preview the Windows demo command. Remove --dry-run to record on a GPU.
python tools/toursnapshot.py record --app out/build/x64-Release/App.exe \
  --project out/build/x64-Release/content/paks/sponza_10.tapp \
  --output out/agent-a/frames --frames 123 --keyframe-interval 60 \
  --seed 42 --code-id my-game-build --dry-run --json

# After recording, run CPU-only checks on PNGs or raw RGBA8 + JSON pairs.
python tools/toursnapshot.py verify out/agent-a/frames --json
python tools/toursnapshot.py inspect out/agent-a/frames --json
python tools/toursnapshot.py extract out/agent-a/frames \
  --frame 61 --output out/frame61.json --json
python tools/toursnapshot.py compare out/agent-a/frames \
  --frame 61 --candidate out/agent-b-state.json --json
python tools/toursnapshot.py compare-sequence out/agent-a/frames \
  --candidate out/agent-b/frames --json
python tools/toursnapshot.py input-tape out/agent-a/frames \
  --output out/replay.tinp --json
```

`--json` writes exactly one result object to stdout, and `record`
redirects App output to a log. Exit 0 = success, 1 = invalid artifact or
runtime failure, 2 = valid comparison differs, 64 = CLI usage error.
The lower-level `tools/snapshot_sequence.py` decoder and
`tools/perf_harness.py snapshot` remain supported for existing scripts.
For the `tsNp` PNG wire format and engine scene-state scope, see
[snapshot_sequences.md](snapshot_sequences.md).

### Checking indirect light

In App, use **Debug → Debug view** or set `TOURMALINE_DEBUGVIEW` for a capture.
The dropdown and Quality shortcuts gray out inactive sources. Hover a disabled
row for the reason. Headless pins can force a readout for diagnostic runs.
The menu checks whether a source can contribute. A valid source can still
miss individual pixels or the entire camera frustum.
Use single-sample depth, the same manual exposure, and the same camera for comparisons.

- `clay` shows matte gray surfaces under sunlight, shadowed local lights and ambient illumination. Local lights use the same tiled visibility lists as Lit, including receiver masks on meshes.
- `light_tiles` shows the local-light counts from the Forward+ surface lists, excluding reflection probes. Magenta indicates a full tile. `light_cost` tests candidates against the depth receiver and scores each light in range and cone as one unit, plus two for a shadow tile, one for a spot cookie and one for a light function. The scale runs from green at one to yellow at four and red at eight. These estimates omit material response, channel linking and occlusion. Use timestamps to measure GPU cost.
- `rtworld` shows proxy hulls with textured terrain. Use `rt_proxy` for actual ground triangles. `rt_probe` and `rt_probe_raw` compare filtered and raw camera-path lighting.
- `ddgi_clay` shows probe irradiance times coverage and strength on a neutral diffuse receiver. Select DDGI as the ambient source. `ddgi_cascades` shows fine (green), coarse (blue) and baked (red) coverage. By default only live fine and fine baked pages contribute. Set `TOURMALINE_DDGI_FINE_ONLY=0` for the multi-level comparison. Magenta in the field readouts means no valid probe. A missing bake can produce a completely magenta baked readout.
- The headless `ssgi_clay` override runs the screen-space trace even with DDGI selected, if the diffuse pass is available. It shows incident bounce weighted by hit confidence and intensity. The source radiance is the lit scene, including its current ambient lighting. This is a preview, not a second contribution added in Lit. Use the signed contribution view to inspect ambient replacement.
- Both clay readouts isolate indirect light on opaque depth, including terrain and masked tree placements. Sky and missing contributions are black. **Clay exposure (EV)** is shared and defaults to 0 EV, matching the camera's held exposure. Use `TOURMALINE_GI_CLAY_EV=2` for a brighter diagnostic in dark interiors. The range is −6 to 12 EV. The gain has no effect on Lit.
