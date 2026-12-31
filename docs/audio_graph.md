# Authored audio graphs (docs/audio_graph.md)

The audio system's GRAPH layer — the direct parallel of the skeletal
animation stack:

| Animation | Audio |
|---|---|
| Skeleton (`.tourAnim`'s joint table) | **AudioGraphDoc** (the authored node topology) |
| Joint | node (source / gain / filter / delay) |
| Animation clip | **cue** (a named timeline) |
| Animator | **audio instance** (`tour::AudioInstance`) |
| CrossFade | `crossFade` (the two-layer weight model) |
| Evaluated pose | the rendered PCM signal |

**An authored graph is ONE asset** (a `.audiograph` text file, a
0x7xxx `AudioGraphKey`): the topology, its exposed parameters, and ALL
of its cues. Cues ride the graph the way clips ride a `.tourAnim`
file — there is no separate cue asset kind; the generated project.h
additionally emits **per-cue constants** (`project::audiocues::
<graph>_<cue>`) bundling (graph id, cue ordinal).

## The rendering core: miniaudio, device-less

`external/miniaudio` (vendored 0.11.26, MIT-0/public domain; impl TU
`engine/src/Audio/miniaudio_impl.cpp`, feature macros in
`engine/src/Audio/miniaudio_config.h`) is **the DSP + graph execution
core** — and nothing else:

- **SDL3 keeps the device.** The `ma_engine` ALWAYS runs in
  `noDevice` mode; the mixer thread renders each chunk through
  `ma_engine_read_pcm_frames` and pushes it into the same
  `SDL_AudioStream` as always (same watermark pacing, same core
  pinning).
- **Paks + the content registry keep the content.**
  `MA_NO_RESOURCE_MANAGER` / `MA_NO_DECODING` — sounds are created
  from in-memory data over the bytes SDL decoded from
  the pak's Sound-kind blob (ONE copy of the bytes, no second decode;
  voices wrap the samples in per-voice ma_audio_buffer_ref cursors).
- **miniaudio owns the graph machinery**: the per-voice
  source/pan/pitch/resample path, the biquad + delay effect nodes,
  and the sound-group submix buses.

The legacy voice lane (`Play`/`Stop`/`SetVoiceSpatial` — the
scene-aware layer's surface in docs/audio_source.md) is unchanged at
the API level; each voice is now an `ma_sound` attached to the
endpoint. The scene layer's spatial reasoning still lives entirely
ABOVE the mixer.

## The authored format (`.audiograph`)

```
version 1

node -name "wind"  -type source -sound "audio/wind.wav" -gain 0.8 -loop on
node -name "lpf"   -type lpf    -cutoff 900 -order 2
node -name "env"   -type gain   -gain 0.0
node -name "master" -type gain  -gain 1.0

connect -from "wind" -to "lpf"        # fan-in + fan-out allowed
connect -from "lpf"   -to "env"       # every node must reach "output"
connect -from "env"   -to "master"
connect -from "master" -to "output"   # the reserved graph exit

param -name "wind" -node "env" -field gain   # the exposed surface

cue -name "calm"                          # the FIRST cue is the default
start -node "wind" -t 0
ramp  -param "wind" -t 0 -value 0.0
ramp  -param "wind" -t 6 -value 0.7

cue -name "storm"
start -node "wind" -t 0
set   -param "wind" -t 0 -value 1.0
```

**Node types**: `source` (a sound asset by VFS path + authored level +
loop), `gain` (a submix bus; the master shape), `lpf`/`hpf`/`bpf`
(cutoff + order), `notch`/`peak`/`loshelf`/`hishelf` (frequency, q,
gainDb), `delay` (delay seconds + decay — feedback lives INSIDE the
node, never in the edge topology: graph cycles are a parse error),
`reverb` (the Schroeder reverb — `wet`/`rt60`/`damping`).

**Param fields** (the `-field` vocabulary): `gain`, `cutoff`,
`frequency`, `q`, `gainDb`, `decay`, `wet`, `rt60`, `damping`. A
param's field must be valid for its node's type. Params are the ONLY
automated/controllable surface — raw node addressing never leaves the
asset.

**Cue events**: `start`/`stop -node <source> -t <sec>` (edge-fired)
and `set`/`ramp -param <name> -t <sec> -value <v>` (keyframes: set =
step, ramp = linear to the next key). A track OWNS its param from cue
entry (before the first key it holds the BASELINE captured at entry)
through its LAST keyframe; past the last key the param RELEASES to
manual control (cues sustain indefinitely — a forever-hold would
starve gameplay `set`). Keyframe times are strictly ascending. A cue
has no duration: started sources keep sounding until stopped,
replaced, or the instance stops.

**Strict parse** (`tour::ParseAudioGraphText`,
[audiograph.h](../engine/include/Engine/Asset/audiograph.h)): every malformation — unknown verb,
dangling edge, node that never reaches `output`, a cycle, an invalid
param binding, non-ascending keys — fails with the LINE NUMBER. The
SAME parse runs at THREE gates: the catalog's ids pass (a malformed
graph never reaches a project.h), the pak cooker's content-set lane
(corrupt-refused, like the shader magic gate), and the runtime read.

