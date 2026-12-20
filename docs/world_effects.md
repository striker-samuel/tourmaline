# World effects

A terrain world can own procedural assets, water, weather, the daylight clock
and material palettes. The renderer activates them when it loads the world.
Gameplay can supply moving bodies for interactive wind and powder. A free
camera still gets the ambient effects when there are no bodies.

## Authoring

Put a version 2 JSON definition in `terrain/world.effects`. Give each graph
a stable 32-character lowercase hexadecimal GUID in its `.procedural.meta`
file. Stage graph and metadata pairs under `terrain/effects/`. The terrain
cooker resolves GUIDs recursively. Renaming a graph with its metadata leaves
its bindings intact.

This example uses three assets from [the sample library](../tools/procedurals).
The wave and surface graphs run globally. Only the snow ecotope activates
the alpine flake graph.

```json
{
  "version": 2,
  "waterLevel": 29,
  "startHour": 16.76,
  "daySeconds": 3890,
  "procedurals": [
    "b285fa9d6c824e619f782ebd8659293d",
    "1c3907fed613479394ec4bb679e070f8"
  ],
  "moonIntensity": 3300,
  "ssr": true, "ssgi": true, "diffuseProbes": true,
  "atmosphereScale": { "referenceY": 29, "heightScale": 1.1, "distanceScale": 1.45 },
  "weather": {
    "ecotopes": {
      "summit": { "profile": "heavyStorm", "temperatureC": 7, "fogDensityScale": 0.18, "sunScatterScale": 0.34 },
      "dune": { "profile": "clear", "temperatureC": 37, "fogDensityScale": 0.18, "sunScatterScale": 0.47 }
    },
    "lapseRate": 11, "nightCooling": 10,
    "stormExtinction": 0.00072, "windGain": 1.1, "heatPixels": 4.5
  },
  "ecotopes": {
    "dune": { "mask": "heath", "assets": "sand" },
    "summit": { "mask": "snow", "assets": "powder" }
  },
  "assetPalettes": {
    "sand": {},
    "powder": {
      "snowLine": 1650,
      "procedurals": ["2f97f795ad0444cfaed093c4f3c38f89"]
    }
  }
}
```

[Forest descent](../tools/forest_descent.py) stages seven examples. Project
assets with matching GUIDs take precedence over the examples during staging.

| Asset | Effect |
| --- | --- |
| [alpine](../tools/procedurals/alpine.procedural) | Wind-driven flakes with higher emission in storms |
| [cliff_streamers](../tools/procedurals/cliff_streamers.procedural) | Wind streaks on the mountain |
| [rolling_wake](../tools/procedurals/rolling_wake.procedural) | Swept wind volumes affecting grass and particles |
| [island_surface](../tools/procedurals/island_surface.procedural) | Grass placement and varying foam ribbons |
| [beach_stones](../tools/procedurals/beach_stones.procedural) | Instanced shoreline detail meshes |
| [breakers](../tools/procedurals/breakers.procedural) | Ocean wave settings and pulsed GPU spray |
| [contact_debris](../tools/procedurals/contact_debris.procedural) | Contact powder, sand, torn blades and splash |

## Weather and contacts

The optional weather channel reads the painted ecotope weights and
alpine height band. Each entry under `weather.ecotopes` names a declared
ecotope. Its profile is `clear`, `storm` or `heavyStorm`. The weighted
class (0, 1 or 2) rounds to the nearest state, so the boundary between
clear country and a severe storm can have ordinary storm conditions.
The three intensities are zero, `stormStrength` (default 0.55) and one.
The renderer eases intensity changes during play. Probe sweeps resolve
the exact profile at the capture point for every face and solar key.
Set `weather.active` to a profile name to fix the entire map to that
state before baking. The forest builder accepts `--weather clear`,
`--weather storm` or `--weather heavyStorm` to set it for capture
and playback in a fresh output directory. Omit it for ecotope-driven
selection.

