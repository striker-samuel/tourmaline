# Tourmaline viewer and application host

Use `App` to explore a cooked scene, `Benchmark` to measure a fixed run, or
`tourmaline_apphost` to run your own C++ game. The viewer plays authored scene
audio. It does not run the sample game's callbacks.

## Run the viewer

Follow the [platform setup](../README.md#getting-started) through the CMake
configure step. Configure from the repository root. This directory depends on
targets and shader staging defined by the parent build.

With the default content layout, run the following from the repository root.

### Windows (Developer PowerShell)

```powershell
cmake --build out/build/x64-Release --target App demo_content
Push-Location out/build/x64-Release
try { .\App.exe --project content\paks\sponza_10.tapp } finally { Pop-Location }
```

### Linux (Bash)

```bash
cmake --build out/build/linux-Release --target App demo_content
(cd out/build/linux-Release && ./App --project content/paks/sponza_10.tapp)
```

The viewer opens Sponza. To try Animated Knight instead, replace the
`--project` argument and its value with `--pak content/paks/knight.pak` if
that file is installed. Run `.\App.exe --help` or `./App --help` from the build
directory for the full option list.

## Choose an entry scene

| Content you have | Arguments | Scene selection |
| --- | --- | --- |
| Project manifest | `--project content/paks/sponza_10.tapp` | The manifest selects the entry scene and lists the required paks. Keep the referenced files beside it in their published layout. |
| One archive | `--pak content/paks/knight.pak` | Defaults to index 0. Use `--scene-index N` or `--scene NAME` to select another scene. |
| Several archives | `--pak world.pak --pak shared.pak --scene NAME` | All archives share one content session. Omit `--scene NAME` to use the first archive containing a scene. |

Use the cooked scene name for `NAME`. Choose only one selector. Leave
`--pak`, `--scene` and `--scene-index` off a `--project` launch. Import and
cook source assets such as glTF and `.tour` files before opening them in App.

For a [shared content directory](../README.md#shared-content-and-portable-builds),
point `--content-dir` at the parent of `paks/`. For example, use
`--content-dir /data/content --project sponza_10.tapp` for a manifest in
`/data/content/paks/`. Keep `engine-shaders.pak` next to the executable.

## Measure a run

Build the [Benchmark target](CMakeLists.txt) and supply a positive measured
frame count. These commands reuse the Sponza download and print GPU timings
as JSON lines. They require a Vulkan device.

```powershell
cmake --build out/build/x64-Release --target Benchmark
Push-Location out/build/x64-Release
try { .\Benchmark.exe --project content\paks\sponza_10.tapp --bench 120 --bench-passes } finally { Pop-Location }
```

```bash
cmake --build out/build/linux-Release --target Benchmark
(cd out/build/linux-Release && ./Benchmark --project content/paks/sponza_10.tapp --bench 120 --bench-passes)
```

For repeated comparisons, see the [scenario catalog](../benchmarks/README.md).
For CPU-only scene iteration and bounds tests, build `CpuBenchmark`. Its
[synthetic workload](src/cpu_benchmark_main.cpp) runs without a window or Vulkan device.

## Where to make changes

| Task | Start here |
| --- | --- |
| Change viewer startup or audio wiring | [main.cpp](src/main.cpp) |
| Add a command-line option | [PakAppArgs.cpp](src/PakAppArgs.cpp) and [Host.h](src/Host.h) |
| Trace startup, package loading or scene selection | [PakApp.cpp](src/PakApp.cpp), [PakPreload.cpp](src/PakPreload.cpp) and [PakWorldLoader.cpp](src/PakWorldLoader.cpp) |
| Add a gameplay callback | [Runtime.h](src/Runtime.h) and the [GameProject example](../samples/04_project_game/main.cpp) |
| Change benchmark startup | [benchmark_main.cpp](src/benchmark_main.cpp) |
| Change shader or runtime file staging | [HostSetup.cmake](../cmake/HostSetup.cmake) |