## Instances (the animator parallel)

The ASSET is immutable + shared; the INSTANCE owns its state. The
engine's `AudioEngine` owns the registry (not the World — audio
instances are not scene-space objects in v1):

```cpp
auto& audio = ctx.audio();                       // app::Context
auto forest = audio.create(project::audiographs::forest);
forest.play();                                   // the default cue
forest.set("wind", 0.75f);                       // an exposed param
forest.crossFade(project::audiocues::forest_storm.cue, 2.0f);
forest.stop();
```

- `smvk::AudioInstanceHandle` (entity_handle.h): 64-bit generational,
  the same shape as `AnimatorHandle`. A destroyed instance fails every
  facade call silently; stale copies fail forever.
- `tour::AudioInstance` (Engine/Audio/audio.h): the facade —
  `play`/`playCue`/`crossFade`/`stop`/`set`/`setVolume`/`playing`,
  by cue/param ordinal or NAME.
- Clip resolution runs on the CALLER thread before the create command
  (`AudioClipResolver` — the app lane reads Sound-kind bytes by VFS
  path through the session and decodes once, cached per path). Pak
  reads + WAV decode NEVER touch the mixer thread.
- `app::AudioGraphs` (app/src/AudioGraphs.h): the app-side service
  behind `ctx.audio()` — the typed-key create, the parsed-doc cache
  (per graph id) and the decoded-clip cache (per sound path).

### The audio-buffer-boundary contract

All graph mutations + parameter scheduling happen at CHUNK boundaries
on the mixer thread, and steady-state mutation is **allocation-free**:

- **Create** (one sanctioned allocation burst): the mixer thread
  builds the WHOLE node set at the next boundary — every authored
  node (groups/biquads/delay + splitters for fan-out) and every
  **(source, cue) voice**, pre-created STOPPED at volume 0.
- **Cue starts / crossfades / param sets**: pure
  seek/start/stop/volume/reconfig ops — no allocation, no blocking.
- **Automation** is evaluated ON the mixer thread at the chunk cadence
  (21 ms at the 1024/48k default) — immune to frame stalls, and
  deterministic in the offline lane.
- Crossfade = the `AnimatorCrossFade` two-layer weight model: the
  current cue's voices + automation ramp out (1-w) as the target's
  ramp in (w); params both cues automate BLEND by the weight; at
  completion the fade layer becomes current with its own cursor and
  baseline. A stacked fade snaps the previous one (v1).
- Biquad param changes go through miniaudio's `*_node_reinit`, which
  RESETS the filter state — coarse cutoff automation can click
  slightly (a smoothed param node is the documented follow-up).
  Volume changes ride the engine's 256-frame gain smoothing.

### The offline lane (tests + future bounce)

