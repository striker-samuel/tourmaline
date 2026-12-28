# Clarify runtime ownership and enforce engine dependency boundaries

Should the engine build independently of source import and concrete app services? I propose tightening dependencies incrementally while preserving game-facing APIs and the existing renderer and Vulkan implementation files.

**The user owns the application and game.** A standalone project chooses its own main, loop, state, scene interpretation, scheduling, simulation and replay format. It can use individual Tourmaline systems without adopting an apphost, an ECS, GameBehaviour, a plugin loader or any Play entry point. The service boundaries below are internal to Tourmaline. They impose no interfaces on game objects.

This proposal uses [master at 4ffe6677](https://github.com/striker-samuel/tourmaline/tree/4ffe6677142a96bc53d16ed8fef0a546bb71c841) as its baseline. Each numbered section describes a separate implementation PR. The checkboxes are acceptance criteria for those changes. They have not been run as part of this proposal.

## 1. Resolve geometry settings once

[RunConfig.cpp L689-697](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/src/App/RunConfig.cpp#L689-L697) warns outside 1–4096 MB. Both [PakWorldLoader.cpp L417-435](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/app/src/PakWorldLoader.cpp#L417-L435) and [PakWorldLoader.cpp L620-638](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/app/src/PakWorldLoader.cpp#L620-L638) independently accept every positive environment value. For example, 8192 can be warned about and applied in the same run.

Pass resolved settings to one streamer setup helper. Proposed precedence is explicit CLI, valid environment setting, then automatic sizing. Preserve the CLI's separate supported range. Include the effective value and source in startup diagnostics.

- [ ] In runconfig_tests and pak_host_tests, cover unset, 0, 1, 4096, 4097, 8192, malformed values and conflicting CLI/environment input.
- [ ] For both loading paths, verify effective vertex limits match the logged setting. Retain the existing 6144 MB CLI case and coarse-only behavior.
- [ ] Check that neither loader reparses the environment. Avoid changing unrelated rendering defaults.

## 2. Remove the renderer's importer include

[CMakeLists.txt L93-97](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/CMakeLists.txt#L93-L97) gives engine access to source_import headers even though [CMakeLists.txt L53-55](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/tools/source_import/CMakeLists.txt#L53-L55) links the engine. [WorldRenderer.cpp L10172](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/src/Renderer/WorldRenderer.cpp#L10172) uses a glTF aim-axis helper.

Move the shared coordinate convention into a small neutral header used by importer, renderer and cooking tools. Remove the private importer include path. Review public apphost dependencies separately before changing their visibility.

- [ ] Build engine without the source_import include directory and compile a minimal engine-only consumer.
- [ ] Compare spot and directional light orientation for identity, rotated and parented fixtures before and after the change. Verify cooked and live results agree.
- [ ] Build App, Editor, Cook and Pak. Run architecture_tests and add a guard against reintroducing importer includes in engine sources.

## 3. Type the World asset-service boundary

[world.h L243-259](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/include/Engine/App/world.h#L243-L259) pairs a concrete app manager pointer with erased ownership. [AssetManager.cpp L679-705](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/app/src/AssetManager.cpp#L679-L705) supplies engine World methods. This makes the link and lifetime requirements easy to miss.

Define a small engine-owned service contract for the existing operations. Keep the concrete manager in apphost, preserve handle types and provide one explicit ownership or attachment mechanism. Ensure retained pages are released while the world is still valid.

- [ ] Link an engine-only test with a fake service. Exercise detached calls, attach, load, unload, replace and detach. Confirm existing error behavior.
- [ ] With the real manager, retain two handles sharing a page. Release in both orders, then destroy the world. Check counts, stale handles and exactly-once cleanup in pak_host_tests and world_entity_tests.
- [ ] Build a packaged game unchanged. Keep serialization and package layouts stable.

## 4. Make audio host selection explicit

[AudioRuntime.cpp L111-119](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/app/src/AudioRuntime.cpp#L111-L119) replaces the active instance on registration and clears it on teardown. [AudioRuntime.cpp L685-725](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/app/src/AudioRuntime.cpp#L685-L725) routes free functions through that slot. With overlapping hosts, the earlier instance can remain alive with no route to it.

Decide whether overlapping hosts are supported. Prefer per-session routing with compatibility wrappers. If the supported contract is one host, reject a second registration explicitly.

- [ ] Exercise A alone, A then B, both destruction orders and a fresh host after teardown. Verify the supported routing or explicit rejection and no cross-host voice operations.
- [ ] Cover teardown concurrent with a queued operation under the documented threading contract. Run audiograph_tests and add host-level lifecycle coverage.

## 5. Enforce RHI boundaries before extending backends

[test_architecture.cpp L481-511](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/tests/test_architecture.cpp#L481-L511) enumerates individual headers. A new RHI header can escape this check. Device capability flags at [impl.cpp L128-159](https://github.com/striker-samuel/tourmaline/blob/4ffe6677142a96bc53d16ed8fef0a546bb71c841/engine/src/Vulkan/impl.cpp#L128-L159) also need a clear lifetime.

Discover RHI headers recursively, retaining the two top-level entry headers and reviewed exceptions. In a separate follow-up, group device capabilities under device initialization and teardown. Keep the D3D12 experiment in #519 independent.

- [ ] Add a synthetic nested RHI header with a forbidden include. Require architecture_tests to identify its path. Repeat with quoted and angle-bracket includes and a clean control.
- [ ] For the capability change, test sequential initialization with different mocked feature sets and teardown after partial initialization. Confirm no stale flags.
- [ ] On hardware, compare selected rendering paths and run rhi_upload_barriers_gpu_tests and retirement_fuzz_tests. Record device and driver.

## 6. Let game code handle Play and Replay for a selected scene

**Decision requested.** Should the editor offer an optional, versioned C entry point for projects that want Play or Replay? The conceptual game operation is `play(scene, context)`. The host supplies the selection and available services. Game code decides whether to clone, translate, ignore or combine the authored data, and how to run it.

[TourmalineEditorEntry.h](../editor/include/TourmalineEditorEntry.h) already offers a statically linked C++ hook with a borrowed read-only world, host, project root and optional update and stop callbacks. Preserve that path unchanged. Its C++ references, string views and function wrappers tie both sides to compatible C++ builds. [RuntimeC.cpp](../app/src/RuntimeC.cpp) covers packaged content access. Neither requires imposing a game framework to add a C-compatible Play request.

### Proposed call shape

The game optionally exports one function. A C++ project can wrap it around any existing game function. This sketch illustrates ownership and dispatch. The final header must specify export visibility, calling convention, result codes and service signatures.

```c
#include <stdint.h>

typedef struct tm_world_view tm_world_view;
typedef struct tm_scene_view tm_scene_view;
typedef struct tm_host_api_v1 tm_host_api_v1;

typedef struct {
    uint32_t abi_version, struct_size;
    uint32_t mode;  /* 1 = Play, 2 = Replay */
    const tm_world_view *world;
    const tm_scene_view *scene;
    const tm_host_api_v1 *host;
    const uint8_t *replay_data;
    uint64_t replay_size;
} tm_play_context_v1;

typedef struct {
    uint32_t abi_version, struct_size;
    void *game_state;
    void (*tick)(void *game_state, double seconds);
    void (*stop)(void *game_state);
} tm_play_session_v1;

#ifdef __cplusplus
extern "C"
#endif
int32_t tourmaline_play_v1(const tm_play_context_v1 *request,
                           tm_play_session_v1 *out_session);
```

- **Selection.** Resolve the scene explicitly within the authored world, including unsaved edits. A scene view identifies a particular loaded instance even if the same asset appears twice. Reject stale or ambiguous selection before entry. Never silently substitute the first scene.
- **Access.** Supply opaque, read-only views. The versioned host table must expose scene identity, root enumeration, node transforms and asset identifiers through caller-owned buffers. Make project location, asset reads, input snapshots, logging and a presentation surface discoverable capabilities. A game can ignore any optional service. Keep concrete World, App, renderer and standard-library objects inside their module.
- **Ownership.** The request, views and replay bytes are borrowed for entry only. The game copies what it retains. The host table remains valid through stop and can expose a separately retained immutable snapshot for deferred reads if needed. The game owns mutable state and destroys it in its own module. No allocation crosses the boundary for another module to free.
- **Execution.** In editor-hosted mode, entry returns promptly. Tick and stop are optional. A game with its own scheduler can omit tick. Any retained state or background work requires a stop callback that quiesces it before returning. The standalone executable remains free to own its entire loop. A generic editor with no game linked keeps its current behavior.
- **Replay.** Play carries no recording. Replay passes game-defined bytes with the selected scene. The game decides how to validate the recording, advance time and handle input. Unsupported replay returns a distinct result without starting normal Play. This proposal makes no deterministic simulation guarantee.
- **Compatibility and failure.** Validate sizes, versions and required function pointers before use. The host initializes output capacity and zeroes callback slots. On entry failure the game cleans up and the host discards output. Never unwind exceptions across C. Invoke callbacks serially on the host thread, reject a second start while active, and stop exactly once before releasing services. Select one entry path explicitly when both are available.

### Acceptance criteria

- [ ] Build an unchanged standalone app with its own main and no game hook, an unchanged C++ editor entry, and the generic editor without a linked game. No new required link dependency or base class.
- [ ] Compile the proposed header as C and C++. Link a plain C fixture and a C++ fixture with different state models. Verify both can inspect the selected scene and create independent state without engine headers.
- [ ] Load two instances of one scene, edit the second without saving, then play it. Verify the game sees its edited transform, and stopping leaves both authored instances, dirty state and undo history unchanged.
- [ ] Run entry-only, tick-driven and independently scheduled fixtures. Test repeated Play/Stop, failed entry and duplicate start. Verify no callbacks after stop and no retained borrowed views.
- [ ] Replay a game-owned fixture and verify exact scene identity and payload bytes. Unsupported and malformed recordings must produce explicit failures with no fallback to Play.
- [ ] Test truncated or incompatible tables, absent optional services and stale scene selections. Require diagnostics and no live session on failure. Extend [the session runner tests](../tests/test_editor_game_session.cpp) alongside the ABI fixtures.

Start with static linking and a host adapter. Dynamic loading, hot replacement, a standard replay file format and game framework design are outside this proposal.

## Delivery order

Settings and importer cleanup can proceed independently. Land the architecture guard with its regression fixture. Review asset and audio lifetimes independently before any backend state migration.

The Play ABI can be reviewed and prototyped independently of sections 1–5. Existing applications need no migration.
