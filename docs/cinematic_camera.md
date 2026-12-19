# Cinematic camera and snow descent

## Run the sample

Build the Ninja Release targets `App`, `Benchmark`, `Import`, `Cook` and `Pak`. The generator
takes a local 40 km Cinder Sound terrain directory and a directory containing
the imported BistroShell model. It copies and
grades the terrain in its own output directory. Keep generated content local.
Use the same inputs without `--descent` and a separate output directory for
the short three-ball snow test.

```powershell
python tools/snow_island.py --terrain $terrain --shell $shell --out out/perf/SnowDescent --descent
python tools/snow_island.py --out out/perf/SnowDescent --play
```

The long run starts near the summit, leaves tracks in the snow
and follows the heightfield to the sea. After 4.5 seconds on the water
it resets the camera, simulation and snow. The camera controls the view
throughout playback. Press **J** to cut between the follow and panoramic
shot sets. The active state, shot time, simulation and tracks survive the
cut. Other scenes retain the viewer's J decal action.

## Rendered reflection probes

The long course requires a GPU to build. The generator first packages
the static world and uses `Benchmark` with `TOURMALINE_PROBE_SWEEP` set
to a capture plan. It renders six 90-degree views at each of 23 locations
for every key in the engine's adaptive solar schedule.
The normal terrain, material, water, sky, shadows and GPU mesh placement
passes run with their runtime visibility and streaming limits. The snow
balls and airborne flakes are absent. Cloud and wave time stays fixed.
Motion blur, depth of field and screen-space reflections are disabled.

**Known limitation.** Reflection probes capture the clouds at a fixed
animation time. Live clouds keep moving during the descent. Blending solar
keys changes the lighting but leaves the cloud positions baked into the
cubemaps. On the chrome ball, reflected clouds can therefore disagree with
the visible sky even at the same solar elevation.

The capture pass reads linear HDR radiance before exposure, bloom and
tone mapping. The generator averages each 512×512 face down to 128×128
and writes the six faces in Vulkan order. The `RCF2` stream stores probes
in route order, with all lighting keys for one probe together. Cook reads
`.cubemanifest.radiance` beside the bound manifest and prefilters eight GGX
levels per key. Pak checks the source hash and embeds the manifest and KTX2s.

`gi::BakeSun` provides the authored view with the clock off, shared night
and horizon keys, separate morning and evening captures at 3°, 12° and
32°, and a shared noon capture at 75°. The player starts at 05:57 and advances a
24-hour day in 280 seconds. Press **Ctrl+T** to see the clock, elevation,
active pair and interpolation percentage. The renderer streams neighboring
keys and interpolates linear radiance with `gi::SolarPair`.

The chrome ball supplies the point of interest for the shared specular
cubemap. Each probe has a 130 m core and fades smoothly to zero at 650 m.
The GPU normalizes the contributions and blends the parallax box with the
same weights. Camera cuts leave that focus in place. Other reflective
objects share this approximation, so it is most accurate near the ball.
Passing `std::nullopt` to `WorldRenderer::SetReflectionProbeFocus` restores
camera selection and the default indoor priority rule.

Rebuild after changing terrain, static geometry, placement or lighting.
The probes reflect the static world at capture time. Moving bodies and
later tracks can only appear through live reflections. The interactive
launcher enables SSR. It traces polished metals down to full-resolution
depth. When live DDGI has a current ray scene, a low-confidence screen
hit on polished metal can also pick up a nearby object hidden from the
camera. This reuses the scene's triangles, compact materials and sun
visibility. It adds no acceleration structure. A miss retains the
prefiltered environment. The featureless chrome sphere keeps its physical
spin but renders with translation alone so spin cannot smear the image.

## Map lighting and ecotopes

The generator writes a version 2 map to `zones.json`. To supply a different
version 2 map, pass `--zones <path>` at generation time. The runtime rejects
unversioned maps. Regenerate those from the terrain and shell. The terrain
pak format and its painted channels are unchanged.

The map defines named `ecotopes`. Each one selects a mask and references
an entry in `assetPalettes`. The loader resolves names at startup. The
placement program, terrain material parameters and ambient emitters then
use numeric indices. For example, the following map fragment binds
windblown snow to the cliff and reduces building density on the dunes.
The procedural references are project GUIDs from the asset sidecars.

```json
{
  "version": 2,
  "procedurals": ["c01a822c6f4040bf981d825cc5e85f4b", "1c3907fed613479394ec4bb679e070f8", "7528f53a347f4e2f856d90d299c56cfd"],
  "ecotopes": {
    "cliff": {"mask":"snow", "assets":"powder", "placementDensity":0},
    "dune": {"mask":"heath", "assets":"strand", "placementDensity":0.32}
  },
  "assetPalettes": {
    "powder": {
      "snowLine":1650,
      "procedurals":["2f97f795ad0444cfaed093c4f3c38f89", "551c32985f59471abc6678e84e065edd"]
    },
    "strand": {"materials":{"ground":"d8ae73,0.68", "grass":"b79b58,0.22"}}
  }
}
```