`Config::deviceless = true` + `PumpOffline(frames, out)` render
deterministically on the caller's thread: no device, no mixer thread,
no wall clock. `audiograph_tests` (tests/test_audiograph.cpp) drives
the whole instance engine this way — automation ramps, crossfades,
immediate sets, teardown — with RMS assertions over rendered chunks.

## The content pipeline

- SMPA uses **101** for both `kCatalogKindAudioGraph` and
  `PakAssetKind::AudioGraph`. The catalog spelling is `audiograph`.
  The pak stores the authored text verbatim at its logical path.
  Cross-pak references resolve through the content registry.
- **Content ids** 0x7000..0x7FFF (`IdRangeForKind`); the identity is
  the file's `.meta` sidecar GUID.
- **Plan kind** `PlanAssetKind::AudioGraph`; the recipe resolver
  classifies `.audiograph`.
- **The catalog**: the `audiographs` bucket (id-sorted, fingerprinted
  in emission order), the parsed **cue table** (catalog-time
  validation), the `AudioGraphKey`/`AudioCueKey` typed keys, the
  `project::audiographs` + `project::audiocues` namespaces, the
  `AssetKind::AudioGraph = 101` enum row, the flat `Assets` table and
  the `AssetTraits<AudioGraphKey>` query binding.
- **The cook**: the content-set lane validates the parse (corrupt
  never ships) and embeds the blob; the per-pak `#ids` identity table
  carries the kind byte; the ownership policing + `excludeVfs` treat
  it like every other VFS-addressable kind.
- **Sound references stay PATHS** — the graph's source nodes name
  `.wav` VFS paths, resolved at instance create through the same
  registry (a missing sound fails the create LOUDLY with the named
  path). No numeric id stamping (the cross-pak path form is the
  stable identity here, unlike cooked scenes which stamp ids).

## The Schroeder reverb (v1 DSP)

`engine/src/Audio/schroeder_reverb.{h,cpp}` — a custom miniaudio
`ma_node` (the ONE custom node; everything else is stock miniaudio):
four staggered feedback combs in parallel, two all-pass diffusers in
series, per channel, with distinct left/right delay tunings
(Freeverb's reference values at 44.1 kHz, scaled to the engine rate)
and a one-pole high-frequency damper inside each comb's feedback path.

- **Two modes, one implementation**: MIX (the authored-graph inline
  form: `out = (1-wet)*dry + wet*processed`; wet 0 is an EXACT
  bypass — the callback short-circuits to a copy) and WET-ONLY (the
  environmental send form: the node emits only the tail; the dry path
  rides a separate splitter branch, so the send gain never attenuates
  the dry signal).
- **The audio-thread contract**: all heap allocation at init (the
  sanctioned burst), freed at uninit; the callback never allocates,
  locks, logs or reinitializes; delay line LENGTHS are fixed for the
  node's lifetime; coefficients (comb feedback from RT60 via
  `fb = 10^(-3*D/rt60)`, the damping pole, the wet mix) smooth toward
  their targets inside the callback (~30 ms glide).
- `MA_NODE_FLAG_CONTINUOUS_PROCESSING | MA_NODE_FLAG_ALLOW_NULL_INPUT`:
  tails drain through input silence (a stopped source never truncates
  its reverb). Non-finite input reads as zero; comb filter states
  zero-snap below 1e-20 (denormal protection); feedback clamped
  strictly below unity.

Pinned by `ag.reverb.*` (audiograph_tests): byte-exact wet-0 bypass,
the tail outliving a 50 ms source at rt60 3, decay ordering (rt60 0.25
dead vs rt60 3.0 ringing at the same instant), stereo decorrelation,
finite output, and mid-flight RT60 retargets.

## Authored graph `reverb` nodes

