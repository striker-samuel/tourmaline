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
cubemaps retain their existing selection and streaming behavior.
