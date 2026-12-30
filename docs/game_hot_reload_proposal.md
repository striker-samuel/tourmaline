# RFC: Reload native gameplay while the game is running

**Status** | Implemented for the standalone sample. See the [usage guide and validation](game_hot_reload.md). The following RFC records the original design.

**Decision requested** | Allow standalone games to opt into a reloadable native
module behind `app::GameBehaviour`. Start with synchronous gameplay on Windows
and Linux. Keep the existing static path as the default in every configuration.

## What should work

Run [GameProject](../samples/04_project_game/main.cpp) with its cooked content.
At eight seconds, change the damage pulse frequency from 1.7 to 10 radians per
second and build only `GameCode`. Keep playing during compilation. On the first
update that accepts the new build, the material uses the new formula with the
existing elapsed time. The forest audio still starts its two-second crossfade
at ten seconds of simulation time, exactly once. Reload again during the fade.
The same voice finishes the transition.

The process, window, world, content session and renderer survive. A syntax error
leaves the old behaviour running. A different state layout produces a visible
restart request while the old game continues. A change to the formula can
produce a visible step in its output even when time is continuous.

This RFC covers trusted local development builds. It excludes live engine or
shader replacement, content remounting, editor play mode, untrusted plugins,
automatic state migration and crash isolation. No gameplay framework is required.

## Fit with the existing host

- [app/CMakeLists.txt](../app/CMakeLists.txt) builds `tourmaline_apphost` as a
  static library. Keep it and the engine in the executable. Leave the plain
  `App` viewer and benchmark alone.
- [Runtime.h](../app/src/Runtime.h) accepts a borrowed `GameBehaviour*` in
  `RunGame`. [Runtime.cpp](../app/src/Runtime.cpp) creates the context before
  calling `onStart`, forwards updates and calls `onStop` before resetting the
  context. The same host object can survive every code change.
- [The sample target](../samples/04_project_game/CMakeLists.txt) already owns
  shader staging and project attachment. Keep the generated catalog, launch
  options, entry scene and fingerprint check in its executable. A code reload
  must never bypass the packaged catalog check by loading a different catalog.
- The [C asset API](c_game_runtime.md) and [static editor entry](editor_game_entry.md)
  have different lifetimes. Neither needs a new entry point for this experiment.

### Proposed ownership

| Owner | Responsibility | Lifetime |
| --- | --- | --- |
| GameProject executable | Launch, project IDs, concrete game state and engine resource owners | One game session |
| Optional app support library | Module loader, watcher, active function table and diagnostics | One attached behaviour |
| GameCode module | Pure calculations and synchronous gameplay decisions | One accepted build |
| Engine | World, rendering, audio playback and asynchronous engine work | Existing engine lifetimes |

Keep the reusable loader separate from the sample's material and audio bindings.
A project can choose its own state and service table without adding its game
types to `app/`. Suggested files, all new unless indicated otherwise:

| Path | Role |
| --- | --- |
| `app/src/GameModule.h` | Small C-compatible entry contract |
| `app/src/HotReloadGame.{h,cpp}` | Permanent behaviour and frame-boundary swap |
| `app/src/GameModuleLoader.cpp` | SDL3 object ownership, manifest checks, diagnostics |
| `cmake/PublishGameModule.cmake` | Publish an immutable generation after linking |
| `samples/04_project_game/main.cpp` (existing) | Select the host and bind project services |
| `samples/04_project_game/game/GameContract.h` | Sample state and service signatures |
| `samples/04_project_game/game/Game.cpp` | Same gameplay source for static and dynamic builds |

## Module contract

Use one versioned C symbol. The following sketches the binary interface for
review. The module defines the export macro as `__declspec(dllexport)` on Windows
or default visibility on Linux. Use C linkage in C++, a shared calling convention
and the same architecture and packing on both sides. Hide other module symbols.