Supply daytime temperatures in Celsius at the atmospheric datum. A
missing entry defaults to 20 degrees and clear weather. The channel
blends temperature continuously across ecotopes, then subtracts the lapse rate times the scaled height in kilometres above
`referenceY`. The solar clock applies up to `nightCooling` degrees of
additional cooling. The sample uses an artistic lapse rate of 11 degrees
per kilometre. Both the vertical scale and the horizontal optical scale
come from the world's existing `atmosphereScale` settings.

The camera's weather controls sun and sky attenuation, cloud coverage,
wind gain and fog. A storm reduces height falloff so volumetric fog
can reach the summit. Heat shimmer builds between 27 and 36 degrees,
diminishes in storms and fades at night. The composite shader scales
the ray length by `distanceScale` and uses a depth test to protect
silhouettes. The displacement limit is in internal pixels. This is a
local weather model. It does not integrate a changing temperature
along the ray or relight baked reflection probes.

Each weather ecotope accepts `fogDensityScale` and `sunScatterScale`.
Both default to 1 and accept values from 0 to 4. The first scales base
volumetric density before adding storm extinction. The second scales
the sun contribution to volumetric scattering. Both follow the camera's
ecotope weights. A short exponential blend smooths crossings in live
views. Reflection captures evaluate each station independently.

### Cloud volume

The `clouds` world channel controls coverage, convection, wind and two
altitudes. Define `coverage` and optionally `convection` as equally sized
square grids of bytes. They share one linear-clamped RG8 weather texture.
For the same coverage, low convection favours flat stratus and high
convection builds taller cumulus. Omitting convection uses 175. Storms
increase both values. For example, this fragment keeps coverage constant
while changing cloud type from west to east.

```json
{
  "clouds": {
    "lowerY": 2400, "upperY": 5300, "windX": 13, "windZ": -5,
    "coverage": [[160, 160], [160, 160]],
    "convection": [[20, 235], [20, 235]]
  }
}
```

At world load, Tourmaline generates a periodic 64³ RGBA8 volume (1 MiB).
Red holds broad variations in density. Green, blue and alpha carry cells
of decreasing size for lobes and edge erosion. A thin cirrus layer at
`upperY` uses stretched slices of the volume. The lower bank extends
around `lowerY`. The weather grid stays in place as wind advects the
density and shears cloud tops. Opaque depth clips the ray, including
when the camera is inside a cloud.

