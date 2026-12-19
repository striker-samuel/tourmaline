# Cinematic camera and snow descent

## Run the sample

Build the Ninja Release targets `App`, `Import`, `Cook` and `Pak`. The generator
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
throughout playback.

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

```json
{
  "version": 2,
  "ecotopes": {
    "cliff": {"mask":"snow", "assets":"powder", "placementDensity":0},
    "dune": {"mask":"heath", "assets":"strand", "placementDensity":0.32}
  },
  "assetPalettes": {
    "powder": {
      "snowLine":1650,
      "particles":{"snow":{"rate":2150, "radius":25, "size":0.041, "velocity":[3.5,-2.25,-1.35]}}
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
to a player camera and a cinematic camera. No per-flake terrain queries run.

Lowland material entries use the existing packed world palette values
for ground, grass, water, shallows and simulation. The palette overrides
only the supplied entries. The placement program blends the ecotope
density multipliers before spacing and shadow binning. The sample has
one cooked placement prototype, BistroShell. The green suitability mask
and water exclusion still apply. A fog zone references an ecotope by
name. Its `atmosphere` defaults to that same name in `atmospheres`.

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
an approximation of snow bounce. It cannot reflect offscreen buildings
or the exact ground contours.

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
| `arrived` | Fires once as the centre ball enters the sea |

In `descent.camera`, set `distanceScale` above 1 to pull back all shots.
It scales the boom, speed pullback and lead. The group framing minimum
still applies. `clearance` sets the camera's ground clearance in metres.

Each key in `descent.camera.shots` matches a state name. `offset` is a
three-component vector in metres along the group's right, up and backward
axes. A negative last component places the camera ahead of the subjects.
`endOffset` and `moveSeconds` ease the boom between two positions, then
hold it there. Set `moveSeconds` to zero for a fixed boom. `fovY` is in
degrees, `lead` in metres, `response` in inverse seconds and `speedPullback`
in metres of extra distance per metre per second. `minHold` delays
transitions in seconds. Arrival can interrupt that hold.

## Use from game code

Include `Engine/Camera/cinematic_camera.h`. Keep a validated
`tour::CinematicCameraAsset` alive with one `CinematicShot` per state in
state order. Construct one `tour::CinematicCamera` per view. Call `Update`
once per frame with elapsed seconds, a span of subject bounding spheres,
a `CinematicMotion`, viewport aspect and a function returning surface
height at world X and Z. Apply the returned eye, target and vertical field
of view. Call `NotifyCameraCut()` when the result sets `cut`. `Reset()`
returns to the entry shot. The sample binds these in `app/src/SnowIsland.h`.

The camera smooths heading relative to the moving centre, fits the whole
group and spends remaining frame space on lead. It samples the sight line
to the centre for terrain clearance. Individual subjects can occlude each
other. Overhangs and arbitrary meshes require a different collision query.

## Simulation and tick rates

The 24 spheres, two cylinders and two capsules use a guided course.
They share forward progress and follow staggered lanes. The launch
restraint eases off over ten seconds. Each body integrates its own
vertical motion and spin. The rollers follow the cross-slope with their
long axes. There are no body-to-body impulses. The presets in
`tools/snow_island.py` pair PBR properties with bounce and snow penetration.
The steel ball has colour and packed occlusion, roughness and metalness maps.
Regenerate the demo to change the cooked finishes. The generated
`descent.balls` rows expose shape, radius, half length before caps, lane,
advance, bounce, mass and sink. Mass is relative to a solid steel sphere
of one metre radius. The chrome ball has five times the worn steel ball's
diameter and 125 times its mass. Mass divided by projected contact area
sets penetration up to the firm bed. The guided course gives the heavy
ball the same forward speed as the group.

The app has no general per-object tick scheduler. `app/src/TickLod.h` is a
small cadence policy called by the fixed-step simulation. Near balls run at
120 Hz. Beyond `descent.halfRateDistance` (85 m by default), bodies run at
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

Snow crystals stay fixed in world coordinates. Two sizes of glints respond
to the sun and camera angle. A bounded Schlick Fresnel term with ice
reflectance of 0.018 favours grazing views. Direct shadow, distance and the pixel footprint
attenuate them. The generator paints a meadow along the lower run and
blends it into dry dunes before the beach. The dry heath weight in red
selects sand and the residual weight after red and blue selects grass.
The red and blue mask samples and the elevation fade drive both terrain
shading and `MountainDescent::Cover`. The CPU reads the nearest mask texel
and terrain vertices interpolate their samples across triangles.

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