Each map can assign one ecotope per mask. Heath uses red, wetland uses
blue and meadow fills the remainder. The snow mask blends over those three
from 240 m below the snow line to 380 m above it. Steep slopes shed the
snow material but still receive airborne snow. A zero coverage mask stops
the local weather. The GPU wraps flakes inside a camera-centred box with
the authored half-width in metres. The rate is in flakes per second, size
is the initial half-width in metres and velocity is in metres per second.
The host samples the ground under the camera, so the same settings apply
to player and cinematic cameras. Both boxes share the wind nodes in
`alpine.procedural`. The spindrift box samples the ground under the
largest active body. Both paths avoid per-flake terrain queries.

The generator stages the [procedural graphs](procedural_graphs.md) beside
`zones.json`. Replace inline `particles.snow` with the palette references
above when regenerating an older local course. The world-level motion graph
keeps bending grass after the cliff emitters fade out. The island surface
graph scatters meadow grass and draws contact foam. Beach stones use the
same mesh renderer with a small embedded triangle mesh.

Lowland material entries use the existing packed world palette values
for ground, grass, water, shallows and simulation. The palette overrides
only the supplied entries. The placement program blends the ecotope
density multipliers before spacing and shadow binning. The sample has
one cooked placement prototype, BistroShell. The green suitability mask
and water exclusion still apply. A fog zone references an ecotope by
name. Its `atmosphere` defaults to that same name in `atmospheres`.

The snow island's 5×5 [wind map](world_channels.md#surface-wind) supplies
surface wind for snow, grass and ripples. The generated powder preset sets
horizontal velocity to zero so the wind supplies all lateral drift.

Ocean contact foam uses the `TerrainShoreline` compute pass. It samples the
resident terrain height atlas on a camera-centred 128×128 grid of 8 m
cells. The GPU intersects both triangles in each cell with sea level,
appends endpoints and writes one indexed indirect command for Main. A
flight reserves 524,320 bytes for the command and up to 32,768 segments.
The grid fades to zero by 496 m. Wet sand and ocean wave crests are
separate material effects. Boats, rocks and dynamic objects do not
generate contact ribbons.

The 9×9 `clouds.coverage` grid is an R8 world channel spanning 40 km.
Rows advance in positive Z, columns in positive X. Game code can call
`CloudCoverChannel::Coverage(x, z)` to read the normalized local climate.
The GPU and CPU interpolate the same grid and clamp to its border at sea.
The sample uses cloud sheets at 2,400 and 5,300 m. Each visible sheet
samples the coverage and one repeating RGBA tile. Wind moves the detail.
Depth hides it behind ridges and the nearby mist softens altitude crossings.
The layers have no volume march, terrain shadows or collision.

`atmosphereScale` sets the sea-level reference, observer altitude and
optical distances independently of physics. `daylight` controls the sun,
auto-exposure range, EV bias, bloom and base fog. Ordinary benchmark runs
hold exposure fixed. Set `TOURMALINE_AUTO_EXPOSURE=1` for the interactive
adaptation path. On maps with cloud cover, polished metal outside probe
coverage uses an atmospheric sky estimate, the shared cloud layers and
an approximation of snow bounce. This sky fallback omits buildings
and exact ground contours. The visible sun converts directional
irradiance to radiance using the projected solid angle of the disc.
The water highlight uses the same limit before Fresnel attenuation.

## Change the shots

Edit the generated `Descent.statemachine` and `zones.json` beside the pak,
then restart with `--play`. Rebuilding the demo overwrites both files. The
graph uses the existing state machine editor format. The order of transitions
sets their priority. The camera supplies four floats and one trigger.

| Input | Meaning |
| --- | --- |
| `age` | Seconds since the shot began |
| `speed` | Speed in metres per second |
| `airHeight` | Height above support in metres |
| `remaining` | Horizontal distance along the course axis to the sea in metres |
| `arrived` | Fires once when the last body enters the sea |

In `descent.camera`, set `distanceScale` above 1 to pull back all shots.
It scales the boom, speed pullback and lead. The group framing minimum
still applies. `clearance` sets the camera's ground clearance in metres.

