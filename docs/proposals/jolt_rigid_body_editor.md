# RFC for a Jolt rigid body editor and prefab simulation

**Status** — Proposed for discussion. This document introduces no runtime changes.
New names, simulation policies and tolerances below are design choices for review.

## 1. Decision requested

Extend the existing Physics Body / Collider inspector with viewport handles,
validation and isolated play controls. Build an opt-in, per-world Jolt service
that consumes the same resolved bodies in preview and packaged applications.
Keep authored values separate from simulated poses.

The acceptance scene is a loading dock. Two references to one crate prefab
rest on a static floor. One has a mass override. A kinematic platform lifts a
crate through a sensor. The designer pauses, inspects contacts, resets and
runs the same scene from cooked content. No simulation step dirties the source.

## 2. Current behavior and integration points

- [ScenePhysicsBody](../../engine/include/Engine/Scene/scene_payloads.h)
  holds motion, primitive shape, dimensions, mass, friction, restitution and
  sensor state. The [inspector](../../editor/src/ui/inspector/physics_section.cpp)
  already edits these fields through commands and identifies preview as unavailable.
- The [scene language](../../engine/src/Asset/tour.cpp) supports
  `attachPhysicsBody`, `removePhysicsBody` and `setPhysicsBodyAttr`.
  The [cluster serializer](../../engine/src/Asset/cluster_serializer.cpp)
  writes body rows by cooked node ID. Preserve this path for primitive bodies.
- The [Jolt smoke test](../../tests/test_physics_jolt.cpp) exercises standalone
  simulation. The [migration record](../scene_tables_migration.md) separates
  this foundation from world integration. Add a new integration test alongside it.
- [Prefab sessions](../editor_multiworld_prefab.md) isolate source transforms
  and undo histories. Extend that model to component presence and field edits.

## 3. Goals and release boundary

| Goal | Observable result |
|---|---|
| J1 Author accurately | Add, fit and inspect a collider in metres and undo each gesture. |
| J2 Reuse | Resolve inherited bodies and per-instance changes consistently in both worlds and after cook. |
| J3 Simulate safely | Step, inspect, reset and selectively apply poses without unintended source edits. |
| J4 Ship and diagnose | Run the same construction path in a packaged app, explain invalid bodies and release all resources on unload. |

V1 covers one centered box, sphere or Y-axis capsule per node, static,
kinematic and dynamic motion, sensors and contact events. Defer compound and
mesh colliders, joints, ragdolls, vehicles, character controllers, networking,
continuous recording and arbitrary collider offsets. No gameplay ECS is required.

## 4. Authoring workflow and controls

1. **Add Component > Physics Body** attaches the existing default static box.
   If a body exists, focus its panel. Removing it records the complete previous
   definition. Multi-edit reports mixed values and validates the whole selection
   before committing a single undo group.
2. **Fit to bounds** projects mesh vertices into node-local space, then fits
   an origin-centered primitive. For boxes use per-axis maximum absolute
   coordinates. For spheres use maximum distance from origin. For capsules
   use maximum XZ radius and twice maximum absolute Y as cylinder height.
   Enforce minimum size and show excess space for off-center geometry.
   Missing geometry disables Fit and leaves manual dimensions editable.
3. Draw selectable outlines, motion labels, body origin, sleeping state and
   sensor styling. Drag a box face symmetrically, a sphere radius or capsule
   cap. Show local and effective world dimensions. Shape changes preserve
   inactive fields. Show mass only for dynamic bodies and explain ignored fields.
4. **Simulate** validates a snapshot of the active world. Offer play, pause,
   single tick, reset, stop, gravity display and an optional test impulse on
   a selected dynamic body. Show tick, body counts, active pairs, sleep state,
   velocity and dropped time. Contact overlays distinguish sensors from solids.
5. **Apply Selected Poses** while paused previews local transform changes for
   eligible dynamic nodes. Confirm one undo group, then stop. Ordinary Stop
   discards the entire simulation. Save always serializes authored data.

## 5. Asset types and serialization

| Owner | Contract | Lifetime |
|---|---|---|
| `.tour` node | Existing body commands and local transform | Authored definition |
| Referenced `.tour` | Body plus visual hierarchy, with parent overrides | Reusable prefab |
| Cooked scene inside `.pak` | Existing physics rows remapped to owning nodes | Package content |
| World simulation settings | Proposed application configuration for gravity, tick and capacity, mirrored by preview | Per session |
| Jolt shapes, handles, contacts, velocities and sleep state | Derived from resolved content and simulation | Runtime only |