`node -type reverb -wet 0.28 -rt60 1.8 -damping 0.60` — the inline
form (`AudioNodeType::Reverb = 11`, appended; the param fields
`wet`/`rt60`/`damping` appended to `AudioParamField`). The bounds gate
at all three parse points (catalog ids, cooker, runtime):
wet/damping 0..1, rt60 0.15..8 s. Like `delay`, the reverb's feedback
lives INSIDE the node — it authorizes no graph cycles.

## Audio rooms (the environmental reverb volumes)

**`SceneAudioRoom`** (scene_payloads.h) — a node-local payload:
`enabled`, `priority` (audio's own ordering, INDEPENDENT of GI
lighting priority), `insideFade`/`outsideFade` (per-face metres),
`wet`, `rt60`, `damping`, `transitionSeconds`. The room SHAPE is the
node's transform — the GI-volume placement convention, decoded at the
listener by `Engine/Scene/spatial_volume.h` (the ONE shared OBB
utility: center = global translation, axes = normalized transform
columns, half-extents = HALF the column lengths; per-face
smoothstep fades; min-of-six-faces; parity with the GI volume's own
plane math pinned by scene_table_tests). **Independent of GI by
design**: a node may carry BOTH a `GiVolumeRow` and an `AudioRoomRow`
(one placement, two associations), or only a room — nothing here
reads `.givolume` artifacts, probe textures or the renderer's GI
budget.

- **Authoring**: `.tour` verbs — `createNode -at audioRoom` (the
  givolume-lane create: `-t` position, `-s` FULL extents),
  `attachAudioRoom`/`removeAudioRoom` (the association verbs; a room
  on a created GI volume rides `-ref k -owner givolume`), and
  `setAudioRoomAttr` (the property lines + the position/rotation/
  size shape channels; post-creation transform edits lower to them,
  the givolume lane). `kCreateAudioRoomRefBase = 0x01000000`.
- **Editor**: Create → Audio room; the inspector's Audio room section
  (the Enable button attaches a default row to ANY transform node;
  every field drags with coalesced undo); teal X-ray box gizmos
  (View toggle) + pick; full CmdToTour/TourToCmd round-trip,
  duplicate/delete capture, and the family-ref drop guards.
- **Cooked scene**: the blob's **v20 audio-room section** (appended
  after v19 schemaAssocs; the sanctioned break — old readers reject
  at the trailing-bytes check): `u32 rowCount` + per node-sorted row
  `(denseNode, flags, priority, insideFade, outsideFade, wet, rt60,
  damping, transitionSeconds)`. Values sanitize on read (the last
  gate). The world merge copies rows per-cluster through the node map,
  exactly like the audio sources.

### The environmental world-SFX bus

```
spatial SceneAudioSource voice ──┐
                                 ├─> worldSfxGroup ─> splitter ─┬─ dry ─> endpoint
PlaySound (spatial emitters) ───┘                              └─ wet ─> SchroederReverbNode (wet-only)
                                                                        └─> wetGain ─> endpoint

2D / UI / music voices ────────────────> endpoint (Direct, the default)
.audiograph instance buses ────────────> endpoint (unchanged by default)
```

`Play(..., AudioRoute route)` gains the route parameter (default
`Direct` — every pre-room caller keeps its exact old behavior); the
scene-aware layer routes `spatial == true` emitters to `WorldSfx`. A
failed bus build degrades WorldSfx to the direct attach (logged once,
never fatal). The reverb is a **send**: the dry path is never
attenuated; the listener-room weight drives the wet gain.

