# Cook map properties with the scene

ForestDescent, Bistro Valley and Cinder Sound use the transform references
in their own `.tour` files. Ship the resulting pak. The sample host no
longer opens a level map or camera graph from the working directory.

## Which host to use

The stock `App` opens cooked worlds in free flight. Authored effects, lights,
terrain and audio load without installing a simulation. An existing animation
clip takes precedence. For a missing clip, the host tries `TOURMALINE_ANIM`
and then the asset’s recorded references through the project registry.

For multi-pak projects the entry pak owns its embedded terrain. With a
detached terrain, a single candidate is selected automatically. If several
are mounted, pass `--terrain-pak NAME` with the mounted name or an unambiguous
filename. A missing, conflicting or unreadable terrain fails the load.

The external `IslandApp` project owns the rolling bodies, scripted camera,
Bistro placement, live detail, navigation and runtime fixture lab.
Build it separately and set
`$islandHost` to its absolute executable path for the examples. The
Tourmaline checkout builds without that project. Offline probe sweeps and
mirror stress tests use `Benchmark` with an explicit positive `--bench` count.

Project hosts link `tourmaline_apphost`. Install project-specific
`PakAppConfig::passDefaults`, `createDriver` and `prepareWorld` hooks before
calling `RunPakApp`. The driver runs during benchmarks. Normal extension
elements such as audio are opt-in during measured runs. Viewers treat a turn
or move without a frame count as a 300-frame benchmark.

## Why these properties belong to the scene

A separate map path let a run pair one terrain bake with another map's fog,
navigation and camera. The two formats used after #466 also let the Python
generator and C++ host disagree about how to read the same file. The
existing scene tables preserve component ownership through node remapping.
The normal pak registry carries the layout, and the scene blob carries the
values. No new pak section or binary map format is required.

## Migrate

1. Rebuild Cook, Pak, Benchmark and the external sample host. Keep the old source and
   pak until you have compared the replacement. Existing paks lack these
   associations and must be recooked.
2. **ForestDescent** — follow the [island build](nvforest_scene.md) with
   an unused output directory. Supply the original SnowDescent project,
   including its build-time `zones.json` and the graph named by
   `descent.camera.graph`. If you only have the converted MessagePack
   copy, restore the original input from the source project or use the
   one-time recovery below. The generator passes probe and placement
   settings in memory and stages weather, daylight and cloud data through
   the existing cooked terrain effects pipeline. It emits the course,
   samples, camera, shots and rolling bodies into ForestDescent.tour.
   It passes `--schema benchmarks/maps.nodeschema` to Pak automatically.
   Use `TOURMALINE_FOREST_DESCENT=1` for playback. Existing seek and
   stress options still apply. The source graph is embedded at build time.
3. **Bistro Valley** — use [the five volume nodes](../benchmarks/bistro_valley.tour)
   for both the terrain generator's `--zones` input and Pak's `--tour`
   input. Follow [the valley recipe](bistro_terrain.md#valley-fog-and-ecotopes).
4. **Cinder Sound** — use [the Cinder scene](../benchmarks/cinder_sound.tour)
   for the shell. For the detailed variant use the generated CinderSound.tour,
   which includes the same nodes plus buildings and lights. Follow
   [the rebuild steps](cinder_sound.md#rebuild-the-map).
5. For both terrain scenes pass `--schema benchmarks/maps.nodeschema` to
   Pak and set `TOURMALINE_BISTRO_TERRAIN_ZONES=1`. Clear that variable
   for the dry and river-only benchmarks. Replace old path values in
   personal launch profiles. Regenerate terrain paint whenever a region
   moves, changes shape or changes habitat. Recook after any property edit.
6. Move the pak to a clean directory, keep the normal engine resources,
   and run without the original zone files or camera graph. To roll back,
   restore the matching older host, pak and sidecars as a set.

### Recover a converted SnowDescent source

Only if the original input is missing, run this once in the **source**
directory with the old Python environment that has msgpack installed.
Exclusive creation protects any existing source. Keep graph paths relative
to the source directory. The regular build and runtime do not need msgpack.

```python
import json
from pathlib import Path
import msgpack

source = msgpack.unpackb(Path("zones.msgpack").read_bytes(), raw=False)
if not isinstance(source, dict) or "descent" not in source:
    raise ValueError("Expected the SnowDescent source")
with Path("zones.json").open("x", encoding="utf-8") as output:
    json.dump(source, output, ensure_ascii=False, indent=2, allow_nan=False)
```

## Authoring and validation

```text
createTransform -root -name "Willow Bend" -t 15 41 -80 0 39 0 -s 184 28 395;
setEnvVolume -ref 0 -t 20 108 0.00155;
setSchema -ref 0 -at 46106 -t 0;
```

`-root` gives the transform an independent world-space pose so hiding the
shell cannot shrink the volume. `-ref` is the zero-based creation ordinal
within the transform family. Attachments must follow their owner. Keep
the region inputs in the one-command-per-line form used by both fixtures.
Terrain painting uses world-space boxes, yaw in degrees and positive
half extents. It supports the sample subset of the scene language.

`setEnvVolume` takes priority, feather in metres and extinction per metre.
The optional remaining eleven numbers are sky RGB, sky intensity, fog RGB,
fog density, scattering, height base and height falloff. The default look
comes from the scene. The ecotope values are 0 for wetland, 1 for meadow
and 2 for heath. Site markers use the same ordering.

`setSchema` uses the stable ID after `-at` and the declaration order in
[maps.nodeschema](../benchmarks/maps.nodeschema). This authoring command
supports float scalars, vectors and fixed arrays followed by one optional
terminal string supplied with `-v`. Keep the field order stable. Use a new
ID for incompatible changes. Navigation world IDs use decimal text to
preserve all 64 bits. Course samples use indexed blocks of 32. The camera
graph escapes percent, newline and semicolon as `%25`, `%0A` and `%3B`.
The sample host expects one course and one camera per active descent.
Rolling settings retain the existing actor ordering and mesh lookup.

Project builds automatically pass the project's sorted `.nodeschema`
files to Pak. Direct Pak invocations still take explicit `--schema`
arguments. When the editor saves, it keeps independent roots in world
space and rewrites schema and volume references in the order of the
surviving transforms.

## Acceptance checks

- Run `python -m unittest discover -s tools/tests -p "test_map_nodes.py" -v`
  and repeat with `test_bistro_terrain.py`. Check the generated descent
  against the native fixture, the five valley masks, boundary continuity,
  three Cinder sites and malformed references.
- Build PakHostTests and run `ctest --test-dir out/build/x64-Release -R pak_host_tests --output-on-failure`.
  Run the external host’s `island_tests` and `bistro_detail_tests` too.
  Verify the scene survives pak round-trip and reordered rows, both camera
  banks resolve, 3 actors expand to 500, and malformed payloads fail.
- Run the valley flight and inspect Westmere, heath and the rotated bend.
  Expect five volumes plus the base look. Confirm Cinder's basalt,
  navigation world 40601, sun direction and local fog.
- Run the island normally and with `--descent-500`. Compare the first shot,
  panorama toggle, seek, chrome focus, illumination and body count against
  the matching old run. Remove the sidecars and repeat. A missing course
  or camera must fail with a diagnostic.
