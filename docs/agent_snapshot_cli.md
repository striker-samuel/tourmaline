# Recording and verifying snapshot sequences

## Scoped GPU capture (default)

Snapshot recording defaults to **scoped** capture: a reusable device-local
buffer with space for 15 tightly packed RGBA8 frames. Each frame's
`TonemapCapture` output is copied by a render-graph transfer pass
(`vkCmdCopyImageToBuffer`) directly into its assigned GPU-buffer offset.
The render graph provides the color-attachment -> transfer-source layout
transition and GPU dependency; no CPU wait, allocation or image readback
occurs in the per-frame capture path. The matching scene state, RNG and
inputs are retained on the CPU at the original simulation tick.

After 15 frames or a shorter final batch, the host waits for submissions
and downloads the used buffer range. It uses one staging transfer when
the batch fits the default 256 MiB cap and multiple transfers for larger
batches such as 4K. The host writes PNGs or RGBA8/JSON pairs synchronously
at the batch boundary, then reuses the buffer.

Use `--snapshot-capture=legacy` in App or `--capture-mode legacy`
in `tools/toursnapshot.py record` for the original synchronous per-frame
image download path. The default is `scoped`.

**Lossless raw output:** `App --snapshot-format=raw` or
`python tools/toursnapshot.py record --output-format raw` writes
`Frame_0001.rgba` (tightly packed RGBA8, row-major, top-to-bottom) and
`Frame_0001.json` instead of a PNG. The sidecar carries the same
keyframe/delta, RNG, input, pixel hash and previous-payload hash as the
PNG's `tsNp` chunk. `toursnapshot.py verify|inspect|extract|compare`
recognizes either a homogeneous PNG sequence or a homogeneous raw sequence;
raw verification checks exact byte length and pixel hash without Pillow.
Raw capture avoids PNG compression entirely, but increases disk use.

Scoped capture uses about `15 * width * height * 4` bytes of device-local
storage plus a host-visible staging allocation. A change in capture
resolution during a sequence fails the recording.

For direct extraction of the original per-PNG `tsNp` JSON record (including
keyframes or delta patches), see [PNG metadata extraction](png_metadata_cli.md).

## Commands at a glance

| Command | Purpose | Needs GPU? |
| --- | --- | --- |
| `record` | Launch App and write numbered PNGs or RGBA8/JSON pairs | Yes, except for `--dry-run` |
| `inspect` | Summarize sequence, keyframes, RNG seed, provenance and state scope | No |
| `verify` | Validate frame/tick continuity, CRC, state and chain checksums; optionally decoded pixels | No |
| `extract` | Reconstruct an exact engine-observable world-state JSON at a numbered frame | No |
| `compare` | Compare Agent B's canonical JSON state with a captured frame | No |
| `compare-sequence` | Find first mismatched tick, timestep, input, world state or image between two sequences | No |
| `input-tape` | Convert embedded input events into a standalone `.tinp` file | No |

Every command supports `--json` (place it **after the subcommand**).
One JSON object is written to stdout; errors are JSON too. `record`
redirects App logs to `OUTPUT/app.log`, not stdout, keeping piping safe.

```sh
python tools/toursnapshot.py --help
python tools/toursnapshot.py record --help
python tools/toursnapshot.py compare-sequence --help
```

### Exit codes

| Code | Meaning | Agent action |
| --- | --- | --- |
| **0** | Success; `record --dry-run` also returns 0 with `status=planned` | Continue |
| **1** | Runtime failure, invalid/missing artifact, corrupt PNG, IO failure or failed verification | Report error and inspect App log |
| **2** | Valid inputs but captured/agent state or sequence **differs** | Parse `type`, `frame` and `first_difference`; diagnose |
| **64** | CLI usage error (unknown flag, missing required flag, unsafe override) | Fix arguments and retry |

An ordinary `compare` mismatch **is not** a broken file. This is why it
has a separate exit code from corruption and launch failures.

### Stable JSON result

Success example (values illustrative):

```json
{"schema_version":1,"operation":"verify","status":"ok",
 "frames":123,"first_tick":0,"last_tick":122,
 "sequence_id":"sequence-id-from-PNG",
 "keyframes":[1,61,121],"pixels_checked":false,
 "sequence_dir":"/absolute/path/to/frames"}
```

State comparison mismatch example:

```json
{"schema_version":1,"operation":"compare","status":"different",
 "type":"state","frame":61,"first_difference":"/nodes/31:0/global_f32/12",
 "frames":123,"sequence_id":"sequence-id-from-PNG"}
```

A malformed image or a failed launch produces `status=error`,
`message` and exit 1. Invalid arguments produce `status=error`
and exit 64. Additional non-breaking fields may be present;
consumers should use the named fields rather than string matching.

## Agent A: capture a reference run

