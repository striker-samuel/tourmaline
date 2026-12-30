# Time of day and probe interpolation

## One fixed sun for a baked world

In the editor's **Environment** panel, select the source you plan to cook.
Under **Sun (environment)** open **Fixed sun by date and location**.

1. Choose a year and a one-based day of year. Day 60 is February 29 in a
   leap year and March 1 otherwise. The panel shows the calendar date.
2. Enter latitude (north positive), longitude (east positive), decimal local
   hour and the UTC offset in effect on that date, including daylight saving.
   For example, try Madrid on day 172 of 2026 at 14.0, latitude 40.4168,
   longitude -3.7038, UTC+2. The editor never queries the machine's location
   or time zone.
3. Set the full-daylight intensity in lux. Check the azimuth (clockwise from
   +Z north toward +X east), signed altitude and direct lux. Changing these
   inputs alone leaves the lighting and bake inputs untouched.
4. Click **Apply fixed sun**. This stops day/night preview and writes the
   direction, direct lux, sun RGB and sky RGB into the selected environment.
   An existing scene directional takes precedence in the cooker, so Apply is
   disabled while one exists. Keep that light for manual control or remove
   it if the environment should own the sun.
5. Save the tour, rebuild affected lighting and cook normally. One instant
   uses the standard static lighting path. No paired GI volumes, time sweep
   or night reflection set is required.

The editor remembers the last inputs per tour in `fixedSun.inputs`.
The saved environment values are authoritative, so manual edits survive
reload. Applying again starts from the engine's default daylight colors,
preserves sky intensity and exposure, and replaces any manual sun or sky
tint. The shared solar approximation supplies position. The preview's
artistic twilight curves supply color and attenuation. Below the horizon
the stored elevation is zero and direct lux is zero.

This workflow adds no runtime clock. Explicitly enabling the independent
viewer or game clock below can still override the authored lighting.

## Animated preview and runtime clock

In the viewer, open the settings under **Atmosphere** and enable **Time of
day**. Scrub the local hour, or enable playback and set seconds per day.
The editor's environment panel also supports physical solar position from
date, latitude, longitude and UTC offset. Playback continues when the panel
is closed. The editor stores its preview settings separately from the base
scene lighting.

Game code can use the same settings on the frame thread.

```cpp
auto& clock = context.renderSettings().TimeOfDay();
clock.hour = 5.75f;
clock.daySeconds = 180.0f;
clock.playing = true;
clock.enabled = true;
clock.blendProbes = true;
```

For baked indirect light, bind the day and night GI handles once with
`AssetManager::SetGIBlend(day, night, 0.f)`. Keep both sets resident.
The clock uses sun elevation to crossfade between their evaluated lighting.
The night weight is one below −6° and zero above 8°, with a smooth
transition in between. Direct sunlight reaches zero at the horizon.
Turning off the clock or its probe blend restores manual blend control.
The shader uses the spherical Gaussian representation when two sets are
active. Only set A has compact directional atlases.

For repeatable captures the following startup settings are available.

| Environment variable | Meaning |
| --- | --- |
| `TOURMALINE_TIME_OF_DAY` | Local hour from 0 to 24. 24 wraps to midnight |
| `TOURMALINE_DAY_SECONDS` | Playback period in seconds, 1 to 86400. Starts at noon if the hour is omitted |
| `TOURMALINE_DAY_PROBES` | Cooked GI volume path in the loaded world for endpoint A |
| `TOURMALINE_NIGHT_PROBES` | Cooked GI volume path in the loaded world for endpoint B |

Supply both paths together. Use a baked-probe ambient mode for this
comparison. Missing bakes fall back to the scene GI bindings. The clock
can run without a baked pair. Dynamic DDGI follows the animated sun and
sky and clears history on large jumps. The pair controls baked diffuse
and rough specular GI and the volume lighting used by fog. Reflection
cubemaps use their own capture set, independent of the GI volume paths.

For parallax rooms behind facade glass, see [Window interiors](window_interiors.md).
The material samples a separate atlas and follows solar elevation even without a probe pair.

## Prebaked reflections

In the editor, open **Export Settings → Cubemap captures**. Enable **Bake
night reflections** and **Octree placement (adaptive)**, then choose the
cell sizes, depth and **Cell budget**. Use **Update cubemaps now** to
refresh the loose files. Pack the scene to use them in the runtime.
The equivalent capture-only command for an imported scene is