```c
#include <stdint.h>

typedef struct {
    uint32_t abi;
    uint32_t table_bytes;
    uint32_t services_version;
    uint32_t services_bytes;
    uint32_t state_version;
    uint32_t state_bytes;
    uint32_t state_alignment;
    uint32_t reserved;
    uint64_t project_id;
    uint64_t contract_id;
    void (*start)(void *state, const void *services);
    void (*update)(void *state, const void *services, float dt);
    void (*stop)(void *state, const void *services);
} GameApiV1;

/* Exported by the module. Return zero for unsupported ABI or capacity. */
int32_t tour_game_query_v1(uint32_t host_abi, uint32_t capacity,
                           GameApiV1 *out);
```

The host zeroes its own table and passes its size. Query checks ABI and capacity
before writing anything. Query only fills the table. It cannot access live state
or call the engine. Require all three functions, exact v1 sizes and versions,
zero reserved bits, matching project and contract IDs, and exact state size and
alignment. Validate against the **host** even on the first load. Keep the
library handle and copied table together in a move-only owner. Clearing a table
before closing its handle prevents accidental reuse through that owner.

Generate the same contract ID for both targets from the shared, self-contained
contract headers and ABI-affecting build settings. Include transitive project
layout definitions or forbid external layout dependencies. A conservative
rejection after a comment edit is acceptable initially. Explicitly bump versions
on semantic changes, including units or handle meaning. Equal sizes cannot
detect swapped fields. The contract ID checks compatibility. It cannot establish trust.

### Sample bindings

```c
typedef struct {
    float pulse_seconds;
    float audio_seconds;
    uint32_t storm_requested;
} SampleState;

typedef struct {
    void *host;
    void (*set_material_data)(void *host, uint32_t packed);
    int32_t (*request_storm)(void *host, float fade_seconds);
} SampleServices;
```

The host constructs a correctly aligned, zero-initialized `SampleState` once.
Use standard-layout, trivially copyable state with fixed-width fields and no
owned pointers. Assert offsets, sizes and alignment in both builds. Extend with
host-issued generational handles as needed. The service table and its opaque
host pointer are borrowed for one call. No exceptions, STL ownership, RTTI,
module vtables or deallocation cross this boundary.

Move `AdoptMaterial` and `StartAudio` into the permanent sample adapter. Keep
the material index and owning `tour::AudioInstance` there. Resolve the current
world at each service call. Invalidate and rebind the cached material on world
replacement, and ignore invalid materials. Preserve the sample's missing-audio
fallback. The module computes both quantized material channels and requests
the storm cue once when the timer crosses ten seconds. Record success in
`storm_requested`. The host resolves the cue from its compiled catalog.

Only the host can submit asynchronous engine work. It must copy input before
returning and use host-owned completion handlers. V1 forbids module threads,
retained callbacks, nontrivial static or thread-local lifetimes, exit handlers
and side effects in library initializers or unload handlers. Loading a native
library can execute code *before* query. These rules are a developer contract,
not a sandbox.

## Publishing a build while the game runs

Proposed Ninja workflow from the repository root, after normal prerequisites:

```sh
cmake -S . -B out/build/x64-Debug -G Ninja -DCMAKE_BUILD_TYPE=Debug -DTOURMALINE_HOT_RELOAD=ON
cmake --build out/build/x64-Debug --target GameProject_paks
cmake --build out/build/x64-Debug --target GameProject
# Launch GameProject from its build directory and leave it running.
# After editing game/Game.cpp, run in a second terminal:
cmake --build out/build/x64-Debug --target GameCode
```

Use a separate build directory per configuration. Apply the same target graph
to Linux with its own build directory. These names and commands describe the
proposed feature. The option and module target do not exist yet.

1. With the option off, compile gameplay into the sample and call the same
   query function directly. No watcher, dynamic loader dependency from this
   feature, or module staging. Existing games need no source changes.
2. With the option on, build `GameCode` as a CMake `MODULE` with private
   includes for the contract and gameplay. Give `GameProject` a build-order
   dependency on the initial publication. Never link the executable against
   the module. Keep `tourmaline_attach_project`, engine libraries, generated
   project headers and shader dependencies off the module target.