Run from the repository root. The shell examples use the Windows
Release build and the Sponza demo. On Linux, substitute
`out/build/linux-Release/App` and the matching build directory for the
manifest. Set `--app` to an existing executable, including the `.exe`
extension on Windows. A custom game host must implement the snapshot
flags. The dedicated Benchmark host disables game hooks.

```sh
python tools/toursnapshot.py record \
  --app out/build/x64-Release/App.exe \
  --project out/build/x64-Release/content/paks/sponza_10.tapp \
  --output out/agent-a/frames \
  --frames 123 --keyframe-interval 60 \
  --seed 42 --code-id game-commit-abc123 \
  --json
```

Choose one content source per recording.

- `--project PATH` uses the manifest's entry scene.
- One `--pak PATH` selects index 0 by default. Choose another scene with
  `--scene-index N` or select a cooked name with `--scene NAME`.
- With repeated `--pak PATH`, use `--scene NAME` to select by name.
  Without a name, App uses the first scene in the first scene-bearing
  pak. Numeric index selection applies only to a single pak.
- `--scenario ID` uses the catalog's source and settings. For example,
  the following command records the Sponza atrium view.

```sh
python tools/toursnapshot.py record \
  --app out/build/x64-Release/App.exe \
  --scenario sponza-atrium \
  --catalog benchmarks/scenarios.json \
  --output out/agent-a/frames \
  --frames 123 --keyframe-interval 60 --code-id engine-build-abc \
  --env TOURMALINE_AA=off --json
```

