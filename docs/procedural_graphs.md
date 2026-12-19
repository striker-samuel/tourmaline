# Procedural graphs

A `.procedural` file pairs one producer with one compatible renderer.
Float links and named parameters control both. The four
[shipped graphs](../tools/procedurals) are examples. The runtime
doesn't switch on their filenames.

## Authoring

Open **View → Procedural graph** in the editor, or select a
`.procedural` file in Assets and click **Edit procedural graph**.
Use **New sprites** or **New field** to start with a connected pair.
Add nodes from the dropdown. Click an output and then an input to wire
them. A wire replaces the input's literal until disconnected. Select a
wire to remove it. Middle drag pans and the wheel zooms.

**Test inputs** evaluates the compiled graph with sample time, wind,
weight, speed and height. This is a numerical preview. Save and reload
the map to see the GPU result. The file stores stable node and link IDs,
node positions, literal values and parameter names. Invalid graphs cannot
replace a saved asset.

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

The compiler uses the engine's typed graph document, checks topology
and lowers at most 128 nodes per asset into an ordered scalar program
with indexed operands. The host evaluates the program once per emitter
per update. No asset parsing, graph traversal or parameter-name lookup
runs per particle. The map can bind eight sprite rows and one motion
field. The renderer shares its existing 16 emitter slots with other
particle systems. The GPU performs emission, simulation and rendering.

The 1,824-byte field has two arrays of 32 occupancy masks. A sample
intersects its X and Z masks before testing the candidate capsules in
3D. Grass reads a copy in its per-flight terrain allocation. The fixed
particle step uploads its own snapshot alongside the emitter update.
An empty field binds a zero address. The grass roots stay fixed and
ambient wraps do not carry the wake into another part of the box.