3. Link into a private staging directory. A successful post-link command copies
   `$<TARGET_FILE:GameCode>` to a new, unique generation directory under a
   host-configured local build root. Use the actual target filename and suffix.
   Publish matching debug symbols when available. Ensure MSVC debug records
   resolve to generation-specific symbols so a debugger cannot lock the next
   link's PDB. Verify with a debugger attached.
4. Close all output files before replacing `current.json` via a temporary file
   in the same directory and an atomic replace operation. Use one publisher
   per target and build directory. On any failure preserve the old manifest,
   report a failed build and allow republishing without editing source.
   Provide a separate publish target for a deleted manifest or failed copy
   when Ninja considers the link up to date.

Example manifest for Windows:

```json
{"format":1,"generation":"a91c47fe213b40c9983cf8f807dcc808","file":"GameCode.dll"}
```

Only accept a bounded manifest, the expected format, a fixed-length lowercase
hex generation and the exact platform filename. Construct the absolute path
from the configured root, generation and basename. Reject escapes through
links or traversal. Never discover code from paks, the current working
directory or an arbitrary path in a manifest. Use only a trusted build tree.

Load the immutable copy directly. The linker can overwrite its staging output
even when Windows holds the loaded image open. Unique paths also avoid reusing
the old image on Linux. Retain the current publication and any active images.
Initially clean old generations with an explicit clean target **after all game
processes exit**. Avoid racing a second running game or its debugger.

### Detection and timing

Use [smvk::FileWatcher](../engine/include/Engine/Utils/file_watcher.h) with a
dedicated policy allowing the publication root. `Policy::ProjectDefault()`
filters build outputs. Watch the containing directory so rename-over is visible,
filter to the manifest and call `Poll` on the host. Read once at startup, use
`Reconcile` after overflow and periodically reread the tiny manifest even if
events are lost. Compare generation IDs, since timestamps may coincide.

Coalesce notifications and consider only the latest publication. Retry temporary
sharing or read failures with bounded backoff. Suppress repeated diagnostics
for a rejected generation until a new ID arrives or the developer requests
a retry. If watching fails, report it and fall back to periodic reads.

Compilation and publication run outside the game. V1 loads and validates on
the game thread at the start of an update. This can hitch. Measure load, query,
swap and unload separately before introducing background loading. Ordinary
frames should do no module copies, symbol lookup or per-frame manifest parsing.

## Lifecycle and failure handling

```mermaid
flowchart TD
    A["Start of game update"] --> B{"New generation?"}
    B -->|No| G["Update active game once"]
    B -->|Yes| C["Load and query candidate"]
    C --> D{"Compatible and still current?"}
    D -->|No| E["Discard candidate and log reason"]
    E --> G
    D -->|Yes| F["Commit new table and retire old image"]
    F --> G
```

**Startup.** Preflight the initial module before calling `RunGame`. Return a
nonzero exit code with the build target and loader error if it is missing or
incompatible. This avoids inventing a failure return from the existing void
`onStart`. Use RAII to release the image if launch fails before attach. Once
attached, initialize host services, call `start` once and begin watching.

**Running.** The previous update must have returned. No module call may be on
the stack, including a reentrant service callback. Only the game thread may
change the active owner. A simplified update follows.

```cpp
if (auto build = publications.next()) {
    auto candidate = loader.openAndValidate(*build, expectedContract);
    if (!candidate) {
        reportFailure(*build, candidate.error());
    } else if (publications.stillCurrent(*build)) {
        // Non-throwing move. The previous owner closes at scope exit.
        auto retired = std::exchange(active, std::move(*candidate));
    }
}
active.api.update(&state, &services, dt);
```

Discard a superseded candidate and schedule a fresh read. A publication arriving
after the last check is handled on a later update. The commit changes only the
module owner. State, services and engine resources stay in place. Never call
`stop` or `start` on a swap. V1 deliberately omits reload hooks so a failed
candidate has no authorized way to partially mutate live state.

Use `SDL_LoadObject`, `SDL_LoadFunction` and `SDL_UnloadObject` in the loader.
Copy `SDL_GetError()` before cleanup. On Linux test that local symbols and
static storage from earlier builds cannot influence the next build. Correctness
must not depend on the OS immediately reclaiming the old mapping.