The design draws on Andrew Schneider's [SIGGRAPH 2017 overview](https://www.guerrilla-games.com/read/nubis-authoring-real-time-volumetric-cloudscapes-with-the-decima-engine)
and the vertical profiles and light transport described in
[Nubis, Evolved (SIGGRAPH 2022)](https://d3d3g8mu99pzk9.cloudfront.net/AndrewSchneider/NubisEvolved/NubisEvolved-NoVideos.pdf).
The noise generator, shader and parameters are local implementations.
The shader places samples on camera-relative shells, starting at 45 metres
and increasing the spacing by 8.2% per shell. It jumps to the first shell
intersecting the bank, takes up to 46 samples, skips light taps in empty space
and stops when throughput falls below 0.8%. Three samples toward the sun
estimate self-shadowing. A narrow forward lobe highlights backlit edges.
Three approximate scattering orders reuse that optical depth at half,
quarter and eighth strength. Each order carries less energy and scatters
it more broadly, lifting dense interiors without extra texture reads.
Distant samples fade toward the background using the world's distance
scale and aerial perspective.

Terrain and sky read the same cloud parameters and clock from the frame.
For a lit terrain pixel the shader samples the projected weather grid once
and takes four filtered samples through the lower bank toward the sun.
The integral starts above the ground, so a peak can rise above its own
cloud shadow. Long projections fade near the horizon. Storms reduce the
shadow contrast because the weather system already attenuates sunlight.
The result affects direct terrain light and snow glints. Sky light, GI,
trees, other meshes and water keep their existing lighting. Thin cirrus
does not cast a shadow.

The cloud bank needs no separate shadow map, history or new pass. It can
run in the atmospheric composite with local fog, heat shimmer and aerial
perspective all off. Disabling the entire volumetric pass group removes
both the visible bank and its terrain shadow. A baked probe captures one
instant of the moving density.

### Moon and snowfall

The optional `moonIntensity` gives a full moon opposite the sun the
shadowed directional light slot at night. It fades in as the sun drops
12 degrees below the horizon. The clock still uses the sun for probe
selection and daytime heating. A diffuse sky term lets some light reach
vertical foliage and shadowed ground. The sample uses an artistic intensity
for its compressed exposure range.

Procedural graphs can read `Temperature` in Celsius, `Storm` and `Heat`.
The alpine graph fades falling snow from full at freezing to zero at
4 degrees. Between 4050 and 3200 metres of ground elevation the descent
graph increases flake size and rate and narrows the emitter around the
camera. At full storm it stays below the 5000 flakes per second graph limit.

The alpine weight fades in from 420 metres below the authored `snowLine`
to 120 metres above it. The terrain shader and rolling contacts share
`terrain_snow.hlsli`. They allow powder on steeper sheltered slopes and
leave sheer rock exposed. The terrain is the top of the snowpack. At full
cover, the loose layer extends 98 cm below the exposed summit and 127 cm
below sheltered slopes. Roller load and softness determine penetration
up to 60% of the radius and the depth of the layer. The sand limit remains
48% of the radius. Visual grain and the local contact slope can differ
slightly.

The terrain shader estimates subsurface scattering from the snow remaining
under each pixel. It redistributes part of the direct diffuse light around
the smoother slope normal, with a cool forward lobe in backlight. The
effect weakens in compacted ruts. Terrain and cloud visibility attenuate
the scattered sunlight too. Crystal glints still use the local normal and
direct light. This is a local approximation without an extra screen pass
or neighbour reads.

The forest descent uses three rolling pressure textures and eight
loose snow masks. [SnowTrackStamps](../app/src/SnowTrackStamps.h)
generates the 20 KiB of linear R8 texels once per session. A sphere
cuts a rounded groove, a cylinder compresses a broad strip and a capsule
rounds the shoulders of its flatter centre. The profile repeats every
eight metres of ground contact. Loose clumps alternate sides at variable
distances. Losing contact starts a fresh stroke on landing. Sand retains
its smoother swept footprint.

For custom tracks, add a single-channel image or atlas rectangle to
[`StampPalette`](../engine/include/Engine/WorldFields/StampPalette.h)
with `Add(name, width, height, pixels, pitch)`. Keep its returned ID with
that palette. `TerrainTracks::StampTexture` places the mask at a world XZ
position with a heading and full size in metres. Positive depth presses
down. Negative depth piles material up without filling an existing rut.
`StampSweep` takes the contact segment, half-width, depth, cumulative
distance at the start and repeat length. The first and last image rows
should match for a seamless repeat. Both paths write signed centimetres
to the existing 12.5 cm terrain grid. Only changed pages need uploading.
Finer texture features can disappear at that spacing. On restart the
descent detaches the old track pages at once and releases up to 16 per
update to spread the cost of freeing the previous run's tracks.

Use `GpuLitSprites` for flakes, streaks, powder and spray, and `GpuLeaves`
for torn grass. The vertex shader evaluates sun visibility at the
interpolated particle centre. All six vertices use that point so an
entire flake or blade darkens together. The shader uses the same
directional cascades and cloud cover as the ground. Full heightfield
shadows test the ray from the airborne particle's height, even with
volumetric fog disabled. Sky fill and local lights remain independent
of sun visibility. Particles do not cast shadows or sample local shadow
maps. `GpuSprites` retains its emission for effects such as sparks.

Submit solved contacts through `WorldEffects::AddContact`. Set the
surface name to match a `SurfaceContact` producer and supply the world
point, velocity, travel distance and impact speed. The game accumulates
distance over substeps and reports the peak impact once. The sample
produces leaves on grass above the 18 m/s threshold and splash on water
entry. Each material retains a stable emitter even when idle. Each frame
accepts up to 32 contacts, expanded into up to 128 GPU spawn records.
The shaders share the particle pool and draw passes.

## Execution

The terrain cook validates the graphs and writes the definition and a
GUID-keyed table of referenced graphs into the SMPA entry
`terrain/world.effects` (CBOR envelope version 1, 4 MiB limit). Duplicate
asset identities, missing references, invalid connections and route budget
overflows fail the cook. The loader validates and compiles the embedded
graphs once. A cooked launch needs no loose graph files or demo settings.

Graph evaluation on the CPU produces emitter, wind and surface parameters.
The GPU computes the waterline from terrain triangles, writes shoreline
segments, and uses the same segments for indirect foam drawing and particle
emission. A `WaveSpray` producer connected to `GpuSprites` works independently
of a `FoamRibbon` renderer. The producer's `waveSpeed`, `swell`, `chop` and
`whitecaps` parameters tune the ocean shader in the range 0 to 4, with 1
as the default. Water stays a continuous shaded surface. The GPU simulates
and draws the droplets, snow and gust sprites. No coastline scan or particle
readback runs on the CPU.

The world budget is eight sprite routes, four wind layers, four mesh layers
and four foam layers. Motion can supply up to 32 bodies. With no motion,
motion-dependent emitters keep their slots and emit nothing. Surface
placement samples the palette at each candidate. Camera and motion effects
use weights at their respective anchors.

For a standalone check, open the cooked package with `Benchmark --pak
<path> --no-vfs --bench 120` and a camera over the coast. Check the
`[WorldEffects]` route counts in the log. The seven sample graphs produce
seven sprite routes, one wind layer, two mesh layers and one foam layer.
The terrain and particle tests cover package round-tripping, invalid assets,
the shore emitter and the CPU/GPU parameter layout.

## Grounding and lighting

Each flight publishes a root lookup into the selected terrain patches.
Only subdivided blocks need another 8 by 8 table. Placed trees use the
same parent morph, triangle diagonal and edge stitches for draw and cull,
including shadow passes. An offscreen root without a selected patch keeps
its placement height. Tracks and centimetre-scale surface displacement do
not move trees. Physics retains its camera-independent height samples.

The cooked maximum-height hierarchy accelerates shadow traversal over
terrain and static geometry. With full heightfield shadows enabled, distant
terrain estimates forest transmittance from the painted density, candidate
spacing, prototype bounds, scale range and light elevation. The estimate
fades in across the last cascade. It represents average canopy cover, so
it cannot project individual tree silhouettes.

Full shadows start the sunlight ray inside the receiver's heightfield
cell to catch nearby ridges. On tracked surfaces a second ray takes up
to eight samples between 0.15 and 8.6 metres. It tests the same bumps
and signed track displacement at the receiver and along the ray. This
local shadow fades out between 75 and 112 metres of view depth. The
coarse heightfield march continues out to four kilometres. Each stage
keeps the minimum visibility to avoid counting the same shadow twice.

Before reading the terrain under each tree, the shadow cull shader tests
a whole placement tile against each cascade and reflected view. It pads
the tile rectangle by the largest scaled prototype radius about its pivot
and leaves the vertical extent open. Each plane constrains the range of
possible heights. An empty intersection rejects the tile and zeroes its
indirect commands. Individual trees still use the selected terrain triangle
and their own sphere bounds when the tile survives.

The optional world defaults `ssr`, `ssgi` and `diffuseProbes` respect
startup pins. Requesting SSGI or diffuse probes selects automatic GI when
the lighting source is unpinned. The cooker projects each rendered solar
capture into nine diffuse SH coefficients as well as a specular cubemap.
Distant terrain fades in the diffuse grid from 256 to 512 metres. Near
objects retain live DDGI on ray-query devices. Rebuild captures after
changing canopy, weather or lighting. Each baked package covers one
weather assignment across the route. Switching to another assignment
requires a matching bake.

Use `TOURMALINE_HITCH_LOG=16.67` for the periodic `[WorldLighting]`
line. It records which screen-space passes were added, whether the
terrain SH9 grid was bound and the configured maximum number of
heightfield ray steps. Actual step counts depend on occlusion and
heightfield bounds. Compare `TOURMALINE_TERRAIN_HFSHADOW=near` with
`full` at fixed time of day to isolate the heightfield contribution.
Set `TOURMALINE_SSR=0` or `TOURMALINE_SSGI=0` for separate checks.
The HDR passes preserve emitter hue when limiting bright hits. An
offscreen emitter cannot contribute through these screen-space rays.

For GPU timing, `--bench-passes` extends the timestamp budget from 192 to
1,024 passes. The forest can fill the smaller budget with repeated culls
before the lighting passes run. Sum repeated names per frame and check that
the trace reaches the final composite. Use a separate run without pass
instrumentation for frame pacing.

## Forest descent verification

The rolling demo and the standalone camera use the same packaged assets.
The demo supplies the bodies and the camera choreography. The forest
descent now starts at 16:46 with a 3,890-second day, reaching about
17:41 after 150 seconds. The low sun casts long shadows in the woods.
The dunes and coast have less scattering to keep the horizon visible.
The optional reflection bake renders 23 positions with 10 solar keys each. It captures the terrain,
vegetation, sky and water, excludes the moving actors and transient sprites,
and stores 128-pixel cubemap faces. Clouds retain their captured phase in
reflections even as the live sky animates.

An earlier flight on the RTX 5070 Ti encountered a 411.49 ms first-use
hitch at frame 5186. A temporary experiment compiled the shoreline shader
at load on a repeat with a warmer cache. These historical figures include
both changes. The renderer now uses ordinary pipeline cache lookup on the
first real draw or dispatch, including grass and shoreline effects.

The experiment used 9,000 frames, immediate presentation, the disk pipeline
cache, fixed benchmark exposure, SMAA T2x and bilinear scaling from
2880 by 1620 to 3840 by 2160.

| Metric | Historical preload experiment |
| --- | ---: |
| Mean CPU work | 1.87 ms |
| Mean GPU time | 8.90 ms |
| Mean frame time | 11.48 ms |
| Frame p95 / p99 | 13.95 / 17.37 ms |
| Maximum | 25.34 ms |
| Restart including 56 tiles | 17.19 ms |
| Frames above 16.67 ms | 97 of 9,000 |

Both runs reached the sea with 31 bodies and 453 trunk contacts.
[The earlier TLAS comparison](forest_queue_profile.md) used the original
forest lighting and placement. Its numbers isolate a different change.

### Forest shadow culling with mixed GI

Two cached 9,000-frame App runs on the RTX 5070 Ti followed the same
route through 453 trunk contacts and the splash. Both used the rebaked
23-station weather map, automatic GI, SSR, SSGI, full heightfield shadows,
SMAA T2x and bilinear scaling from 2880 by 1620 to 3840 by 2160.
Each column represents one run without detailed GPU pass instrumentation.

| Metric | Per-tree cull | Tile rejection before per-tree cull |
| --- | ---: | ---: |
| Mean CPU work | 1.96 ms | 1.97 ms |
| Mean GPU time | 10.37 ms | 8.92 ms |
| Mean frame time | 13.81 ms | 12.73 ms |
| Frame p95 / p99 | 17.58 / 21.40 ms | 17.36 / 19.58 ms |
| Maximum | 34.35 ms | 34.72 ms |
| Frames above 16.67 ms | 1,092 | 763 |

Separate fixed-camera runs used `--bench-passes`. For each of 209 retired
frames after the first 29, sum all `PlacementShadowCull` timings before
taking the median. Above the clouds at (-400, 3390, -8500) this went
from 3.62 to 1.40 ms. Below the bank at (-343, 1320, -9950) it went from
4.41 to 2.39 ms. The full volumetric composite including clouds measured
0.21 and 0.20 ms respectively. The separate fog integration pass is
outside those two composite measurements.

### Forest descent with batched tree culling and mapped uploads

Each flight publishes a table of resident tiles. A single compute dispatch
per placement layer processes one workgroup per tile and auxiliary view.
The graph still tracks each tile's inputs, visible indices and indirect
commands. Rejected slices write zero instance counts even when a flight
previously used that slice for a different view.

Two 9,000-frame App runs on the RTX 5070 Ti repeated the route from
`7fd92fdd` with the same ForestSummit package, fixed simulation, cached
pipelines and immediate presentation. Both reached the water with 31
bodies and 406 trunk impacts. Streaming, automatic GI, SSR, SSGI, full
heightfield shadows, 24 contact steps, SMAA T2x and bilinear scaling
from 2880 × 1620 to 3840 × 2160 stayed enabled. Times exclude startup.

| Frame time | Before | Run 1 | Run 2 |
| --- | ---: | ---: | ---: |
| Mean | 13.26 ms | 10.42 ms | 10.48 ms |
| p95 | 18.57 ms | 13.39 ms | 13.36 ms |
| p99 | 20.14 ms | 14.46 ms | 14.47 ms |
| Maximum | 36.33 ms | 16.72 ms | 17.06 ms |
| Frames above 16.67 ms | 1,375 | 1 | 1 |
| Frames at least 33 ms | 7 | 0 | 0 |

The original frame 1977 waited 14.11 ms at the flight fence and then
stalled again while submitting mapped writes. In a separate 670-frame
replay starting at 26 seconds, removing those redundant submissions
alone reduced the maximum from 35.50 to 18.81 ms. Command recording
averaged 0.80 and 0.81 ms over the two full runs. Both remaining misses
were on frame 8941, the restart after splashdown.

Separate GPU timestamp runs measured frames 1820–1984. Mean summed
`PlacementShadowCull` time went from 4.65 ms across 64 dispatches to
0.19 ms in one dispatch. GPU frame p95 there fell from 18.90 to 13.71 ms.
All 8,998 retired frames in a separate full descent executed the eight
SSR passes. Together they averaged 1.25 ms with p95 of 1.53 ms, excluding
planar capture and the shared depth hierarchy.

### Low sun and local terrain shadows

Two more 9,000-frame runs used the same route, GPU and rendering settings
with the afternoon clock, ecotope fog controls, local terrain shadows and
rebaked cubemaps. The larger pack uses `--descent-500` and follows its
own collision trajectory. Both runs reached the sea.

| Measurement | 31 bodies | 500 bodies |
| --- | ---: | ---: |
| Mean frame time | 10.40 ms | 10.88 ms |
| p95 | 13.40 ms | 13.99 ms |
| p99 | 14.63 ms | 14.95 ms |
| Maximum | 16.90 ms | 16.89 ms |
| Mean game update | 0.46 ms | 2.27 ms |
| Mean graph recording | 0.76 ms | 0.79 ms |
| Trunk impacts | 406 | 4,584 |

Both missed 16.67 ms once, on restart. The placement system activated
56 tiles together, taking 6.95 ms and 6.55 ms respectively. The ordinary
run kept the same trunk impact count as the original morning flight.

To check shadow contrast, capture frame 73 with
`TOURMALINE_DESCENT_START=64` and toggle `TOURMALINE_FOG_CSM` for the
forest shafts. Start at 138 seconds and compare `full` and `near` terrain
shadows for the sand ruts. This comparison keeps cascades on. It changes
all heightfield contributions, including fog and distant canopy shading.
