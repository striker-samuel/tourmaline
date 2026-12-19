# Cinematic camera and snow descent

## Run the sample

Build the Ninja Release targets `App`, `Import`, `Cook` and `Pak`. The generator
takes a local 40 km Cinder Sound terrain directory, a directory containing
the imported BistroShell model and a valley settings file. It copies and
grades the terrain in its own output directory. Keep generated content local.
Use the same inputs without `--descent` and a separate output directory for
the short three-ball snow test.

```powershell
python tools/snow_island.py --terrain $terrain --shell $shell --zones $zones --out out/perf/SnowDescent --descent
python tools/snow_island.py --out out/perf/SnowDescent --play
```

The long run starts near the summit, leaves tracks in the snow
and follows the heightfield to the sea. After 4.5 seconds on the water
it resets the camera, simulation and snow. The camera controls the view
throughout playback.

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
to the sun and camera angle. Direct shadow, distance and the pixel footprint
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