**Shutdown.** Stop and join the watcher, discard pending candidates, call
the active module's `stop` once while the context is valid, release host
bindings and close the active image. Make repeated cleanup harmless.

| Event | Observable result |
| --- | --- |
| Compile, link or publish fails | Build command fails. Existing generation continues. |
| Missing dependency, symbol or callback | Close candidate. Report build ID and precise loader or validation error. |
| State or service mismatch | Log expected and observed versions, sizes and IDs. Keep playing. Rebuild host and restart. |
| Rapid builds A, B and C | If C is published before B commits, skip B. Never replay stale notifications. |
| Watcher overflow or lost event | Reconcile and read the authoritative manifest. |
| Crash in initializer, query or accepted code | Process may terminate. A prior image cannot guarantee recovery. |

Log one concise record per attempt including old and candidate IDs, disposition,
reason and timings. Keep a last-known-good **running** generation. Persistent
rollback across launches is outside v1. To revert behaviour, rebuild the prior
source as a fresh generation.

## Implementation and verification plan

1. **Extract the sample contract.** Keep static linking. Move pulse and audio
   decisions into shared gameplay source. Compare a fixed sequence of frame
   deltas against the existing packed material values and cue timing.
2. **Prove the loader without a GPU.** Build two fixture modules with different
   update formulas plus invalid variants. Use a fake service table and the real
   platform loader on Windows and Linux. Exercise startup failure and cleanup.
3. **Publish and swap.** Add the opt-in target, watcher and frame-boundary
   exchange. Cover rename-over, missed events, rapid builds and an in-use DLL.
4. **Exercise the running sample.** Test the workflow above with real content.
   Document the build command, diagnostics and restart boundary alongside the
   sample. Leave the default path static.

### Acceptance tests

| Test | Pass condition |
| --- | --- |
| Deterministic swap | A adds 1 per tick for 3 ticks. B adds 10 for 2 ticks. Final value 23, same state address, one start and one final stop. |
| Rejection matrix | Wrong symbol, null update, short table, different project, changed alignment and same-size reordered fields all leave A active. A ticks once on each rejected frame. |
| Recovery | Publish a valid B after each failure. B runs on the accepting update without restarting the process. |
| Publication races | Interrupt copy before manifest replacement, repeat an event and publish twice within a second. Only complete generations run. |
| Long session | Alternate two fixtures for 100 swaps. Check balanced owner closes, stable resource counts and absence of calls through retired tables. |
| Real sample | Change pulse speed before the cue, during the fade and after it. Verify continuous timers, one forest instance, one crossfade and no scene reload. |
| Build isolation | Inspect Ninja output for a gameplay-only edit. No host relink, asset cook, catalog generation or shader rebuild. |
| Static parity | With the option off, remove the publication directory. The same gameplay trace still passes and the sample launches. |

Record the build-to-first-new-tick latency and frame time around swaps separately
from compilation time. Report the configuration, machine and module size with
results. A successful reload alone says little about responsiveness.

## Alternatives and follow-up decisions

- **Export a C++ game factory.** Convenient for existing classes, but surviving
  instances can retain old vtables, deleters and captured lambdas. Destroying
  and recreating them requires a separate state transfer protocol.
- **Make the engine shared.** Gives direct engine calls at the cost of a much
  larger exported C++ surface and coordinated runtime settings. The sample
  needs only two services to establish whether live iteration is useful.
- **Recreate the application on each build.** Simpler lifetime rules, but loses
  the exact camera, audio and simulation conditions being debugged.

If projects need layout changes, add a separate migration proposal. Allocate
fresh aligned storage, translate a versioned snapshot without engine side
effects, validate it and commit state and code together. Preserve old storage
on failure. If projects need asynchronous gameplay, introduce generation-scoped
job tracking, stop admissions and drain all callbacks before retirement. Do
not relax the synchronous rule until those guarantees are tested.

The first review should settle whether the sample-sized service boundary is
useful, whether restart on contract changes is acceptable, and whether the
measured swap cost warrants a later asynchronous loader.