Example resolved crate data for tests, expressed as a field table. No new
body file, material asset or serialized Jolt object is needed for v1.

| Field | Crate | Interpretation |
|---|---|---|
| motion / shape | 1 / 0 | Dynamic box. Static = 0, kinematic = 2. Sphere = 1, capsule = 2. |
| halfExtents | (0.5, 0.5, 0.5) | One metre per edge at unit scale |
| mass / friction / restitution | 2 / 0.5 / 0 | Kilograms and dimensionless coefficients |
| radius / height | 0.5 / 1 | Retained inactive values in metres |
| sensor | false | Solid response |

Keep authored enum values independent of Jolt ordinals. Map explicitly.
Future reusable physical materials or cooked collision meshes need separate
version and dependency decisions. Never interpret a visual mesh as collision
geometry implicitly.

## 6. Prefab ownership, overrides and undo

Resolve source commands before applying nested reference overrides from inner
to outer. Identify a body by reference chain and stable source node identity.
Use the cooked node mapping only within its loaded world generation. Preserve
explicit values equal to the inherited value until the user chooses Revert.

**Edit Prefab** changes the source world. **Override Here** records only the
selected property in the parent. Removing an inherited body writes an explicit
removal. Reverting that removal restores the resolved definition. If the source
body disappears beneath a field override, mark it orphaned and offer discard
or explicit creation of a local body. Never silently attach a default body.

Coalesce each drag on the owning history. Escape restores its initial value.
Show affected references before applying a change to the definition. Check the
source fingerprint and save atomically before clearing any parent override.
Keep nested reference content read-only until opened in its own session.

Freeze structural edits during simulation. An external revision marks the
snapshot stale and disables Apply until restart. For Apply, derive local poses
from simulated world poses and the final authored parent transforms, preserve
scale and reject stale, locked or non-invertible targets as a group. Write
parent overrides for referenced nodes. Never write velocities or body IDs.

## 7. Interfaces and execution model

Proposed engine-facing C++ contracts. Keep Jolt types private to the adapter.

```cpp
Result<BodyPlan> ResolveBodies(const SceneView&, const PhysicsLimits&);
Result<PhysicsWorld> CreatePhysicsWorld(const BodyPlan&, const PhysicsConfig&);
Result<BodyHandle> AddBody(PhysicsWorld&, NodeKey, const BodyDesc&);
Result<void> SetKinematicTarget(PhysicsWorld&, BodyHandle, Pose);
StepReport StepPhysics(PhysicsWorld&, FixedTick, CommandSpan);
PoseSnapshot ReadPoses(const PhysicsWorld&);
void RemoveBody(PhysicsWorld&, BodyHandle);
```

- Register Jolt types once per process. Each world owns its simulation,
  scratch allocation, job lifetime and body maps. Handles carry world and
  generation. Reject stale or cross-world requests. Stage additions before
  publishing mappings. Roll back partial creation on capacity or shape errors.
- Resolve global translation and normalized rotation. Bake positive scale
  into box half-extents. Require uniform scale for spheres and capsules.
  Pass half the scaled cylindrical height to the capsule constructor. Total
  height equals scaled cylinder height plus two scaled radii. Compute inertia
  for the final shape using the authored dynamic mass.
- Static poses come from authored transforms. Kinematics receive targets
  before each step, using the previous pose when no target arrives. Dynamics
  own simulation poses after initialization. Render from a transient pose
  overlay and propagate visual children once. Do not feed interpolated poses
  back into the solver. Reject body descendants of moving bodies in v1.
- Default to gravity (0, -9.81, 0) m/s² and 60 Hz. Accumulate application time,
  execute at most four ticks per frame, count discarded whole ticks and retain
  the fractional remainder. Pause adds no time. Single Step advances one tick.
  Reset recreates initial poses, velocities, contacts and the accumulator.
- Test pairs when at least one body is dynamic. Sensors report overlap without
  impulses. Keep sensor events separate from scene trigger volumes. Collect
  worker callbacks into bounded queues, merge subcontacts by body pair and
  deliver ordered begin/end events after stepping on the application thread.
  On removal close active pairs once before invalidating handles. Overflow
  marks event delivery incomplete and requires pair resynchronization.

## 8. Cooking, reload and failure handling

Run the same descriptor validator after reference resolution, before writing
cooked rows and before creating bodies from a package. Validate node remapping
and preserve behavior for supported scenes with zero bodies. Leave package
layout unchanged for v1. Reject invalid content with scene path and node ID.