The scenario supplies its own `source_args`, `app_args`, renderer
environment pins and default frame count. Its cooked source paths are
relative to the **App working directory** (`--workdir`, defaulting to the
App executable's parent). When source paths are passed with `--project`
or `--pak` instead, the CLI resolves them from your invoking directory,
then passes absolute paths to App.

All inherited `TOURMALINE_*` environment variables are cleared before
recording. The CLI applies scenario pins, then explicit `--env` values.
The RNG seed comes from `--seed`, then an explicit
`--env TOURMALINE_RNG_SEED=...`, then the scenario pin, defaulting to
**0**. For replay, use the seed reported by `inspect`. Each frame stores
input and RNG state in the PNG's `tsNp` chunk or the raw frame's JSON
sidecar.

Use `--app-arg=--minimal`, `--app-arg=--no-vfs`, etc. for other ordinary
App switches. Flags that would override snapshot paths, source selection,
replay mode, or benchmark frame accounting are rejected. No shell
interpolation is performed.

Before a GPU run, verify the command without creating any files:

```sh
python tools/toursnapshot.py record \
  --app out/build/x64-Release/App.exe \
  --scenario sponza-atrium \
  --output out/agent-a/frames --frames 123 --dry-run --json
```

The plan includes `argv`, `cwd`, explicit environment pins, output
location and log path. A dry run skips the executable and content file
checks. Recording refuses an existing App log or numbered `Frame_*`
files with `.png`, `.rgba` or `.json` extensions. Use a fresh directory.

App output goes to `OUTPUT/app.log`. Before reporting success, `record`
reconstructs all frames and checks the frame count and keyframe schedule.
Use `--timeout N` for longer runs and `--pixels` for decoded PNG checks.

## Agent B: inspect, reconstruct, compare

Verify the complete sequence first. Keep each raw frame together with
its matching JSON sidecar. A PNG contains its own state record.

```sh
python tools/toursnapshot.py verify out/agent-a/frames --json
python tools/toursnapshot.py verify out/agent-a/frames --pixels --json
python tools/toursnapshot.py inspect out/agent-a/frames --json
```

For PNGs, `verify` checks chunk CRCs, state checksums, tick and chain
continuity, and delta application. Add `--pixels` to decode each PNG
to RGBA8 with Pillow and check its FNV-1a 64-bit checksum. Raw frames
always undergo byte-length and pixel checksum checks without Pillow.
These checksums detect routine corruption but cannot prove authorship.

Reconstruct a single frame as canonical UTF-8 JSON:

```sh
python tools/toursnapshot.py extract out/agent-a/frames \
  --frame 61 --output out/agent-b/reference-frame-61.json --json
```

The output file is **raw world-state JSON**, not the CLI's status envelope.
Your agent can produce its independently computed state in the same schema
and compare it:

```sh
python tools/toursnapshot.py compare out/agent-a/frames \
  --frame 61 --candidate out/agent-b/my-frame-61.json --json
```

A mismatch returns exit **2** and the first JSON Pointer path.
Float values in the scene representation are **exact IEEE-754 float32
bit patterns** (unsigned integers), not rounded decimal floats.
For example, `/nodes/31:0/global_f32/12` means the fourth column's
first matrix component in node slot 31, generation 0. Node identities
are `slot:generation`; node deletion/reuse is observable.

If Agent B also records snapshots, compare the complete sequences.

```sh
python tools/toursnapshot.py compare-sequence out/agent-a/frames \
  --candidate out/agent-b/frames --pixels --json
```

The comparison stops at the first divergent **frame** and reports one of
`frame_count`, `tick`, `timestep`, `input`, `state` or `pixels`.
The state check covers RNG stream progress as well. The two sequences
need not have the same sequence ID or capture timestamp; independent
runs deliberately receive different IDs. `--pixels` verifies each
sequence's actual decoded pixels before comparing their checksums.

## Reuse captured input in a second run

Export the embedded event stream to Tourmaline's binary input tape:

```sh
python tools/toursnapshot.py input-tape out/agent-a/frames \
  --output out/agent-b/replay.tinp --json
```

Replay through the normal host while recording the new results:

```sh
python tools/toursnapshot.py record \
  --app out/build/x64-Release/App.exe \
  --project out/build/x64-Release/content/paks/sponza_10.tapp \
  --input-replay out/agent-b/replay.tinp \
  --seed 42 --frames 123 \
  --output out/agent-b/frames --json
```

A `.tinp` reproduces normalized engine input, not user game logic. The
second App must provide compatible gameplay rules or its own independently
implemented behavior. Snapshots contain no executable game source.
Matching a replay requires the same tick count, compatible scene and
assets, and deterministic application behavior.

## Snapshot file contract and provenance

- **File names** start at frame 1 and run consecutively. Use either
  `Frame_0001.png` or the pair `Frame_0001.rgba` and `Frame_0001.json`
  throughout a sequence. Simulation ticks begin at zero.
- **Keyframes:** frame 1 and then frames `1 + k * interval`. They store
  the whole **engine-observable** state and a provenance block.
- **Deltas:** RFC 6902 `add`/`replace`/`remove` patches, applied to
  the previous reconstructed state. Each frame contains input events,
  timestep, state checksum, decoded-pixel checksum and a hash-chain link.
- **PNG record:** one `tsNp` ancillary chunk containing `TSNP1\0`
  followed by versioned UTF-8 JSON. Do not recompress/strip metadata
  with an image editor; ordinary image optimizers may silently discard
  it. Missing metadata is a hard verification failure.
- **Identities:** runtime scene graph node slots + generations, local
  and global transforms, visible/hidden flags, authored component rows
  and stable resource URI references when available. Empty URI means
  no stable catalog identity was resolved.
- **RNG:** PCG32 master seed and all named persistent RNG stream states.
  Unregistered by-value game RNG streams are not captured.
- **Catalog and code:** available catalog identity fingerprint, source
  file time information, scene source recipe and caller-provided
  `--code-id`. A source-file timestamp is not a content-byte hash;
  absent catalog generation timestamps stay explicitly null.

## Fidelity boundaries and safety

The scope identifier is `engine-scene-graph-v1`. It is **not**
a full process-memory or GPU checkpoint. This version does not capture
running physics solver internals, all dynamic game-defined components,
GPU temporal histories, or raw allocator pages. Authored physics data
is not the same thing as a live physics solver snapshot.

BYOC hosts may register an **opt-in logical-state provider** through
`WorldRenderer::SetSnapshotStateExtension` to append serializable
engine/game/allocator state under `state.extensions`. Never embed
pointer-bearing raw allocator memory or arbitrary source code; logical
states must use stable addresses/IDs or relocation-safe representations.

State reconstruction requires the complete PNG sequence or all raw
frame and sidecar pairs. Rendering the scene still requires the relevant
engine, shaders and assets. Gameplay replay also requires compatible rules.
Pixel-exact replay across different GPUs/drivers is not promised.
Do not compare raster outputs blindly without checking resolution,
AA/postprocess settings, camera and content identity.

All output files are **non-overwriting**. Do not parse metadata as
trusted executable code. Validation is bounded by the decoder's
frame/PNG/event limits and fails closed on missing or altered chunks.

## Failure-handling checklist

When `record` exits **1**, inspect `OUTPUT/app.log` first. Confirm
the project/paks exist, the App binary is built, Vulkan can create a
device and the output directory is fresh. When `verify` exits **1**,
inspect the error message for the corrupt/missing frame and rerun
the producer instead of suppressing the failure.

When `compare` or `compare-sequence` exits **2**, use
`first_difference` to isolate the earliest state mismatch, compare
`rng.streams` and input events at the preceding tick, then check the
render environment and asset identities if only `pixels` differs.
A comparison mismatch can occur between two valid sequences.

For CPU-only agent CLI regression testing:

```sh
python -m unittest discover -s tools/tests -p 'test_toursnapshot.py' -v
python -m unittest discover -s tests -p 'test_snapshot_sequence.py' -v
```

See [snapshot_sequences.md](snapshot_sequences.md) for the underlying
format and [input_tape.md](input_tape.md) for the normalized input ABI.
