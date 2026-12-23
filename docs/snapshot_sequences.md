# Replayable PNG and raw snapshot sequences

**Agent-facing CLI and manual:** [agent_snapshot_cli.md](agent_snapshot_cli.md)
defines `python tools/toursnapshot.py record|inspect|verify|extract|compare|compare-sequence|input-tape`,
its JSON envelope, deterministic seed/pin planning, complete CLI examples
and exit-code contract. Prefer it for new agent integrations. The commands
below describe the native App flags and original low-level utilities.

App exports one image and a scene-state record per simulation tick.
By default, each PNG embeds a checkpoint or incremental JSON Patch,
RNG state, input events and integrity metadata in a private `tsNp`
chunk. Raw output stores the same record in a JSON sidecar.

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

## Record a sequence

The shell examples use the Windows Release build and the Sponza demo.
On Linux, use the corresponding Linux build directory and `App` binary.

```sh
# Native App, from the build directory
./App.exe --project content/paks/sponza_10.tapp \
    --snapshot-sequence exports/walk \
    --snapshot-count 123 --snapshot-keyframe 60 \
    --snapshot-code-id game-commit-abc123

# Alternatively, run the scenario harness from the repository root
python tools/perf_harness.py snapshot --scenario sponza-atrium \
    --exe out/build/x64-Release/App.exe \
    --frames 123 --keyframe-interval 60 \
    --output out/snapshots/atrium --code-id game-commit-abc123
```

Choose a fresh output directory for each run. Frame 1 holds a full
checkpoint. With a 60-frame interval, frame 61 is the next keyframe.
Other frames carry incremental RFC 6902 JSON patches against the
previous reconstructed state. PNGs embed the frame index, tick, events
and state in a private `tsNp` chunk containing `TSNP1\0` followed by
UTF-8 JSON. Raw captures store the record in a matching JSON sidecar.

The existing `--input-record` and `--input-replay` modes work independently.
Snapshot recording automatically captures normalized input when no tape is
configured. A replay can produce fresh snapshots for state/image comparison.
Scenario snapshot mode launches **App** instead of the dedicated
benchmark executable so game extensions are not stripped. It does not force
`--disable_control`, use benchmark priming, or skip 10 warmup ticks.

## Verify / reconstruct

```sh
python tools/snapshot_sequence.py inspect out/snapshots/atrium/sequence
python tools/snapshot_sequence.py verify out/snapshots/atrium/sequence --pixels
python tools/snapshot_sequence.py extract out/snapshots/atrium/sequence \
    --frame 61 --output out/agent2_state.json
python tools/snapshot_sequence.py compare out/snapshots/atrium/sequence \
    --frame 61 --candidate out/agent2_state.json --json
python tools/snapshot_sequence.py input-tape out/snapshots/atrium/sequence \
    --output out/replay.tinp
python tools/snapshot_sequence.py compare-sequence out/snapshots/atrium/sequence \
    --candidate out/agent2/sequence --pixels --json
```

For PNG frames, `--pixels` uses Pillow to verify FNV-1a 64-bit checksums
of decoded RGBA8 pixels. Without it, PNG verification still checks chunk
CRCs. Raw verification always checks the RGBA8 byte count and checksum
and requires a JSON sidecar for each frame. Both formats validate the
record schema, consecutive frame numbers and ticks, the hash chain and
reconstructed world-state checksums. Missing or damaged frames fail
verification. FNV-1a checksums cannot authenticate a capture. The
`compare` command reports the first differing JSON pointer; pass another
agent's independently generated canonical-state JSON to compare against the
captured engine state.

A second agent can reconstruct the recorded engine state and compare
images without running the original game. Export the recorded inputs with
`input-tape` and pass the resulting file to App with `--input-replay`.
Replaying gameplay requires compatible code and assets. Inputs and RNG
state alone cannot reconstruct unrecorded game-private state.

## Snapshot scope and limitations

The v1 `engine-scene-graph-v1` snapshot serializes live, generational node
slots and identities, names and UUIDs, local/global transforms as exact
float32 bit patterns, hierarchy, visibility/static/LOD-related flags, typed
resource association indices, engine-authored GI/environment/audio/physics/
trigger/schema associations, camera position/forward and named PCG32 stream
state. Frame metadata includes the effective seed, source launch identity,
scene, available catalog identity fingerprint, optional source-file modified
time, render-scale/AA pins and an optional **code identity** (revision/hash).
Game source text is **never** read, embedded, or executed. Catalog identity
fingerprints are NOT full content-byte fingerprints; future releases should
add deployed per-asset hashes and a stable generation timestamp when
available. A value of `unavailable`/null is honest missing provenance.

This format does not yet export opaque physics solver bodies, gameplay
components unknown to the engine, animation scheduler internals, renderer
temporal-history buffers, GPU particles, or allocator heap bytes. The
`physics_authoring` block is authoring state, **not** a live Jolt solver
snapshot. Full binary-perfect cross-GPU images are not guaranteed; compare
decoded pixels on compatible machines or apply deliberate image tolerances.
Allocator snapshots are optional through
`WorldRenderer::SetSnapshotStateExtension(std::function<tour::snapshot::Json()>)`.
A BYOC host can register a provider returning logically named state
(including its own allocator-aware or relocatable data) as a JSON object; it
then appears under `state.extensions` and participates in every keyframe,
delta and state checksum. No provider is installed by default, and Tourmaline
never guesses what raw pointers mean. Automatic snapshots of raw pool/arena
memory remain future work; never serialize raw pointer-bearing memory as a
mandatory replay requirement.

A game can export independently tracked state alongside the snapshots.
The engine captures the observable state above without embedding or
executing arbitrary game code from the recording.

## Test

```sh
python -m unittest discover -s tests -p test_snapshot_sequence.py -v
cmake --build <build-dir> --target SnapshotSequenceTests
ctest --test-dir <build-dir> -R '^snapshot_sequence_tests$' --output-on-failure
```

The codec and reconstruction tests are GPU-free. A full App sequence needs
Vulkan and a cooked scene. Sequence bytes can be large because v1 embeds
JSON, and a first/periodic full keyframe can be significantly larger than
regular deltas. Later revisions may compress payloads and add deduplicated
asset references, but will require explicit format versioning.
