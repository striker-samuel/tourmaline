# DoubleFloat world positions

The main camera and GPU Scene use split translations for view-relative
culling, rasterization, sorting and motion. The renderer does not require
shader FP64.

## Runtime path

1. The hierarchy supplies `GlobalTransformDouble`. GPU Scene stores the
   translation as a `DoubleFloat3` and the local basis as floats. The
   first-person camera retains a `glm::dvec3` through movement, framing,
   reset and cut detection. Its `getPosition()` is a float compatibility
   accessor.
2. `WorldRenderer` splits that eye once for the frame. The main matrix is
   the jittered projection times the rotation of the view. Construct it
   before incorporating translation. Multiplying an absolute float VP by
   an inverse translation loses the residual before the multiplication.
3. Main-view instance, leaf and meshlet planes come from that relative
   matrix. The LOD selector carries the residual in the spare words at
   offsets 72 and 108 of `WorkSelectPush`. Sorted blends measure distance
   and test LOD spheres in the same relative space. Frozen views and
   light views rebase their own planes.
4. Indexed and mesh shader raster paths subtract high from high and low
   from low before adding the differences. Terrain and procedural vertices
   subtract the same split eye from float anchors. Their authored sites and
   sampled heights still have float resolution.
5. The previous camera retains its own origin, jitter and wind time.
   Reproject static depth with the double difference between the two
   origins. Retain the previous view even on frames without GPU Scene
   mesh draws.

`DoubleFloat3` has 16-byte alignment, 32-byte stride and two float4s at
offsets 0 and 16. Position uses xyz only. `SplitDoubleFloat` clears both
w lanes. A raster origin reuses high.w for wind time.

## API

| CPU: `Engine/Core/double_float.h` | GPU: `engine/shaders/double_float.hlsli` |
|---|---|
| `SplitDoubleFloat(dvec3)` | `DoubleFloat3` layout |
| `JoinDoubleFloat(DoubleFloat3)` | `DoubleFloatRelative(world, origin)` |
| `DoubleFloatRelative(world, origin)` | `DoubleFloatTransformPoint(local, basis, world, origin)` |
| `RelativeFloat(dvec3, dvec3)` | — |
| `RelativeModel(dmat4, dvec3)` | — |
| `SnapRenderOrigin(dvec3, cellMeters=4096)` | — |

## Limits and checks

Split finite world positions within float range on the CPU. The final
relative vector is float32. Resolution falls with distance from the
view, and the split cannot restore data already rounded at import.
Legacy absolute draws, some shadow and auxiliary view setup, lighting,
wind and material coordinates still use world-space floats. Validate
each of these before increasing the supported map size.

`DoubleFloatTests`, `CameraTests` and `GpuSceneValidationTests` cover
split arithmetic, sub-metre camera movement, jitter, frustum planes
and large translated views. For GPU validation, set
`TOURMALINE_BLEND_AUDIT=1` on a scene with sorted transparent meshes
and run for at least 62 frames. The log reports both list lengths and
the number of commands that differ from CPU order. Check that the view
contains visible blends.
