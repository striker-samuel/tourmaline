# Clarify runtime ownership and enforce engine dependency boundaries

Should the engine build independently of source import and concrete app services? I propose tightening dependencies incrementally while preserving game-facing APIs and the existing renderer and Vulkan implementation files.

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

## Delivery order

Settings and importer cleanup can proceed independently. Land the architecture guard with its regression fixture. Review asset and audio lifetimes independently before any backend state migration.
