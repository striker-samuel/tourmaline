# Procedural graphs

A `.procedural` file connects producers and renderers through typed ports.
The [alpine graph](../tools/procedurals/alpine.procedural) shares wind inputs
and a brightness parameter between ambient snowfall and moving spindrift.
Its two boxes have different rates, sizes and lifetimes.

## Authoring

Open **View → Procedural graph** in the editor, or select a
`.procedural` file in Assets and click **Edit procedural graph**.
To open a graph directly alongside a scene, run
`Editor.exe --project <dir> --scene <scene.tour> --procedural <graph.procedural>`.

Use **New sprites** or **New field** to start with a connected pair.
Add nodes from the dropdown. Click an output and then an input to wire
them. A float wire replaces a pin's literal until disconnected.
A renderer's **source** pin accepts multiple distinct producers. Connect
a producer to more renderers to spawn separate streams with different
looks. Each connection gets its own spawn budget, so two renderers
fed by a 100/s box can emit 200 sprites/s. Select a wire to disconnect it,
or select the renderer to unlink an individual source. Middle drag pans,
the wheel zooms and **Fit** brings all nodes into view.

## Live preview

Keep a perspective **Lit** viewport visible. **Live GPU preview** submits
the current in-memory graph to the viewport's normal particle simulation
and grass draw. No save, recook or map reload is needed. Value edits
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

Place assets beside the map. Add their filenames to `procedurals` on
the map for global effects, or in a named asset palette for ecotope
effects. The [descent example](cinematic_camera.md) uses both.
`tools/snow_island.py` preserves edited sibling assets on default
regeneration. With `--zones`, the specified map's siblings supply the
assets. These are loose source files loaded with the map.

## Data flow

| Producer | Output | Renderer | Behaviour |
| --- | --- | --- | --- |
| CameraBox | particles | GpuSprites | Camera-centred volume. Wraps existing sprites and fades them near the lens and boundary. |
| MotionBox | particles | GpuSprites | Box around the largest moving body. Emitted sprites stay in world space. |
| BodyMotion | sweeps | LocalWind | A map-wide field of up to 32 moving volumes. Drives grass tips and live particles. |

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

## Execution and budgets

The compiler validates the typed graph document and lowers up to 128
nodes per asset into an ordered scalar program. The game evaluates the
shared input instructions once per used site per graph. A wind input
connected to several camera boxes is sampled at the camera. The same
node feeding a motion box uses the moving body's location. The host
keeps one row per renderer and producer pair, ordered by renderer ID
then producer ID. Zero-weight branches retain their slots.

A map can bind eight sprite rows and four independent wind layers.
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