```powershell
Cook.exe content --tour Scene.tour --quick-bakes on --cubemap-night on `
  --cubemap-octree on --cubemap-octree-max 8 --cubemap-octree-min 2 `
  --cubemap-octree-depth 4 --cubemap-octree-budget 400
Pak.exe content --tour Scene.tour --out-pak Scene.pak
```

- Place manual cubemap nodes as usual. Those and `--cubemap-extra-pos`
  stay pinned alongside automatic captures. The octree budget defaults to
  128 cells and affects only offline subdivision. Empty or occluded cells
  can yield fewer captures. The editor preview estimates placement before
  the final depth and radiance checks.
- In paired mode each manifest row marked `night` binds a day KTX2 and its sibling
  `_night.ktx2`. Both trace the same scene and use the same fitted box
  and GGX mip chain. Night turns off the sun, uses the clock's night sky
  color and retains static local lights and emissive materials. A pair
  costs two textures and one lighting slot. An incomplete pair fails
  packaging. Legacy rows still use their single texture.
- The scene stores `cubemapNight` and `cubemapOctreeBudget` as export
  attributes. Explicit CLI values win. When the scene and CLI omit the
  night option, the cook preserves the existing capture set's mode.
  Use `--cubemap-night off` to return to a single bake.
- In paired mode enable the clock and `blendProbes` as above. The renderer interpolates
  linear radiance with the same solar weight as baked GI. It samples a
  single endpoint in full day or night. Disabling either switch selects
  the day capture. Both endpoints stay resident together, so scrubbing
  the clock causes no texture reloads.

## Solar captures and diffuse SH9

New bakes project each capture into nine RGB spherical harmonic coefficients
before GGX filtering. Existing packages keep their original lighting until
recooked. To try the inexpensive configuration in a large world, place
reflection probes manually in important rooms, enable octree placement
and use the following command.

```powershell
Cook.exe content --tour Scene.tour --quick-bakes on --cubemap-solar on `
  --cubemap-diffuse-only on --cubemap-octree on --cubemap-octree-budget 400 `
  --cubemap-size 128 --cubemap-rays 128 --cubemap-spp 2
Pak.exe content --tour Scene.tour --out-pak Reflections.pak
```

- `--cubemap-diffuse-only on` limits **automatic** captures to 16×16
  per face and skips GGX filtering, texture files and reflection slots
  for those rows. Pins retain the requested reflection resolution and
  also contribute diffuse light. Set this flag to `off` to bake full
  reflections at every position.
- `--cubemap-solar on` implies night and enables the schedule below.
  Set it to `off` for the older single or paired mode. These two cook
  flags inherit the loose manifest's mode on incremental bakes.
- The clock uses actual sun elevation to bracket the keys and azimuth
  to select the rising or setting arc. The bake uses the engine's
  artistic sun path. Physical clocks approximate local solar directions
  with that same path. Turning off the clock or `blendProbes` selects
  the authored lighting.

| Sun elevation | Captures |
| --- | --- |
| −6° or lower | One dark sky shared through the night |
| 0° | One shared horizon without direct sun |
| 3°, 12°, 32° | Separate morning and evening captures at each angle |
| 75° or higher | One shared high sun |

The solar set contains nine clock keys and one authored key. This
multiplies storage for full reflections. Each resident row exposes
at most two GGX chains. The renderer reuses the shared key at a
transition. When a scrub skips an interval, one pending texture can
wait for its partner before publication. With an extremely fast clock,
lower priority reflections can lag the sun. SH9 evaluates the current
keys immediately, even when reflections are disabled.

The `sh9` manifest payload stores 27 finite floats per key in world
space, or 108 bytes of coefficient data in memory. The projection uses
cube texel solid angles, then folds the Lambert kernel and division by
π into the polynomial. Two camera-local 12×6×12 grids cache the four
nearest covering probes per node. The outer spacing is four times the
inner spacing. The GPU reads a fixed 193,568 bytes of grid storage per
flight and interpolates four nodes per level. Grid cells outside the
field fade back to the sky. Thin walls can still leak light because
SH9 stores no depth.

