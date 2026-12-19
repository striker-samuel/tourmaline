# Procedural graphs

A `.procedural` file connects producers and renderers through typed ports.
The [alpine graph](../tools/procedurals/alpine.procedural) shares wind inputs
and a brightness parameter between ambient snowfall and moving spindrift.
Its two boxes have different rates, sizes and lifetimes.

## Authoring

Open **View → Node Editor → Procedural → Project assets** to choose a registered
graph. To register a loose `.procedural` file, select it in the project's
Assets browser and click **Edit procedural graph**. Give a new graph a
short name and save it under `content/procedurals`. **Copy GUID** copies
the identity you can paste into a map or pass at startup with
`Editor.exe --project <dir> --scene <scene.tour> --procedural <asset-guid>`.

Keep the `.meta` sidecar with the source when moving or renaming it.
The project database resolves the GUID again on save and checks the
sidecar before replacing a file.

Use **Add → Field**, **Sprites**, **Mesh**, or **Foam** to append a
connected pair. **Add → Node** lists individual nodes. **New graph**
starts a blank asset after you save or discard any pending edits.
Click an output and then an input to wire them. A float wire replaces a pin's literal until disconnected.
A renderer's **source** pin accepts multiple distinct producers. Connect
a producer to more renderers to spawn separate streams with different
looks. Each connection gets its own spawn budget, so two renderers
fed by a 100/s box can emit 200 sprites/s. Select a wire to disconnect it,
or select the renderer to unlink an individual source. Middle drag pans,
the wheel zooms and **Fit** frames visible nodes. See the [Node Editor
guide](node_editor.md) for grouping, sticky notes, plug modes and isolation.

## Live preview

Keep a perspective **Lit** viewport visible. The editor borrows the
editable world and its typed tables directly. Preview needs no scene
pak. **V** toggles quad layout, with Top, Side and Front starting as
unlit positioning views. **Live GPU preview** submits
the current in-memory graph to the viewport's particle simulation,
terrain mesh draws and shoreline pass. No save, recook or map reload is needed. Value edits
change the next update. Launch properties such as initial velocity affect
new particles. Use **Restart** to clear the preview particles immediately.
Rewiring, switching assets and closing the preview retire old preview
particles through the GPU free list. Brush emitters keep their slots.

Under **Test inputs**, drag a named **Shared parameter** to change all
connected branches. **Animate time** advances the graph's time input.
The preview samples the world's wind and height at the camera when
available. Uncheck **Use world wind and height** to force the test values.
Weight, speed, distance and radius are test controls. A simulated body
sits in front of the camera with a velocity to camera right. For a graph
that only outputs wind, **Show tracer sprites** makes the field visible
even without terrain. Preview controls and tracers stay out of the file.

The editor suspends an invalid preview and shows the compiler diagnostic.
The file stores stable node and link IDs, node positions, literal values
and parameter names. Invalid graphs cannot replace a saved asset.

Use GUIDs in `procedurals` on the map for global effects or in a named
asset palette for ecotope effects. The [descent example](cinematic_camera.md)
uses both. The loose island host indexes the source tree rooted at the
map's directory once at load. Only registered graphs are eligible.
`tools/snow_island.py` preserves local edits across renames when regenerating
the default map. With `--zones` it resolves graphs in that map's source tree.
Regenerate filename-based maps or replace their references with project
GUIDs and keep each graph's sidecar alongside it.

## Previewing terrain

In a perspective Lit view choose **View → Terrain preview**. For the snow
island enable the water plane at 29 m and select the source folder that
contains `terrain.meta` and the height and mask PNGs. The initial import
packs the tiles using the cooker's channel resolutions. It reads the
palette, snow line and wind grid from the sibling `zones.json` if present.
The viewport keeps the scene's lighting and exposure. It previews the
open graph in isolation. Use **Binding** to audition a specific palette
slot, or **Whole map** for globally bound graphs.

Open [island_surface](../tools/procedurals/island_surface.procedural)
and change `grassCover`, `bladeScale`, `foamWidth` or `foamGain`.
Use **View → Terrain preview → Frame terrain** to move between these
locations without leaving the editor.

| Location | Target X,Z | Distance | Yaw, pitch in degrees |
| --- | --- | ---: | --- |
| Meadow | -490, -11050 | 12 | 23, -25 |
| Surf | -205, -14179 | 46 | -46, -38 |
| Stones | -205, -14165 | 9 | 65, -21 |

The command-line equivalents are `--terrain-preview <terrain-dir>`
and `--terrain-view <x,z,distance,yaw,pitch>` alongside `--project`,
`--scene` and `--procedural`. Set `TOURMALINE_TERRAIN_WATER=29` for
the island. Terrain source edits require a fresh import. Graph edits
are live. Changes to a saved graph become available to a separate game
on its next map load.

## Data flow

