# Live gameplay builds for GameProject

Windows and Linux developers can rebuild the native decisions in
[Game.cpp](../samples/04_project_game/game/Game.cpp) during standalone play.
The default build links the same code directly, without a publication, loader
or watcher. App, Benchmark, the editor and cooked assets do not load GameCode.

## Try it

Use a dedicated local Ninja build tree. Start from the repository root with
the usual compiler environment and installed dependencies.

```sh
cmake -S . -B out/build/live -G Ninja -DCMAKE_BUILD_TYPE=Release -DTOURMALINE_HOT_RELOAD=ON
cmake --build out/build/live --target GameProject_paks
cmake --build out/build/live --target GameProject
```

Launch `GameProject.exe` on Windows or `./GameProject` on Linux from
`out/build/live`. In Game.cpp, change the damage frequency from `1.7f`
to `10.f`. From another terminal at the repository root run

```sh
cmake --build out/build/live --target GameCode
```

The next accepted build changes the pulse immediately, using the existing
time. The same forest audio instance requests its two-second storm crossfade
at ten seconds of simulation time. A formula change can make a visible step.
A failed compile leaves the previous code running. The sample uses the
eight-bin indexed GPU Scene path for its ProjectLit material. Leave the
task/mesh override unset because that shader family requires the family bit.

The initial cook and host build refresh the sample catalog. An edit to Game.cpp
followed by a GameCode build compiles, links and publishes that module alone.

## Ownership and restart boundary

- [GameModule.h](../app/src/GameModule.h) defines one C query export.
  The host copies a table of three synchronous functions. The module borrows
  its state and services for one call. Keep engine resources, memory ownership,
  asynchronous completion handlers and exceptions on the host side.
- Keep the layout in [GameContract.h](../samples/04_project_game/game/GameContract.h)
  self-contained. Changing either contract header changes the compatibility
  ID, even for comments. It also includes compiler, target, configuration
  and common ABI flags. Keep the two targets' calling convention and packing
  identical. Bump service or state versions when changing units or meaning.
  Rebuild GameProject and restart when changing the contract. There is no
  state migration.
- Only use trusted local builds. Library initializers can run before query.
  Module code must have no initializer or shutdown side effects, owned threads,
  retained calls, nontrivial static or thread-local objects, or exit handlers.
  The loader provides no crash isolation.
- The executable checks the initial code before launching. The normal content
  catalog and manifest checks still apply. The game thread starts gameplay
  once, switches only between completed updates and stops once before
  releasing services. A rejected build cannot call gameplay through its table.

## Publishing and recovery

Ninja links into `samples/04_project_game/stage` inside the build directory.
The publisher copies the library and available linker symbols to an immutable
`live/images/<generation>` directory. Only after the copies close does it
replace `live/current.json`. Use a single publisher per build tree. On MSVC
the DLL records the PDB basename, so each image can resolve its sibling PDB.

The loader accepts a bounded version 1 manifest, a 32-character lowercase
hex generation and the exact platform filename. It constructs paths from the
configured build root. It rejects redirected files and rechecks the manifest
after query. The watcher tracks only the manifest. A periodic reread covers
missed events, and the loader retries missing files with a bounded delay.
A rejected library stays skipped until a new generation or a host call to
`RequestRetry()`. Look for `[GameCode]` in stderr for build IDs, disposition,
load, query, swap and unload times.

- To repair a publication or reissue the staged image, build
  `GameCode_publish`. The loader does not persist rollback across launches.
  Rebuild known-good source to publish it again.
- After all games and debuggers have closed, build `GameCode_prune` to remove
  older published libraries and symbols. The current generation stays.
- Use `GameContractTests` to test static pulse and cue parity. With hot reload
  enabled, `GameModuleTests` also exercises actual C libraries, bad contracts,
  superseded candidates, repeated writes, retained state and 100 swaps.

```sh
cmake --build out/build/live --target GameContractTests GameModuleTests
ctest --test-dir out/build/live -R "game_(contract|module)_tests" --output-on-failure
```

## Local validation, 29 December 2026

Ninja Release, MSVC 19.52 with native symbols, Ryzen 9 7900X, RTX 5070 Ti,
10,240-byte GameCode DLL. The hidden Vulkan window presented immediately
at 3840×2160 with 2880×1620 internal rendering, linear tonemap scaling,
no DLSS or AA and the shared pipeline cache enabled. SDL used dummy audio.
The following numbers describe the small GameProject scene.

A test host logged the current generation, state address, world, audio handle,
packed material and timers on every tick. In a paced test under a Windows
debugger the control build with a compile error left the publication unchanged.
New formulas ran at simulation times 8.50, 10.78 and 13.42 seconds. All 940
ticks used the same state, world and forest instance. There was one two-second
crossfade request. DbgHelp resolved four matching sibling PDBs while previous
symbol files remained locked. Each gameplay edit compiled one object, linked
one DLL and published it. The host executable and content were unchanged.

Two unpaced runs without the debugger each changed the formula three times
during 1,250 measured frames. The first generation had already been loaded
before these runs. The table shows wall time in milliseconds. Edit to tick
includes the build, publication, detection and first call. The frame column
measures the interval between consecutive starts of the gameplay update.

| Run | Build command | Edit to first new tick | DLL load | Switching frames | Loop p50 / p95 / max |
| --- | ---: | ---: | ---: | ---: | ---: |
| First | 550–557 | 561–568 | 9.98–10.56 | 17.66–17.92 | 3.44 / 3.82 / 43.34 |
| Repeat | 551–555 | 564–567 | 9.72–14.07 | 17.07–21.53 | 3.44 / 3.82 / 21.51 |

The 43.34 ms outlier was a different frame, during compilation, with
0.001 ms inside gameplay. Its cause is unresolved. Synchronous library
loading still hitches. Query took about 0.002 ms, table swap was below
the 0.001 ms reporting precision and unload took 0.019–0.024 ms.

On the same workload without recompilation the 840-frame hot host measured
3.38 / 3.73 ms p50 / p95 and the static host measured 3.37 / 3.73 ms.
A separate material update fix removed 843 redundant ray scene rebuilds
in the static run. The old and new paths produced identical decoded RGB
at frames 52, 161 and 608.