Both `descent.camera.shots` and `descent.camera.panoramic` need an entry
for every state. Set `descent.panoramic` to true to start wide. `offset` is a
three-component vector in metres along the group's right, up and backward
axes. A negative last component places the camera ahead of the subjects.
`endOffset` and `moveSeconds` ease the boom between two positions, then
hold it there. Set `moveSeconds` to zero for a fixed boom. `fovY` is in
degrees, `lead` in metres, `response` in inverse seconds and `speedPullback`
in metres of extra distance per metre per second. `minHold` delays
transitions in seconds. Arrival can interrupt that hold.

The panoramic set uses a screen-space follow rule. The opening camera
starts about 654 m from the pack. Its lower-right anchor leaves the slope
open to the left. The overhead shot puts the pack on the upper third to
show the route below. The nine states retain their existing cuts.

To place the centre of a group on the lower-left third of a shot, add
`"screenFollow": {"anchor": [0.333333, 0.666667], "padding": 0.08}`
to that shot. Coordinates run from zero at the top left to one at the
bottom right. Padding reserves a fraction of each dimension on both
sides. Keep the anchor strictly inside this rectangle. Omitting the rule
selects the usual lead in metres.

## Use from game code

Include `Engine/Camera/cinematic_camera.h`. Keep a validated
`tour::CinematicCameraAsset` alive with one `CinematicShot` per state in
state order. Construct one `tour::CinematicCamera` per view. Call `Update`
once per frame with elapsed seconds, a span of subject bounding spheres,
a `CinematicMotion`, viewport aspect and a function returning surface
height at world X and Z. Apply the returned eye, target and vertical field
of view. Call `NotifyCameraCut()` when the result sets `cut`. `Reset()`
returns to the entry shot. The sample binds these in `app/src/SnowIsland.h`.

For screen-space framing, set the rule on any shot.

```cpp
tour::CinematicShot vista;
vista.offset = {181, 116, 333};
vista.fovY = 55;
vista.screenFollow = tour::ScreenSpaceFollow{{1.f / 3, 2.f / 3}, .08f};
```

The camera smooths heading and samples the line to the group centre for
terrain clearance. With screen follow, it extends the boom until the
group's bounding sphere fits inside the padded frustum, then solves yaw
and pitch after terrain lift. The anchor eases toward centre near vertical
views to avoid rolling the horizon. Individual subjects can occlude each
other. Overhangs and arbitrary meshes require a different collision query.

## Simulation and tick rates

The 27 spheres, two cylinders and two capsules use a guided course.
The launch restraint eases off over ten seconds. Each body moves across
and along the slope relative to the group, with independent vertical motion
and spin. The seeded launch pattern reserves space for every shape.
The rollers follow the cross-slope with their long axes. Contacts exchange
momentum according to mass and restitution in the horizontal plane. The
solver approximates rollers with rounded axles and leaves vertical support
to the heightfield. The presets in
`tools/snow_island.py` pair PBR properties with bounce and snow penetration.
The steel ball has colour and packed occlusion, roughness and metalness maps.
Skin is a warm dielectric sphere with roughness 0.32 and the
[dual-lobe skin shader](skin_dual_lobe.md) enabled for direct lights.
Ember uses an amber emissive material. Violet has a luminous shell and
carries a purple point light with a 36 m range. The snow, meadow and sand
use the same tiled point light visibility as nearby meshes. Live DDGI is
on by default for the snow demo on ray-query hardware. On the descent both
cascades follow the centre of the group, keeping the balls in range during
wide shots. The terrain receives live irradiance and participates in the
probe rays. Each ray walks the resident R16 ground atlas up to the nearest
mesh hit, solving the intersection with each bilinear cell. The first
hit supplies distance moments. Sun visibility and diffuse bounces use
the same ground test. Root masks supply coverage and palette weights,
and the snow line and slope control powder reflectance.

The island's 4096-wide atlas covers 40 km, about 9.8 m per texel.
The tracer omits fine displacement, tracks, water and blades of grass.
It adds no terrain triangles to the BVH. Relocation may lift a probe
by up to 45% of its spacing. Probes still buried publish invalid history.
This path is specific to the live cascades. Fixed-page bakes and the
separate screen-probe GI mode retain their mesh-only tracing.

The Ctrl+T legend distinguishes GPU scene admission and instance updates
from measured triangles. The latest completed main pass reports scene
meshes, terrain including grass and water, and placement including mesh
particles. Shadow maps, depth prepasses and reflections are separate passes.
Triangle counts require hardware query support.

Ctrl+T also shows up to eight GPU passes ranked by total measured time
over the last half-second. Average and P95 use active frames. Repeated
labels add together within a frame. If any timestamp for a label is
unavailable, that frame is missing for the label. Use `--bench-passes`
with `--bench` to print the full ranking, maxima, sample counts and
missing counts after the run. The rows cover render graph passes only.
Queues can overlap, and independent particle and ray-structure submissions
run outside those timestamps. Use frame timings for the overall cost.

