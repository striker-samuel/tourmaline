# Cinder Sound

The placement and navigation examples require the [external sample host](map_nodes.md#which-host-to-use).
Set `$islandHost` to its absolute path. Pass `--workdir` with the original
Tourmaline build directory when replaying relative catalog paths.

Cinder Sound is a 40 × 40 km volcanic archipelago. The southern flank
opens toward an inlet below a broken rim. The main cone encloses a flooded
caldera and a smaller central peak. Low shelves support grass and scattered
Bistro shells. The eroded version reaches 3,768 m above the sea.
The [detailed scene](#sun-shafts-and-the-three-bistros) adds a lit Bistro
to each of the wetland, meadow and heath biomes.

## Rebuild the map

Use the [Bistro shell build](bistro_terrain.md#build-the-pak) through the
Cook step. The example uses its content directory and the standard Ninja
Release build. The generator needs NumPy and Pillow.

```powershell
$root = "out/perf/CinderSound"
$build = "out/build/x64-Release"
python tools/bistro_terrain.py --wm-seed "$root/Seed.png"
```

In World Machine, set a 40 km square extent, a 5,120 m vertical range
and 4,096 × 4,096 resolution. Connect **File Input → Erosion → Height
Output**. Load the seed at full extent, preserve the linear elevation
range and export a 16-bit grayscale PNG with the same row order. The
recipe below uses the height output from the local CinderSound project.
If you move the project, point File Input at the new seed path.

```powershell
$height = "$root/CinderSound Height Output-4096.png"
python tools/bistro_terrain.py --island --wm-height $height --out "$root/terrain"
& "$build/Pak.exe" out/perf/BistroTerrain40/content --tour benchmarks/cinder_sound.tour --schema benchmarks/maps.nodeschema --terrain "$root/terrain" --out-pak "$root/CinderSound.pak"
```

In this shell-only variant, every sample goes directly into one of 16 RG tiles.
The floor is -783 m and the sea is at Y = 29 m. A 40 × 40 grid of 1 km
paint tiles uses the same decoded elevations for grass, shoreline and
building suitability. The generator reads [the zone map](../benchmarks/cinder_sound.tour)
at cook time. Rebuild the tiles and pak after changing ecotope boundaries.
Atmosphere, navigation preview and basalt settings are cooked with the [scene nodes](map_nodes.md).

Omitting `--wm-height` generates the original uneroded island at its
own -512 m floor. The ground cameras below target the eroded export.
Check ground clearance again if you change the erosion settings.

## Sun shafts and the three Bistros

The `env.default` block in [cinder_sound.tour](../benchmarks/cinder_sound.tour)
sets a warm 48,000 lux sun at azimuth 108° and elevation 11.5°. Its light
grazes the ridge above Reed Inlet. The sun color is linear RGB. The
`volSun` multiplier controls how much sunlight the fog scatters.
`volAnisotropy` controls how strongly the glow concentrates toward the sun.
All habitats inherit this light. Repack the scene after changing these
values. Fixed exposure and reduced bloom keep the ridge visible.

For detailed streets, place the cooked `bistro_static.geometry` and its
material, manifest, texture and cook sidecars under
`out/perf/BistroTerrain40/content/models/bistro_static/`. Keep the shell
in the same content root. Run these commands after the World Machine export
using the variables from the previous section.

```powershell
$content = "out/perf/BistroTerrain40/content"
python tools/bistro_terrain.py --island --wm-height $height --out "$root/district" --bistro-tour "$root/CinderSound.tour"
& "$build/Pak.exe" $content --tour "$root/CinderSound.tour" --schema benchmarks/maps.nodeschema --terrain "$root/district" --out-pak "$root/CinderBistros.pak"
```

This variant grades three terraces in a copy of the heightfield. Each has a
flat 85 m half-width and a 55 m transition back to the original ground.
The placement mask excludes scattered shells within 180 m of each centre.
Keep the origin clear for the one shell prototype. The three detailed
blocks share geometry and remain in the entry scene via `source -resident`.
Each has six live point lights under fixtures. The imported static lights
remain bake-only. Regenerate both the tiles and scene after moving a site.

Use the [launch settings below](#explore) with `CinderBistros.pak` and set
`TOURMALINE_AMBIENT=ddgi` and `TOURMALINE_AUTO_EXPOSURE=0`. Set the camera
position and forward vector to one of these pairs.

| View | Camera position | Forward |
| --- | --- | --- |
| Reed Inlet ridge | -2495,36.3,6098 | 0.94,0.07,-0.27 |
| Wetland rooftops | -2780,62,6118 | 0.936,-0.052,-0.334 |
| Wetland market | -2630.74,38.82,6068.48 | -0.947,-0.022,-0.321 |
| Meadow street | -3364,109.86,5374 | -0.735,0.06,0.65 |
| Heath café | -4437,279.8,4785 | 0.15,0.16,-0.99 |

For the ridge comparison, switch `TOURMALINE_TERRAIN_HFSHADOW` between
`full` and `near`. This changes distant shadows on **both** fog and
ground. For the market comparison, switch `TOURMALINE_AMBIENT` between
`ddgi` and `skyibl`. On hardware with ray queries, the camera-following
probes trace the detailed streets. The heightfield and scattered shells
use raster and heightfield shadows and do not enter the ray tracing scene.
The pak contains no baked DDGI pages. `TOURMALINE_DEBUGVIEW=ddgi` shows
irradiance, with magenta for areas outside valid coverage.

The benchmark catalog offers `cinder-sound-sun` and `cinder-sound-bistro`
for the two comparisons. Both use the detailed pak.

## Ecotope atmospheres

Edit `setEnvVolume` in [cinder_sound.tour](../benchmarks/cinder_sound.tour)
and repack. Each region inherits the global look and supplies its own
density and local sky and fog fields. See the [field order](map_nodes.md#authoring-and-validation).

| Profile fields | Meaning |
| --- | --- |
| `density`, `scattering` | Extinction per metre and in-scattering strength |
| `heightBase`, `heightFalloff` | World Y where thinning begins and exponential decay per metre above it |
| `fogColor`, `fogDensity` | Linear RGB tint relative to the global fog color for the march, absolute color and exp2 density for analytic fog |
| `skyColor`, `skyIntensity` | Linear RGB and lux-scale brightness of the sky and ambient light |

The wetland layer stays dense up to Y = 38 m. Above that height its local
extinction halves about every 13 m. Camera position controls the dome and
reflected sky. Each ray segment and surface uses its own world position.
Priority, rotation and the distance outside the volume control the blend.
The sun direction and the integration budget stay global.

## Navigation preview

Set the last numeric field of the TerrainSettings node to 1 and use position `-2445,72,6315` facing
`0,-0.82,-0.57`. The cyan triangles show the dry walkable shore. Gold
lines mark the route and white cylinders mark its endpoints. The orange
rings show the bottom of the ground probes. Set `TOURMALINE_TERRAIN_GRASS=0`
for a clearer view.

The map registers [a CPU navigation channel](world_channels.md#cpu-navigation)
for world 40601. The 64 m patch is centred between the two XZ endpoints.
The preview samples the cooked ground and holes and excludes submerged
points. It has no CPU collision data for the GPU-instanced buildings.
Changing the water level or the island elevation can disconnect the route.
A disconnected path is reported as zero points in the startup log.

## Explore

From the repository root in a fresh PowerShell session, run

```powershell
$env:TOURMALINE_BISTRO_TERRAIN = "1"
$env:TOURMALINE_BISTRO_TERRAIN_SHADOWS = "1"
$env:TOURMALINE_BISTRO_TERRAIN_ZONES = "1"
$env:TOURMALINE_TERRAIN_WATER = "29"
$env:TOURMALINE_TERRAIN_HFSHADOW = "full"
$env:TOURMALINE_AUTO_EXPOSURE = "1"
$env:TOURMALINE_VOLUMETRIC = "1"
$env:TOURMALINE_CAM_POS = "-2400,585,5700"
$env:TOURMALINE_CAM_FWD = "0.37,0.135,-0.918"
Push-Location out/build/x64-Release
try {
    & $islandHost --pak ../../perf/CinderSound/CinderSound.pak
} finally {
    Pop-Location
}
```

| View | Camera position | Forward |
| --- | --- | --- |
| Rim | 2400,5510,2910 | -0.37,-0.69,-0.63 |
| West pasture | -3110,90.04,5420 | 0.78,-0.05,-0.62 |
| Reed inlet | -2495,36.3,6098 | 0.76,-0.1,-0.64 |
| Ember headland | -4644,290.38,4927 | 0.93,-0.09,-0.33 |

Grass is enabled on painted ecotope maps. The shader blends green meadow
blades, copper heath and taller blue-green reeds using the ground paint.
Tufts anchor to the current terrain triangles and fade out by 44 m.
The draw is capped at 65,536 tufts and a 16 KiB batch table per flight.
Blades participate in camera depth, normal and material outputs. They are
static and omitted from shadow casting and planar reflections.

The benchmark catalog includes a 3 km flight and a stationary grass view.
Use `--env TOURMALINE_TERRAIN_GRASS=0` for a grass-off control.

```powershell
python tools/perf_harness.py bench --scenario cinder-sound-flight --exe $islandHost --workdir out/build/x64-Release --repeat 5 --output out/perf/inlet
python tools/perf_harness.py bench --scenario cinder-sound-meadow --exe $islandHost --workdir out/build/x64-Release --repeat 5 --output out/perf/pasture
```