Only distant heightfield terrain and its planar reflection evaluate SH9.
The shader skips the grid within 256 m of the eye and fades it in through
512 m. Automatic cell spacing is half the median capture radius clamped
to 128–4096 m. Even the smallest automatic outer grid extends about
2.56 km horizontally. Coverage still needs captures with influence
radii appropriate for that scale. Small interior probes cannot light
a landscape by enlarging the grid.

The default DDGI source uses two live cascades fading to sky IBL on
ray-query devices. Select Automatic GI (`TOURMALINE_AMBIENT=all`) for
distant terrain SH9 and near live DDGI. Inside a baked region this mode
fades into visibility-aware pages. Devices without ray queries can use
the pages directly. Solar DDGI shares its elevation keys, morning and
evening selection and interpolation weight with solar cubemaps and SH9.
All DDGI keys stay resident. Fixed pages require a matching stationary sun.
See [baking and comparisons](ddgi_interactive_baking.md).

```cpp
auto& settings = context.renderSettings();
settings.SetDiffuseProbesEnabled(true); // distant terrain
settings.SetDiffuseProbeSpacing(0.f);    // automatic
settings.SetNearDdgiEnabled(true);       // automatic near mesh GI
settings.SetDdgiShadowLift(0.f);         // linear reference
```

`TOURMALINE_DDGI=0` disables automatic DDGI. `TOURMALINE_SH9=0`
independently disables the distant terrain field.
`TOURMALINE_CUBEMAP=0` disables the reflection contribution independently.

## Reflection world channel

`Engine/WorldPartition/CubemapChannel.h` exposes the world's
`environment.reflections` channel. The immutable snapshot holds the
manifest in file order. A sparse 3D bounding volume hierarchy splits
the occupied centers along their widest axis and stores the maximum
influence plus fade per branch. Game code can query the same field on
the frame thread, independently of GPU residency.

```cpp
using namespace tour::worldchannels;
if (world.channels) {
    auto* channel = world.channels->Get<CubemapChannel>(CubemapChannel::Id);
    if (auto field = channel ? channel->Snapshot() : nullptr) {
        std::array<CubemapField::Hit, 8> scratch{};
        for (auto id : field->Pins())
            inspect(field->Rows()[id]);
        for (const auto& hit : field->Query(eye, scratch))
            inspect(field->Rows()[hit.row]);
    }
}
```

Queries prioritize covering spheres, then distance and file order.
`Query` selects automatic reflection rows. `QueryDiffuse` includes all
rows with SH9, including pins and diffuse-only positions.
Pins have a separate list. Each view keeps at most 64 GPU rows including
pins. The stream budget defaults to 48 automatic rows. Covering probes
can exceed that target up to the remaining capacity. Once primed, each
view loads at most one new row every other frame and retains a small margin
to limit churn. The manifest and the index live in CPU memory. This path
streams GPU residency within the bound scene, independently of the
[proposed per-tile cascade format](cascaded_cubemap_tiles.md).

## Sponza probe benchmarks

Stage the locally cooked Sponza package at `content/paks/Reflections.pak`
relative to the Benchmark executable. The separate catalog keeps the
demo project's original camera and release benchmarks intact.

```powershell
python tools/perf_harness.py list --catalog benchmarks/sponza_probes.json
python tools/perf_harness.py bench --catalog benchmarks/sponza_probes.json `
  --scenario sponza-probes-aisle --exe out/build/x64-Release/Benchmark.exe `
  --repeat 5 --output out/perf/sponza-aisle
```

All four scenarios use 600 measured frames, 3840×2160 output and 0.75
internal scale. `sponza-probes-atrium` holds the demo camera at 10:00.
`sponza-probes-sunrise` keeps that camera still and advances from 05:00
with a 20-second day. `sponza-probes-aisle` and `sponza-probes-flight`
follow the open center aisle from (−9, 2, 0) to (5, 2, 0) at 1.4 m/s.
The aisle uses fixed daylight. The flight starts at 18:00 with the same
accelerated clock. Increasing the frame count extends the path into the
wall. Keep the product of speed and frame count at 840 for this route.

Set `TOURMALINE_HITCH_LOG=0.01` for diagnostic runs. The CPU timings
include key reads, texture creation, upload flushes and frame phases.
Retired GPU timestamps belong to earlier submissions. Benchmark one-shot
PNG export runs after the measured loop and retains the requested frame.
