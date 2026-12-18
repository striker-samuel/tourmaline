# Time of day and probe interpolation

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
- Each manifest row marked `night` binds a day KTX2 and its sibling
  `_night.ktx2`. Both trace the same scene and use the same fitted box
  and GGX mip chain. Night turns off the sun, uses the clock's night sky
  color and retains static local lights and emissive materials. A pair
  costs two textures and one lighting slot. An incomplete pair fails
  packaging. Legacy rows still use their single texture.
- The scene stores `cubemapNight` and `cubemapOctreeBudget` as export
  attributes. Explicit CLI values win. When the scene and CLI omit the
  night option, the cook preserves the existing capture set's mode.
  Use `--cubemap-night off` to return to a single bake.
- Enable the clock and `blendProbes` as above. The renderer interpolates
  linear radiance with the same solar weight as baked GI. It samples a
  single endpoint in full day or night. Disabling either switch selects
  the day capture. Both endpoints stay resident together, so scrubbing
  the clock causes no texture reloads.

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
Pins have a separate list. Each view keeps at most 64 GPU rows including
pins. The stream budget defaults to 48 automatic rows. Covering probes
can exceed that target up to the remaining capacity. Once primed, each
view loads at most two rows every four frames and retains a small margin
to limit churn. The manifest and the index live in CPU memory. This path
streams GPU residency within the bound scene, independently of the
[proposed per-tile cascade format](cascaded_cubemap_tiles.md).