**Listener-side evaluation** (AudioRuntime, after ResolveListener):
walk the durable pages' `audioRooms` rows, resolve merged transforms
through `World::pageMergedNodes`, and sort by descending audio priority
with stable page/node tie-breaks. Blend by **ordered coverage** so each room
contributes `remaining * weight(room)` of its wet/rt60/damping, the
leftover coverage stays at the OUTDOOR baseline (wet 0, rt60 0.35 s,
damping 0.5). ONE change-detected `SetEnvironmentReverb` command per
material change; all smoothing is mixer-thread-side (the wet gainer's
256-frame ramp + the reverb's ~30 ms coefficient glide) — immune to
frame stalls, no zipper.

**MVP rule** (the honest scope): room geometry governs
listener-side environmental reverb only — no openings, no
source-to-listener transmission, occlusion, diffraction or per-room
impulse responses. It is not geometric acoustics.

### The per-voice cursor (the shared-buffer trap)

**A clip's decoded bytes are wrapped by PER-VOICE
`ma_audio_buffer_ref` cursors — never a shared `ma_audio_buffer`.**
One `ma_audio_buffer` carries ONE cursor: the first voice to play a
clip exhausts it, and every later voice wrapping the same buffer
reads silence; two simultaneous voices would fight over the position.
The instance lane's seek-to-0 masked this for sequential instances;
overlapping same-clip instances still raced. Pinned by
`ag.bus.raw-cursor-trap`/`-fix` (the raw demonstration) and
`ag.bus.second-play-rings`/`ag.bus.world-*-rings` (the engine-level
regression pins).

## v1 limits + follow-ups

- ~~**No reverb node**~~ — **LANDED**: the Schroeder reverb
  (`engine/src/Audio/schroeder_reverb.{h,cpp}`) serves both the
  authored-graph `reverb` node and the environmental world-SFX send.
  Follow-ups: separate early reflections, dual crossfaded reverb
  processors for sharp room changes, real room-material estimates.
- **No spatialization inside graphs** — graph sources render
  non-spatial stereo in v1; the scene-emitter lane (amplitude+pan per
  frame) plus the listener-driven environmental send are the spatial
  surfaces. A per-voice spatializer bridge (the `ma_spatializer` is
  already in every `ma_sound`) is the follow-up.
- **Instance volumes are not sample-accurate** — they land at chunk
  boundaries with 256-frame smoothing (21 ms cadence); fine for beds
  and ambience, not for rhythm-critical one-shots.
- **The doc passes by value into the instance** (the animator's
  clip-by-value rule); a shared doc cache beyond the app lane's is
  unnecessary at graph sizes.
- **No graph editor yet** — the `.audiograph` format is authored as
  text; AUDIO ROOMS have their full editor surface (create, inspector,
  gizmo, undo, tour round-trip) — a visual graph editor remains the
  follow-up the format was shaped for.
- **Room audio v1 follow-ups**: per-source room sends, doorway/portal
  topology, real material absorption, the per-room transition glide
  (the field cooks + round-trips; the runtime uses the engine's fixed
  ~30 ms coefficient glide).
- Pinned by: `audiograph_tests` (parser + engine + reverb + world
  bus), `audiograph.*` in project_pipeline_tests, `room.*` in asset
  tests (the v20 section), `room *` + `volume *` pins in
  scene_table_tests + tour_tests, the sample's compile-time pins
  (`samples/04_project_game`), and `project_e2e_tests`.

## Gameplay events and replaceable backends

Sample 04 uses an optional event component above the existing graph API.
Include `audio/Events.h` from game systems. It depends only on the C++
standard library. Supply an `app::audio::IBackend&` at startup. Keep the
returned emitter in the gameplay object and release it in `onStop` before
the host destroys its engine.

```cpp
std::string error;
auto bells = backend.createEmitter("forest", 42, error);
if (!bells)
    return; // report error to the host

if (!bells->setSwitch("Weather", "Clear") || !bells->post("WeatherChanged"))
    return;
// As clouds gather, drive the exposed filter through the response curve.
bells->setParameter("CloudCover", 0.5f);
bells->setSwitch("Weather", "Storm");
bells->post("WeatherChanged");
```

Sample 04 keeps the clock in the game module. The host forwards the
request_storm callback's duration via `post("WeatherChanged", seconds)`.
Omitting the duration uses the authored fade. A negative or nonfinite
override fails before consuming a variation.

All calls are game-thread operations. Success means the request was
accepted. Sound can still be queued, silent or overridden by automation.
An emitter represents a playback scope. `stop()` stops its playback and
retains switch values and variation history. Destroying it releases the
scope. A factory can be temporary when the actual audio service stays live.

### Tourmaline adapter

Wire `audio/GraphBackend.h` at the composition root. The sample's
`ForestBackend` maps the role to a generated graph key and a C++ profile.
The graph remains the authority for clips, DSP topology and cue automation.
No new asset kind, bank, file reader, audio callback or mixer thread is needed.
Changes to the profile require recompiling the game. Existing users of
`ctx.audio().create(key)` continue to work.

1. The backend finds exactly one profile for the requested role. The profile
   tables and strings must stay alive through creation. The service reads the
   graph through the existing session cache.
2. `Program::bind` resolves named cues and parameters to ordinals before
   instance creation. Invalid profiles return an error without allocating
   a mixer instance. Each emitter owns an independent program.
3. A route selects one event and one switch case. Use empty strings for an
   unconditional route. A grouped route with an empty value is a fallback
   when no case matches. An event uses at most one group. Multiple events
   can share a group. Unknown switches are rejected without changing state.
4. A sequence wraps in declaration order. RandomNoRepeat uses a seeded
   per-route generator and excludes the previous choice when possible.
   Duplicate random cues are rejected. Switching away preserves the cursor.
   The route's position contributes to the seed, so preserve table order
   for repeatable replays.
5. Curves map a finite game input to any number of distinct exposed graph
   parameters. Each table needs two or more strictly increasing, finite
   input points with finite outputs. Values clamp at endpoints and interpolate
   linearly between points. Each parameter has one control writer. Writes
   use the existing set commands individually, without atomic batching or
   automatic smoothing. Cue automation can still take precedence.
6. Each post plays or crossfades one cue on one graph. For overlapping
   independent playback, create separate emitters. `Program::resolve` advances
   the cursor. Inspect `GraphEmitter::lastDispatch()` for the last accepted
   cue ordinal and requested fade without changing state.

Example variation table for a graph with three existing cues:

```cpp
using namespace app::audio;
const char* stone[] = {"stone1", "stone2"};
const char* grass[] = {"grass1"};
Route steps[] = {
    {"Step", "Surface", "Stone", stone, 2, Selection::RandomNoRepeat},
    {"Step", "Surface", "Grass", grass, 1},
};
Profile character{"character", graphId, steps, 2};
GraphBackend backend(ctx.audio(), &character, 1);
```

### Weighted variations

Use relative integer weights to make a common impact more frequent than
two rare variants. The profile borrows both arrays until binding completes.

```cpp
using namespace app::audio;
const char* variants[] = {"common", "crack", "ring"};
const uint32_t chances[] = {8, 1, 1};
Route hit{"Impact", "", "", variants, 3, Selection::Weighted, 0, chances, 3};
```

Weighted draws with replacement, giving the common impact an 80% chance on
each post. WeightedNoRepeat removes the previous cue and redistributes its
probability among the remaining choices in proportion to their weights.
This changes long-run frequencies. Two choices alternate and a single cue
can repeat. The seed and route order determine the sequence.

Both modes require distinct cues and one positive weight per cue. The sum
must fit in uint32_t. Omit the weight table for Sequence and RandomNoRepeat.
A failed bind preserves the previous program and its variation history.

### Adding a Wwise adapter

Implement the two interfaces in a separate SDK-dependent target. Replace
the backend construction in the host. Keep event names, switch values and
control input units stable across backends.

| Gameplay operation | Suggested Wwise implementation |
|---|---|
| createEmitter | Allocate and register a distinct game object for the role |
| setSwitch | Set the switch group and value on that object |
| setParameter | Send the unmodified game value as an object RTPC |
| post | Post the named Event on the game object and check its playing ID |
| stop | Stop playback scoped to that object |
| Destroy emitter | Stop and unregister the object before SDK shutdown |

Let Wwise authoring own its own variations, fades and parameter curves.
Do not apply the Tourmaline curves again. The host still needs SDK and
device setup, bank loading, content authoring, frame updates and shutdown.
No SDK is linked here. The interface covers per-emitter events only.
Global states, listener transforms, callbacks and per-playing-ID controls
would need additional capabilities. The existing scene audio service is
independent and remains active unless the host explicitly replaces it.

### Tests

Run `ctest -R 'audio_event_tests|audiograph_tests' --output-on-failure`
in the configured build directory. The routing suite can also run directly
from the repository root without the graphics or audio dependencies.

```sh
g++ -std=c++20 -Iapp/src -Iengine/include tests/test_audio_events.cpp \
    engine/src/Asset/audiograph.cpp -o audio_event_tests
./audio_event_tests
```

The existing offline mixer suite additionally checks that an event transition
changes PCM levels, stop silences playback and destroying one emitter leaves
another instance intact. In Sample 04 the bells start in clear weather,
darken over ten seconds and transition to the storm over two seconds.

### Inspecting event decisions

On the game thread, enable tracing on a suspect emitter before reproducing
the problem. Query through the interface without casting to GraphEmitter.

```cpp
emitter.enableTrace(true);
emitter.post("WeatherChanged");
app::audio::TraceEntry row;
if (const auto* trace = emitter.trace(); trace && trace->read(0, row)) {
    // row.outcome, row.cue and row.fadeSeconds describe the latest request.
}
auto state = emitter.playback(); // latest published mixer snapshot
emitter.enableTrace(false);
```

The graph adapter allocates a 64-entry ring on enable. Re-enabling keeps
history. Disabling releases the ring and invalidates its pointer. Read by
age (zero is newest). Serial numbers and rejection counts survive wrap.
Names are copied up to 63 bytes with a truncation flag. Parameter entries
record the input and number of writes. A rejected post has no cue
(UINT32_MAX) and leaves the previous successful dispatch intact.

Playback can lag requests by a mixer update. Playing does not imply audible
output. Inactive means an invalid instance. Other backends can return Unknown
and a null trace. The history records gameplay decisions, not mixer voices.

## Procedural point emitters and soundscapes

Open **Placement Graph → Audio** on a graph with one Layer. Pick a project
sound by name in the searchable **Sound** field. The editor lists project
WAVs inside the content tree, including nested folders. Duplicate names show
their containing folder and a selection number. Press Enter to take the first
match. The **Loop** field changes an existing output using the same picker.
**Point emitter** spatializes each accepted placement. **Soundscape** creates
regions of a centred ambient loop. Overlapping regions with the same sound
ID share the loudest coverage and play once. A walk between overlapping
regions keeps the same playback cursor. Use distinct recordings for different
environments. Both modes feed the room-aware world SFX bus.

Select an output to set gain, inner and outer radii in metres, vertical offset,
prototype row, keep fraction and point limit. Row -1 accepts all prototypes.
Each output ranks accepted instances deterministically and keeps at most
32 by default, configurable up to 512. The layer still renders normally.
For scene terrain, paint a mask to define the layer extent.

Save the graph and build the project. Each scene page carries the compiled
field instructions, source domain, seed, prototype weights and output rules.
The runtime generates placements once when the page loads. Painted terrain
uses the full set of painted tiles, including cross-tile spacing. A saved
draft with invalid inputs stops the cook with the graph ID. Include each WAV
in the release recipe so the cooker can resolve its sound ID.

For a fixed build add `bake audio on` in the recipe header or in a specific pak.
The default is `bake audio off`. The standalone Pak tool also accepts
`--bake-audio`. This runs the same evaluator during the build and
stores offsets instead of programs. Both builds perform listener selection,
attenuation and playback at runtime. Changing the build option leaves the
source scene unchanged.

The interactive app uses the listener pose to evaluate a smooth fade from
full gain inside the inner radius to silence at the outer radius. It keeps
up to 24 strongest procedural loops and limits their combined squared gains
to one. Loops leaving the audible set stop. Returning after a stop starts a
new loop. Ordinary authored audio sources and gameplay events remain separate.
