# Clarify runtime ownership and enforce engine dependency boundaries

Should the engine build independently of source import and concrete app services? I propose tightening dependencies incrementally while preserving game-facing APIs and the existing renderer and Vulkan implementation files.

**The user owns the application and game.** A standalone project chooses its own main, loop, state, scene interpretation, scheduling, simulation and replay format. It can use individual Tourmaline systems without adopting an apphost, an ECS, GameBehaviour, a plugin loader or any Play entry point. The service boundaries below are internal to Tourmaline. They impose no interfaces on game objects.

This proposal uses [master at 4ffe6677](https://github.com/striker-samuel/tourmaline/tree/4ffe6677142a96bc53d16ed8fef0a546bb71c841) as its baseline. Each numbered section describes a separate implementation PR. The checkboxes are acceptance criteria for those changes. Checked items below record subsequent implementation and validation.

## 1. Resolve geometry settings once

[RunConfig.cpp L689-697](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/src/App/RunConfig.cpp#L689-L697) warns outside 1–4096 MB. Both [PakWorldLoader.cpp L417-435](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/app/src/PakWorldLoader.cpp#L417-L435) and [PakWorldLoader.cpp L620-638](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/app/src/PakWorldLoader.cpp#L620-L638) independently accept every positive environment value. For example, 8192 can be warned about and applied in the same run.

Pass resolved settings to one streamer setup helper. Proposed precedence is explicit CLI, valid environment setting, then automatic sizing. Preserve the CLI's separate supported range. Include the effective value and source in startup diagnostics.

- [x] In runconfig_tests and pak_host_tests, cover unset, 0, 1, 4096, 4097, 8192, malformed values and conflicting CLI/environment input.
- [x] For both loading paths, verify effective vertex limits match the logged setting. Retain the existing 6144 MB CLI case and coarse-only behavior.
- [x] Check that neither loader reparses the environment. Avoid changing unrelated rendering defaults.

The CLI sizes the aggregate position, shading and index arenas. It takes
precedence over the separate environment stress limit. Both loaders now
use `ConfigurePageStreamer`, which logs the source, requested MiB,
actual vertex limit and capacity. CLI and automatic sizing reserve 15%
for queued uploads. A valid environment limit uses 16 bytes per vertex
and cannot exceed actual capacity. Promotions use the same validated
snapshot. The coarse switch retains its original presence-based behavior.

Windows Release passed 268 run configuration checks and 311 host checks.
An isolated three-page package with an invalid 8192 MiB environment
setting logged 28,521,267 vertices out of 33,554,432 through both loader
paths. Those first runs lost the device after two skinned pages arrived.
Both now finish the same test with synchronization validation enabled.
An 8 MiB environment cap admitted 524,288 vertices. A 1536 MiB aggregate
CLI budget overrode a 1 MiB environment cap and kept the automatic
headroom.

Each animated page now uploads its own palette per flight. One renderer
output covers the union of heap vertex IDs across the view, with parity
advanced once and previous poses invalidated on topology changes.
The shader declares 64 Mi words per half. An incomplete or excessively
sparse set renders in bind pose with a diagnostic instead of publishing
a partially valid address. Single-page consumers can still request a
separate output directly from the page.

## 2. Remove the renderer's importer include

[CMakeLists.txt L93-97](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/CMakeLists.txt#L93-L97) gives engine access to source_import headers even though [CMakeLists.txt L53-55](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/tools/source_import/CMakeLists.txt#L53-L55) links the engine. [WorldRenderer.cpp L10172](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/src/Renderer/WorldRenderer.cpp#L10172) uses a glTF aim-axis helper.

Move the shared coordinate convention into a small neutral header used by importer, renderer and cooking tools. Remove the private importer include path. Review public apphost dependencies separately before changing their visibility.

- [x] Build engine without the source_import include directory and compile a minimal engine-only consumer.
- [x] Compare spot and directional light orientation for identity, rotated and parented fixtures before and after the change. Verify cooked and live results agree.
- [x] Build App, Editor, Cook and Pak. Run architecture_tests and add a guard against reintroducing importer includes in engine sources.

The live renderer, light cookies, GI, editor, import tooling and
cookers share `Engine/Scene/light_orientation.h`. The conversion at the
hierarchy root leaves the punctual light's local emission axis at -Z.
An engine-only probe compiled, linked and ran without importer headers
or libraries. The new source guard identified both previous dependencies
before the change. Afterwards all 14 architecture checks and 363 GI
checks passed, including identity, rotation and a translated and rotated
parent. Windows also built App, Benchmark, Editor, Cook, Pak and
CubemapBaker. Apphost dependency visibility is unchanged.

## 3. Type the World asset-service boundary

[world.h L243-259](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/include/Engine/App/world.h#L243-L259) pairs a concrete app manager pointer with erased ownership. [AssetManager.cpp L679-705](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/app/src/AssetManager.cpp#L679-L705) supplies engine World methods. This makes the link and lifetime requirements easy to miss.

Define a small engine-owned service contract for the existing operations. Keep the concrete manager in apphost, preserve handle types and provide one explicit ownership or attachment mechanism. Ensure retained pages are released while the world is still valid.

- [x] Link an engine-only test with a fake service. Exercise detached calls, attach, load, unload, replace and detach. Confirm existing error behavior.
- [x] With the real manager, retain two handles sharing a page. Release in both orders, then destroy the world. Check counts, stale handles and exactly-once cleanup in pak_host_tests and world_entity_tests.
- [x] Build a packaged game unchanged. Keep serialization and package layouts stable.

The engine now defines `tour::WorldAssetService` and owns the World
and NodeRef dispatch code. A single typed unique owner releases its
retained pages before the world's tables are destroyed. Replacing it
clears mesh bindings while preserving game nodes. Loaded mesh and LUT
generations advance across service replacement in a world. No file
formats or handle layouts changed.

Windows passed 308 world entity checks (engine only), 324 host checks
and the architecture suite. The real-manager fixture parks one page
shared by two different keys, tests both release orders and destroys a
world while a page is still parked. The bulk release test also caught
plan-loaded handles missing from the count and surviving teardown.
The manager now visits the live slot table. The unmodified GameProject
sample built in a private copy with a freshly generated catalog, two
verified packages and a launch manifest.

## 4. Make audio host selection explicit

Implemented the existing one-host contract in [AudioRuntime.cpp](../app/src/AudioRuntime.cpp).
Both factories explicitly reject a second registration. Detach is terminal and frees
the route immediately. Releasing a retained, detached element cannot remove a new
owner. Game-thread emitter commands check world identity. Only tracked voices can
be stopped, and the mixer no longer restarts its voice counter with each host.
As before, 32-bit voice handles are transient and may wrap.

- [x] Tested both factory overloads, rejection with both destruction orders,
  foreign emitters, a stale voice stop, and fresh registration after teardown.
- [x] Tested detach with the offline mixer pumping on another thread. Game-facing
  calls stay on the main thread. The mixer alone retires decoded samples after
  unbinding all dependent cursors. The public clip handle becomes invalid at
  unload, and its slot is unavailable until the drain.
- Miniaudio retains both a sound pointer and its private cursor address.
  Voice slots stay in place as the pool grows. Linux AddressSanitizer reproduced
  a use-after-free with the old relocating pool. Growing to 64 simultaneous
  voices, stopping alternate voices and retiring their shared clip passed
  ten runs with leak detection after the fix.
- Windows Release passed 334 host and 112 graph checks, including immediate
  unload and reload. Both test programs passed 50 consecutive runs each.

## 5. Enforce RHI boundaries before extending backends

[Architecture tests](../tests/test_architecture.cpp) now discover all public RHI
headers recursively and retain the two top-level entry headers. R4 and R5 share
the same roots, include parsing and reviewed infrastructure dependencies. The
transitive walk visits each header once with no fixed hop limit. Keep the D3D12
experiment in #519 independent.

- [x] An otherwise unreferenced nested header reports its exact offending edge for
  quoted, angle-bracket and relative includes. A second fixture checks indirect
  leaks through a shared dependency, comments and clean cycles. All 20 checks pass.
- [x] [DeviceState](../engine/src/Vulkan/detail/device_state.h) owns the dispatch
  claim and capability record. The owning core clears the record before releasing
  dispatch, including on partial startup. A rejected second core cannot reset it.
  The CPU test exercises full, interrupted and limited device selection in order.
- [x] On an RTX 5070 Ti with driver 621.47, both 48-frame runs selected task/mesh,
  ray queries and opacity micromaps. The hidden three-page scene used 2880x1620
  internal resolution, 3840x2160 output and the shared pipeline cache. The GPU
  upload suite passed 38 checks and retirement fuzz passed 400 iterations with seed
  2058743505. Both captures had the same separate AO shader-output warning.

## 6. Let the game handle Play and Replay

**Implemented in the [editor](editor_game_entry.md).** Projects can select an opt-in, statically linked C interface that hands a selected scene to a user function. Keep the existing C++ entry and a generic editor that links no game. A project can ship a standalone executable without implementing either entry. The editor owns the timing of calls into linked code. The game owns everything it builds from the request.

### What the user writes

Imagine a racing game previewing a track. A designer moves a checkpoint without saving and clicks Play. The game reads the selected track instance, builds its own physics state and spawns cars using its own rules. A second project can use the same scene to generate a navigation report and return immediately. Neither project needs a shared Game class, component layout, scheduler or replay codec.

The following is game-side pseudocode. Only the small adapter translating the C request into these user types depends on the proposed ABI.

```cpp
auto play(SceneView scene, const MyContext& ctx) {
    auto race = make_race(copy_track(scene), my_rules());
    if (ctx.mode == Replay)
        race.restore(my_recording_decoder(ctx.recording));
    return race;
}
```

The project's adapter can keep the returned race in its own allocation and supply tick and stop functions. Another game can run its own scheduler. A standalone main can call the very same game function using data loaded by the application, with no editor or ABI linked.

### Why add an interface when the C++ hook already works?

[The existing entry](../editor/include/TourmalineEditorEntry.h) already accepts unsaved authored state and permits optional callbacks. Its C++ references, string views and standard-library callables work well for a matched C++ build. They couple a second language binding or separately compiled consumer to C++ types and layout. The current request is a start/stop flag. It carries neither a selected instance nor a game-defined recording.

[The packaged C runtime](../app/src/RuntimeC.h) opens a release manifest, validates a catalog and reads assets. Starting that path from the editor could substitute cooked content for the user's unsaved edits. Keep those responsibilities separate.

| Approach | Benefit | Cost and decision |
|---|---|---|
| Extend only the C++ entry | Smallest change for current users | Still couples bindings to C++ types. Keep it as a supported path. |
| Call the game's standalone main | Maximum control over boot | May create a second window, block the editor loop or load stale cooked data. Leave it to standalone apps. |
| Clone every world on Play | Can simplify a tightly integrated runtime | Forces conversion rules, copies unused data and assumes a single simulation model. Let the game choose its conversion. |
| Link a versioned C function | Explicit data access, no mandated gameplay types, ordinary linker diagnostics | Requires an adapter and ABI tests. Recommended first experiment. |
| Launch a separate process | Failure isolation and independent rebuilds | Requires scene transport, synchronization and a presentation protocol. Revisit for isolation requirements. |

A C interface alone does not provide crash isolation, hot reload or compatibility across architectures. Statically linked code is trusted native code. Rebuilding it requires a relink. If no independent consumer needs the C boundary, the lower-cost fallback is to keep the C++ hook and add selection there.

### Integration with the current editor

1. Keep the existing [explicit link helper](../editor/GameEntry.cmake). Offer a separate CMake opt-in, `tourmaline_editor_link_play_v1(target)`. Reject ambiguous selection of two backends at configure time. A generic build references neither optional symbol. The top-level Editor build remains the initial integration target.
2. Replace the boolean request internally with a queued action carrying mode, document generation, selected instance token and owned recording bytes. The UI captures identity at click time. Resolve the token again at the existing [synchronized boundary](../editor/src/editor_render.cpp#L3717-L3720), after reference processing. A stale selection must never start another instance.
3. At [ApplyGamePlayRequest](../editor/src/editor_game.cpp), construct borrowed views of current authored data, including unsaved edits. Call only the selected entry. A thin adapter can translate valid session callbacks into the existing GameSessionRunner. Preserve the current same-frame first tick for a successful start.
4. Route Stop through the same cleanup path on [project change](../editor/src/editor_project.cpp#L157-L160), [scene replacement](../editor/src/editor_app.cpp#L862-L867) and [shutdown](../editor/src/editor_app.cpp#L485-L490). Cancel stale queued starts before destroying their source.

```mermaid
sequenceDiagram
    participant UI as Editor
    participant H as Play adapter
    participant G as User game
    UI->>H: Queue scene token and mode
    H->>H: Resolve at update boundary
    H->>G: Call entry with borrowed views
    alt Game accepts
        G-->>H: Game state and optional callbacks
        H->>H: Expire borrowed views
        opt Game requests ticks
            H->>G: Tick with elapsed seconds
        end
        UI->>H: Stop or replace scene
        H->>G: Stop if supplied
    else Game declines
        G-->>H: Status and diagnostic
        H->>H: Discard output and return to idle
    end
```

### Scene identity and data model

The **world** is the current authored document and its resolved references. A **scene** is a selected instance within that world. An asset ID alone cannot distinguish two placements of the same scene. A node index alone can be reused after reload.

- Give the main document an explicit root-instance token, including for an unsaved or sourceless document. Validate token ownership against the document generation. Use a separate revision counter for edits within that document. Ordinary edits between click and dispatch appear in the view. A replaced document invalidates the request.
- In the first prototype, expose only scopes the editor can reliably enumerate. If reference instance membership is unavailable, support the document root only and disable unsupported selections with a reason. Require the two-instance test before advertising reference selection. Never infer ownership from a filename or silently widen the selection.
- Enumerate the chosen hierarchy once in a stable order for that entry, parents before children. Node IDs are nonzero and unique within the view. Parent zero denotes a root. For a selected subtree, express its root relative to authored world space so placement survives copying. Other transforms are parent-local, column-major 4×4 matrices, with engine coordinates and units. Do not promise durable node IDs across loads.
- Expose direct catalog asset IDs when available. Loose authored resources may lack a catalog identity. Signal unavailable data explicitly. Do not trigger an implicit cook or substitute a different release. Game code decides whether missing data is acceptable.

### Candidate C11 interface

The [candidate header](../editor/include/tour_play_v1.h) is the source of truth
for layout and validation. All participants use the same platform ABI, pointer
width, default packing and calling convention. This prototype remains open to
feedback before the ABI is frozen.

The [plain C fixture](../tests/play_v1/game.c) uses a private clock and the
[C++ fixture](../tests/play_v1/game.cpp) copies poses. Both link against the
[same mock host](../tests/test_play_abi.cpp) without engine headers. Use the
existing C++ hook when the game needs unrestricted access to the authored world.
Choose the C interface for a smaller dependency surface, bounded scene access
or a game-defined recording. Neither approach calls the standalone main.

### Data access and lifetime rules

| Value | Owner and duration | Allowed use |
|---|---|---|
| Request, scene, world, recording | Host, until entry returns | Read synchronously. Copy anything needed later. Never cache a pointer into authored data. |
| Host table and user cookie | Host, through the end of stop | Call from the editor thread only. Scene queries additionally require a live entry view. Logging can continue through stop. |
| Query outputs | Caller | Host fills caller-owned fixed-size records. No shared allocator. |
| Session output record | Host | Game fills supported slots during entry. Host copies the callbacks and state pointer. Never retain the output address. |
| Game state, worker threads and copied data | Game | Release in the game module. Stop must quiesce workers before returning. |

The opaque world token stays reserved for world-scoped queries. In this version the application receives world revision and instance identity directly. Only selected-scene data is enumerable. A project needing complete engine access can keep the existing C++ entry.

**Version negotiation.** The host initializes version, byte size and zeroed reserved fields, including a zeroed session payload with output capacity. Both parties check the fixed header before accessing subsequent fields. Version 1 requires the full original prefix of each record. Freeze those prefix lengths per target ABI, permit longer records and never read or write unknown trailing bytes. New optional slots are append-only and checked by offset, size and pointer presence. A breaking change gets another symbol. No C++ exception, standard-library type or host memory deallocation crosses the interface.

**Queries.** Require node_count and node_at. The latter takes a zero-based ordinal. The optional asset_at takes a node ID and zero-based asset ordinal, returning a nonzero catalog ID on success, TOUR_FINISHED at the end and TOUR_UNSUPPORTED for an unrepresentable binding. A null optional slot means the capability is absent. Invalid arguments return TOUR_BAD_REQUEST and leave output untouched. The optional logger accepts length-delimited UTF-8 bytes and copies them during the call. The game must never hold the host thread waiting for a worker that needs host queries.

**Further context.** Add project location, asset reads, input snapshots, an immutable retained scene snapshot or presentation only after a real consumer establishes its requirements. Use separately versioned optional service tables with explicit release functions. A future viewport proposal must specify who owns render targets, resizing, synchronization and device loss. This first adapter runs game code without promising to display a second rendered world.

### Execution and failure policy

| State and event | Required behavior |
|---|---|
| Idle, Play or Replay queued | Keep an owned request until the next boundary. A duplicate start is rejected. Stop cancels a pending start. |
| Starting, selection invalid | Do not call game code. Report the reason and return to idle. |
| Starting, game declines or fails | The game releases partially created state before returning. Ignore every output callback and report the status. |
| Starting, successful entry | Validate output, then install one active session. Empty callbacks are valid for entry-only games. A non-null state or background work requires stop. |
| Active, tick returns TOUR_OK | Continue. Seconds are elapsed host time. The game chooses its own simulation steps. |
| Active, tick returns TOUR_FINISHED or an error | End after the callback returns. Log errors and invoke the same stop path. |
| Active, user Stop or document teardown | Mark inactive before calling stop. Run stop once, invalidate service access and clear the session. Repeated Stop is harmless. |

Entry returns TOUR_OK, TOUR_UNSUPPORTED, TOUR_BAD_REQUEST or TOUR_GAME_ERROR. Reserve TOUR_FINISHED for iteration and ticks. Reject malformed successful output before ticking. Call a valid supplied stop once if the output prefix was verified and cleanup is safe. A module returning inaccessible state with no cleanup callback has violated the contract. The host cannot safely free it. Report the fault and disable that integration for the session.

Serialize callbacks on the editor thread. Defer requests made inside callbacks until the callback unwinds, with Stop taking priority. An independently scheduled game can omit tick. It must copy input before returning, avoid host access on workers and provide a bounded shutdown path. A blocking or crashing native game can hang or terminate the editor. There is no safe forced thread termination in this design.

### What Replay means

For this proposal Replay means starting a **fresh** game session with a game-defined recording. Restart means stopping and issuing ordinary Play again. If a project uses Replay to mean restart only, it can use that ordinary Play path without adopting a recording format.

- Play sends a null recording pointer and zero length. Replay requires a readable nonempty payload retained through entry. The host validates pointer and length consistency, bounds the input to the configured recording limit and rejects an unknown mode before calling game code.
- The adapter passes the bytes unchanged. The game owns format versions, scene compatibility, timing, random seeds, input interpolation, seeking and end-of-recording behavior. A project can compare its own durable scene signature with the recording. The editor's transient revision counter is insufficient for that comparison.
- A game without replay support returns TOUR_UNSUPPORTED. A corrupt or incompatible recording returns TOUR_BAD_REQUEST with a useful diagnostic. Neither starts normal Play. A finished recording may return TOUR_FINISHED from tick.
- No universal recorder or deterministic simulation guarantee is implied. A fixture with fixed inputs can verify that the host transports the exact bytes and calls the selected game. Determinism is a separate property of that game.

### Implementation sequence and decision gates

| Increment | Deliverable | Evidence required to proceed |
|---|---|---|
| A. Prove the boundary | Candidate C header, a plain C game and an unrelated C++ game with its own state model | Both link against a fake host without engine headers. Compare against the simpler C++-only option before freezing v1. |
| B. Connect Play | Explicit opt-in target, queued selection, scoped scene queries and runner adapter | Generic and existing C++ builds stay green. Unsaved root edits reach the game and survive Stop. |
| C. Resolve references | Instance membership, placement transforms and stale-selection handling | Two instances of one asset are distinguishable with no cross-instance reads. |
| D. Transport Replay | Recording selection, owned bytes and status reporting | A game-defined recording reaches the correct instance unchanged. Refusal and corrupt input never start Play. |

Keep implementation changes independent of the runtime refactors above. Each increment can be disabled by removing the new opt-in target. No project file, package schema or existing C++ game source should require migration. Do not freeze the public ABI until the fixture authors agree that the query surface is sufficient.

### Acceptance criteria and evidence

- [x] **Build independence.** [Windows and Linux](https://github.com/striker-samuel/tourmaline/actions/runs/52321547262)
  linked the generic Editor without a game implementation, both C and C++ editor
  link checks, and the standalone app. The configuration fixtures reject a second
  game entry in both orders, even if the first target is named `OFF`.
- [x] **Binary boundary.** Compile C11 and C++20 consumers separately. Compare sizes and offsets for the same target. Reject truncated records, unknown versions and missing mandatory slots. Accept larger records with sentinel bytes untouched and absent optional services.
- [x] **Scene isolation.** Place one scene twice under different parents. Edit the second without saving. Verify instance identity, local and root transforms, referenced assets and no reads from the first instance. Compare document bytes, dirty flag, undo sequence and authored transforms before and after Play. Replace the document between click and dispatch and verify zero launches.
- [x] **Lifecycle.** Extend [test_editor_game_session.cpp](../tests/test_editor_game_session.cpp) with entry-only, ticked and worker-owned fixtures. Record ordered events for duplicate starts, queued cancellation, failed entry, tick completion, reentrant Stop, project changes and shutdown. Assert zero callbacks after Stop, exactly one cleanup per accepted stateful session and no surviving workers.
- [x] **Replay.** Compare payload bytes including embedded zeros. Test empty, oversized, unsupported, corrupt and wrong-scene recordings. Observe explicit outcomes and zero live sessions after refusal. Verify restart sends no recording.
- [x] **Cost and diagnostics.** Compare idle editor behavior with integration disabled and enabled. Record entry duration, copied bytes, peak memory and first tick on a small scene and a representative large document. Verify no per-frame scene traversal by the adapter, no forced cook and no full-world clone. Attach failure logs and fixture results to the implementation PR.

The C11 and C++20 fixture passed in Release on Windows with MSVC and Ubuntu 24.04
with GCC 14. All 30 sizes and offsets match within each x64 build. Host, context
and session are 48, 72 and 32 bytes respectively. The tests cover the original
v1 prefixes, absent optional slots, rejected versions and preserved tail bytes.

The Windows Release build linked the generic editor and each game separately.
Selecting both entries failed at configuration. The generic Mode menu reported
no game and rejected a TCP start. The standalone sample kept its own main.
The default build includes EditorPlayLinkCheck and EditorCppLinkCheck so both
host links also run in Linux CI. EditorGameSessionTests covers worker shutdown
and the callback contract. EditorPersistenceTests uses two placements, distinct
transforms, a live unsaved edit and byte comparisons through Stop and Replay.

### Windows editor measurements

The C11 fixture ran through the Mode menu and authenticated TCP in the unlit
editor. Each TCP measurement covers three whole-document starts. The index
holds pairs of node and parent ordinals, released after entry. Play copied
zero recording bytes. A separate three-byte Replay included an embedded zero.

| Document | Nodes | Index bytes | Prepare ms | Entry ms | First tick ms | Peak process working set |
|---|---:|---:|---:|---:|---:|---:|
| Two actors | 192 | 1,536 | 0.002 | 0.001–0.002 | 0.0001 | 911 MiB |
| Highlands | 405,541 | 3,244,328 | 1.364–1.534 | 0.001–0.002 | 0–0.0001 | 6,919 MiB |

Peak includes the whole editor and renderer. Neither process exceeded its
pre-Play high water mark during the sample. The trivial fixture tick is at
timer resolution. The index is built once on entry. The adapter does no
per-frame traversal, world clone or cook. In two separate idle Highlands
runs, median editor update time over frames 102–192 was 0.004 ms generic
and 0.005 ms linked. Both p95 values were 0.007 ms. These are local
observations, not a budget for game code.

## Delivery order

Settings and importer cleanup can proceed independently. Land the architecture guard with its regression fixture. Review asset and audio lifetimes independently before any backend state migration.

The Play ABI can be reviewed and prototyped independently of sections 1–5. Existing applications need no migration.