Preview builds a separate simulation from an immutable scene snapshot. The
parent and prefab windows never share a physics world. Construct replacements
away from the active step, publish at a tick boundary and release old bodies
after jobs and event reads finish. On reload failure keep the last valid world
paused with a stale indicator. A failed initial build returns diagnostics and
leaves the editor in authoring mode.

On page unload cancel pending requests
for retired handles, then remove and destroy bodies. Drain jobs before freeing
world resources. Unregister process types only after the last world shuts down.

## 9. Validation and diagnostics

| Check | Required behavior |
|---|---|
| Unsupported enum, duplicate body, missing owner or non-finite scalar | Reject with node, field and supplied value. |
| Active local dimension outside 0.001–10,000 m, dynamic mass outside 0.001–1,000,000 kg | Match inspector limits. Reject invalid serialized input before construction. |
| Friction or restitution outside [0, 1] | Reject with allowed range. Preserve the last accepted value. |
| Shear, reflection, zero scale, unsupported nonuniform scale or moving body ancestor | Highlight offending transform and suggest baking scale or reparenting. |
| Invalid effective shape, exhausted body pool or failed solver update | Stop advancing, identify stage and capacity, retain the last complete pose snapshot. |
| Static or kinematic pair with no dynamic member | Explain filtering in the inspector when diagnosing absent contacts. |

List errors before Play and link each to the owning document and field.
Validate effective dimensions after scaling as well as local input. A preview
impulse must be finite and target a live dynamic body. Never clamp corrupt
package data into an apparently valid simulation.

## 10. Acceptance criteria and evidence

| Gate | Fixture and action | Pass condition |
|---|---|---|
| J1 · Commands | Attach, fit, drag across 30 frames, undo, remove and undo | One undo restores pre-drag dimensions. Undo removal restores every field. |
| J1 · Geometry | Scale a capsule with radius 0.25 m and cylinder 1 m uniformly by 2 | Debug outline and backend bounds both measure 3 m tall within 1 mm. Nonuniform scale fails validation. |
| J2 · Prefab | Set one crate to 5 kg, change source to 3 kg, reload and revert | Resolved masses are 5 and 3 kg, then both 3 kg. No source transform changes. |
| J3 · Drop | Release the unit crate at Y = 3 m above a floor whose top is Y = 0 | After 300 ticks center Y is 0.50 ± 0.02 m and vertical speed is below 0.05 m/s. |
| J3 · Motion | Raise a broad kinematic platform 1 m over 120 ticks with a settled crate | After another 120 ticks the crate has risen 1 ± 0.03 m. Platform arrives within 1 mm. |
| J3 · Sensor | Move a dynamic sphere through a static sensor in zero gravity at 1 m/s with damping disabled | One begin and one end, speed change below 0.001 m/s. Removing mid-overlap ends once. |
| J3 · Isolation | Pause, step, reset, stop, then repeat with Apply on one crate | Step adds one tick. Stop preserves authored bytes and history. Apply adds one undo group and leaves the sibling untouched. |
| J4 · Package | Cook the dock and run from package alone with matching settings | Same resolved body count, dimensions, masses and event sequence. Drop test meets the same tolerance. |
| J4 · Lifetime | Open two worlds, unload and reload 100 times, inject a stale command and force capacity failure | No cross-world motion, no live bodies after teardown, stale handle rejected and no partial publication. |

Extend [scene tests](../../tests/test_scene_tables.cpp) and
[command round trips](../../tests/test_tour.cpp). Add a headless engine/Jolt
fixture and an editor smoke run. Attach cook logs, tick traces, before/after
scene diffs and overlay captures. Compare physical outcomes within tolerances.
A renderer snapshot alone cannot establish solver state or contact order.

## 11. Delivery plan and rollback

1. **Data** — Land descriptor validation, primitive conversion and row parity tests.
2. **Editing** — Add handles, fit, grouped commands and prefab override coverage.
3. **Runtime** — Connect the per-world service, fixed stepping, events and pose overlay.
4. **Release** — Pass all gates, profile step time and memory at documented
   body counts and verify packaged playback and two-window teardown.

Keep simulation opt-in until isolation and package gates pass. Disabling the
service leaves the existing inspector and cooked primitive rows usable. Stop
active previews before rollback and discard transient state.

## 12. Review questions

- Is the requirement for at least one dynamic body per pair sufficient for v1, or do projects require
  kinematic actors to activate static sensors?
- Should gravity and tick settings become persisted project settings before
  release? The proposal uses explicit application configuration and matching
  preview settings to avoid changing existing scene files.