| Producer | Output | Renderer | Behaviour |
| --- | --- | --- | --- |
| CameraBox | particles | GpuSprites | Camera-centred volume. Wraps existing sprites and fades them near the lens and boundary. |
| MotionBox | particles | GpuSprites | Box around the largest moving body. Emitted sprites stay in world space. |
| BodyMotion | sweeps | LocalWind | A map-wide field of up to 32 moving volumes. Drives grass tips and live particles. |
| TerrainScatter | roots | GpuMeshInstances | Stable instances anchored to the current terrain triangles. |
| Shoreline | contours | FoamRibbon | GPU sea-level crossings shared by all ribbon draws. |

The host samples the wind channel, ground height and ecotope blend at
each active source location. The field graph shares the moving box's
inputs. Its settings apply to each body's own velocity and bounding
radius. Water entry removes that source. Motion samples reset at loop
boundaries. On an ecotope binding the host always multiplies emission
rate by the local weight. A motion box stops emitting when no body moves.

- **Inputs** include Time in seconds, GroundHeight in metres, WindX,
  WindZ, WindSpeed and MotionSpeed in m/s, and EcotopeWeight in [0,1].
  Parameter exposes a named scalar with an authored default. Game code
  can call `ProceduralProgram::SetParameter(name, value)` on its instance.
- **Math** includes Add, Subtract, Multiply, Divide, Pow, Min, Max,
  Abs, Sin in radians, Clamp, Lerp and Smoothstep. Division by a value
  within 0.000001 of zero returns zero. Nonfinite results become zero.
  Each destination clamps linked values to its declared range.
- **Box** uses sprites/s, radius in metres, velocity components in m/s,
  cone spread in radians, drag, gravity scale, life plus a random range
  in seconds and local wind response. A response of zero ignores wakes.
- **GpuSprites** controls initial half-size in metres, end size ratio,
  aspect, HDR intensity and RGB tint. Aspect above one stretches the
  billboard along projected velocity. Both styles use the additive pass.
- **BodyMotion** scales the body's radius, adds padding in metres and
  sweeps backwards for the requested seconds, capped at 18 m.
  **LocalWind** scales forward flow, outward lift and grass deflection.
  Overlapping flows saturate smoothly at 16 m/s.

## Surface placement

Scene-level scalar wires resolve once at the camera for surface streams.
For spatial variation the GPU samples each root or ribbon endpoint. The
four producer coefficients weight normalized meadow, heath and wetland
paint and the height-based alpine overlay. The GPU multiplies the blend
by density, coverage and the bound ecotope weight. Use all four coefficients
at one for a single palette binding to avoid applying its weight twice.

The signed suitability, fertility and wind controls use packed mask G,
simulation palette fertility and local wind speed divided by 32 m/s.
Zero ignores an input. One multiplies by the channel, minus one by its
complement. The result controls mesh acceptance or foam opacity. A disabled
stream consumes no draw. The water material's ordinary wave crests remain
independent of the contact ribbons.

**GpuMeshInstances** generates tufts by default. Scale, width, tint,
bend response and an elevation ceiling tune their appearance. The terrain
palette supplies per-ecotope color and blade height. **Use detail mesh**
creates an editable rigid mesh. The [beach stone](../tools/procedurals/beach_stones.procedural)
shows the embedded `mesh.positions` and triangle `mesh.indices` format.
Vertices are local metres within [-1,1] per axis. The compiler accepts
up to 32 nondegenerate triangles, computes flat normals, and expands
the indexed geometry once. All instances in a draw share that table.
This renderer is for small tinted details and uses the terrain material.
It does not load arbitrary scene models or their materials.

**FoamRibbon** controls total strip width in metres, variation, animation
speed, opacity and tint. The GPU computes the contour once and draws each
layer with the same indirect count. Shared endpoints use identical terrain
samples to keep adjacent segments connected.

## Execution and budgets

The compiler validates the typed graph document and lowers up to 128
nodes per asset into an ordered scalar program. The game evaluates the
shared input instructions once per used site per graph. A wind input
connected to several camera boxes is sampled at the camera. The same
node feeding a motion box uses the moving body's location. The host
keeps one row per renderer and producer pair, ordered by renderer ID
then producer ID. Zero-weight branches retain their slots.

A map can bind eight sprite rows, four independent wind layers, four
instanced mesh streams and four foam layers. Terrain streams share up to
1,024 CPU-selected cell batches. Each mesh draw uses a stable prefix of
up to 64 candidates per batch. The CPU never enumerates individual tufts,
stones or shoreline crossings.
Compilation and map loading reject excess routes. The renderer shares
16 emitter slots with demo, brush and transient sources. If there are
too few free slots the editor explains the conflict. The GPU performs
emission, simulation and rendering.

Each active 1,824-byte layer has two arrays of 32 occupancy masks. A sample
intersects its X and Z masks before testing the candidate capsules in
3D. Grass reads a copy in its per-flight terrain allocation. The fixed
particle step uploads its own snapshot alongside the emitter update.
An empty field binds a zero address. The grass roots stay fixed and
ambient wraps do not carry the wake into another part of the box.