Regenerate the demo to change the cooked finishes. The generated
`descent.balls` rows expose shape, radius, half length before caps, lane,
advance, lateral drift and pace in m/s, bounce, mass and sink. Mass is relative to a solid steel sphere
of one metre radius. The chrome ball has five times the worn steel ball's
diameter and 125 times its mass. Mass divided by projected contact area
sets penetration up to the firm bed. Radii range from 0.34 to 7.75 m.

The app has no general per-object tick scheduler. `app/src/TickLod.h` is a
small cadence policy called by the fixed-step simulation. Near balls run at
120 Hz. Pair contacts stay at 120 Hz. Beyond `descent.halfRateDistance`
(85 m by default), vertical support and rotation run at
60 Hz in alternating slots and return to 120 Hz inside 80% of the threshold.
Set the threshold to zero to disable the reduction. The camera anchor and
water entry stay at full rate. Skipped ticks predict the displayed pose.
The next solve consumes the deferred time, including on promotion. A future
scheduler should own rate selection and phase assignment while the ball
solver retains its own integration and presentation rules.

## Terrain and tracks

The long run uses one ground mesh. The generator sculpts swells and
cross-slope ribs directly in the RG16 height tiles. `snowBumpsCm` controls
smaller bumps in both the CPU solver and the terrain vertex shader. The
descent defaults to 48 cm on a 4.6 m pitch. The short demo still defaults
to 18 cm on its independent landing.

Snow crystals are entirely in the terrain pixel shader. Each has a
world-anchored normal, independent of the airborne snow emitter. Two sizes of glints respond
to the sun and camera angle. A bounded Schlick Fresnel term with ice
reflectance of 0.018 favours grazing views. Direct shadow, distance and the pixel footprint
attenuate them. The generator paints a meadow along the lower run and
blends it into dry dunes before the beach. The dry heath weight in red
selects sand and the residual weight after red and blue selects grass.
The red and blue mask samples and the elevation fade drive both terrain
shading and `MountainDescent::Cover`. The CPU reads the nearest mask texel
and terrain vertices interpolate their samples across triangles.

The meadow uses 1.08 m tufts with a fade from 64 to 118 m around the
group. Blades and soil share a patch pattern. The lower dunes turn pale
above a dark, smoother band of wet sand. The generator cuts a cove
between two unequal headlands directly into the 16-bit heights.
Each body splashes when it reaches water over a submerged part of the
beach. The nominal finish distance still cues the coast camera.

Soil noise varies the reach of wet sand along the beach. A vertex shader
finds crossings between the heightfield and sea level and emits
two-triangle strips. Their nominal width is 18 m, varying by up to 37%
along the contour. Two angled wave trains break into patches of foam
that fade out by 496 m from the camera and leave ocean depth intact.

Grass adds rolling resistance and scales rebound to 56% of the ball's
material response. Sand increases resistance, reduces rebound to 9%,
reduces rolling spin and compresses under the load of each shape. These
are sample tuning values. Rolling resistance uses the centre ball's
contact. Landings on soft ground also slow the group by the average
impact loss across the balls. The other responses apply per ball.
The guide keeps a minimum speed of 28 m/s after reaching it so the group
clears the last dunes. Water drag takes over on arrival.

The descent allocates thirteen 192 m square snow fields and nine 256 m
square sand fields along the bends. `SurfaceTessellation::Terrain` stores
these persistent GPU depth grids in world XZ. They have no
separate mesh, material, planar collision or ray geometry. Each contact
produces a swept groove and at most one shoulder stamp per field per
frame. The stamp palette has separate pressure profiles for a sphere,
flat roller and capsule. At a border the stroke touches both grids. The solver samples the
firm bed and accounts for per-ball sink. It does not read back earlier
tracks to compute subsequent contacts.

`SetTerrainDetailFocus` follows the centre ball. Set it to `std::nullopt`
to restore camera-centred detail. The renderer binds nearby compression
buffers for terrain depth, Hi-Z, G-buffer and main shading. Fine vertices
blend from the original terrain triangles to bilinear heightfield samples
plus bump height minus compression. The correction fades out over the
outer part of a 58 m radius on this map. The original stitched boundaries
remain intact. Tracks stay in their fields until reset and are visible
inside this detail region. Distant terrain, planar reflections and
heightfield shadows use the underlying ground. Terrain motion vectors
cover camera movement and do not encode the changing snow depth.

`CameraTests`, `WorldChannelsTests` and `SnowRunTests` cover shot timing,
framing, terrain channel coordinates, cadence changes, the height query,
airborne motion, water entry and reset.
