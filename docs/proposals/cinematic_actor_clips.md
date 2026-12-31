# Cinematic actors and clips

**Implemented for one camera, one subject group and named motion actors.**
The player supports position and look-at direction alongside camera cuts. A sequence casts named roles and schedules operations on
them. The application supplies the clock and the objects. The same sequence
can frame a different group of moving objects on each run.

## Animated camera lenses

A stationary shot can pull focus after the dolly ends. Give a `CinematicShot`
an optional `lensKeys` track in shot-local seconds. Clip speed and offset
apply to the whole track. Keys must be finite and strictly ordered. The
camera holds the endpoints and eases between keys. Each cut starts a new
track. A shot without keys returns its original field of view and no
lens override.

```cpp
shot.lensKeys = {
    // seconds, vertical FOV, {focus m, sharp half-range m, blur px, EV, shutter scale}
    {0.f, 33.f, {15.f, 1.f, 7.f, .10f, .35f}},
    {2.f, 31.f, {8.35f, .72f, 8.f, .18f, .27f}},
};
```

After applying the pose, call `renderer.SetSceneFovY(frame.fovY)` and
`renderer.SetCinematicLens(frame.lens)` every frame. Pass `std::nullopt`
when the camera is released. Zero radius or shutter scale turns off its
effect. The pass configuration still gates both effects.

In the editor choose **View > Viewport settings > Pick focus**. Click
a surface in Lit view and drag horizontally to adjust maximum blur.
Escape cancels. The ring stays at the original pixel. Sky has no focus
depth. This is a viewport preview and leaves the scene unchanged.
The [active TCP session](../editor_tcp.md) can repeat a pick.

For a custom player, submit `RequestFocus(uv)` in normalized top-left
viewport coordinates and poll `PollFocus(metres)` until it completes.
Consume the reply even after cancellation. A result of zero indicates
a miss. Use `FocusDragRadius(initial, dx / viewportWidth)` to adjust
the radius without resampling the depth.

## Example: Forest Descent

Start with a six-second camera sequence. The pack keeps rolling under the
existing simulation throughout. Times below illustrate the edit and do not
predict when a body will reach the finish.

| Actor | Binding | Access |
| --- | --- | --- |
| Pack | Application supplies current subjects and motion | Read |
| View | Presentation camera for this view | Write camera frame |

| Clip | Actor | Seconds | Operation |
| --- | --- | --- | --- |
| Establish | View | [0, 2) | Sample an authored wide shot framing Pack |
| Chase | View | [2, 6) | Run the existing reactive camera against Pack |

At two seconds, Chase starts with a fresh rig and emits a cut. The rig can
change shots several times inside Chase. At six seconds the application
regains the view. Handing off to a discontinuous gameplay view also emits a
cut. A marker at two seconds could cue an effect independently of the edit.

## Using the camera player

[CameraSequencePlayer](../../engine/include/Engine/Camera/camera_sequence.h)
is a CPU-only host component. It owns a validated copy of the sequence and
one reactive camera. The shot bank must outlive the player. A clip selects
a named shot in that bank or starts a new chase. Only authored shots have
a source offset and rate. They use the same framing, obstruction and
screen-anchor calculations as the chase without ticking its state machine.

```cpp
using Edit = tour::CameraSequence;
Edit opening{6.0, {1, "Pack"}, {2, "View"},
             {{10, 2, 1, 0., 2., Edit::Shot{"wide"}},
              {11, 2, 1, 2., 4., Edit::Chase{}}},
             {{2., 42, false}}};
tour::CameraSequencePlayer player(opening, bank);
auto pack = std::make_shared<tour::SequenceSubjects>();
auto view = std::make_shared<tour::SequenceView>();
pack->members.push_back({{0, 2, 0}, 1});
pack->aspect = 16.f / 9;
view->frame = gameplay;
if (!player.Play({1, 2, pack, view}, terrainHeight))
    throw std::runtime_error("camera role unavailable");
```

Update the group's motion, bounds and aspect before advancing by the
elapsed simulation seconds. Consume `view->frame` and `TakeCut()` once per
presentation. Drain `TakeMarkers()` and `TakeCompletion()` separately.
The output is exclusive until release. Destroying a binding cancels the
sequence on the next evaluation. Stopping or destroying an active player
restores the original frame. Natural exit can restore or release it.

For a chase, `Seek` expects the original sequence of timestamped subject
samples from zero through the target, plus the same terrain function.
It validates timestamps and samples before resetting. The host is
responsible for retaining the correct history. A seek with no history
can directly sample an authored shot with the current group. Seeking to
the end leaves the player in preview until a positive tick or skip.
During a large step, the supplied subject snapshot applies to the whole
interval. Pass the original ticks to reproduce moving subjects. Each
reactive clip is limited to 24 hours to bound synchronous catch-up.

Run `ctest -R '^camera_sequence_tests$'` after building
`CameraSequenceTests`. The external IslandApp example opts in with
`TOURMALINE_FOREST_DESCENT=1` and `TOURMALINE_DESCENT_SEQUENCE=1`.
The engine does not read those switches. The host selects the widest
authored composition, preserves canopy clearance, and advances the camera
every two physics ticks during both playback and simulated seek.

## Moving and aiming actors

Add motion to the edit before constructing the player. A role can replace
a subject center during framing. This example directs the camera to frame
a moving gate in slot zero. A second actor looks toward the gate.

```cpp
using Motion = tour::SequenceMotion;
opening.motion.roles = {{3, "Gate", 0}, {4, "Observer"}};
opening.motion.clips = {
    {21, 3, 1, 2, Motion::Path{{0, 0, 0}, {0, 3, 0}, 2}},
    {22, 4, 0, 6, Motion::LookAt{3}}
};
auto gate = std::make_shared<tour::SequenceActor>();
auto observer = std::make_shared<tour::SequenceActor>();
observer->position = {2, 0, 5};
tour::CameraSequencePlayer staged(opening, bank);
if (!staged.Play({1, 2, pack, view, {{3, gate}, {4, observer}}}, terrainHeight))
    throw std::runtime_error("check actor bindings and channel ownership");
```

Use a free view for this example. The host owns the actor outputs and
applies position and forward direction to its objects each simulation tick.
Only apply channels claimed by the player. Losing an actor cancels the edit
on the next tick, restoring the surviving objects. Objects without position
keys provide fixed anchors captured at play. Supply live unkeyed subjects
through the original subject group. The player never edits that group.

A path samples a straight line in world metres. Its final four fields are
source duration, source offset, rate and an optional loop flag. `TrimLeft`
advances the offset. Moving the clip start keeps the offset unchanged.
The camera samples the resulting centers before framing each chase substep.
Look-at reads only positions, so two roles can face each other. At a
coincident target the player uses the captured direction. Gaps hold
the previous endpoint, even across a skipped clip. Motion channels use
the sequence's Restore or Release policy.

A conflicting write in the edit throws during construction. Roles that
alias the same object at playback are checked again before ownership is
granted. For overlapping bound clips, `ActorError()` identifies the channel
and both IDs. `camera_sequence_tests` exercises these cases and compares
the same chase frame after continuous advancement and history replay.

## Design for additional channels

## Data and ownership

- **SequenceAsset** is immutable. It holds a duration, actor declarations,
  clips, markers and asset dependencies. A proposed `.tourSeq` source could
  be referenced from a `.tour` scene with default bindings. Start with
  in-memory data to test semantics before committing to a file grammar.
- **Actor** is a role with a stable sequence-local ID, a unique author-facing
  name and required capabilities. A binding can supply an existing object,
  a read-only subject group or a virtual output such as View. A later spawn
  binding would create an object owned by the playback instance.
- **SequenceClip** has an ID, actor ID, start, duration, source offset, rate
  and typed payload. A payload declares its reads and writes. Keep
  [tour::Clip](../../engine/include/Engine/Asset/touranim.h) as the skeletal
  animation source. Several sequence clips can reference it with different
  trims.
- **SequencePlayer** belongs to the host. Each instance holds its own clock,
  bindings, captured properties and reactive state. Resolve all required
  bindings before taking control. Use typed generational handles for world
  objects and check them before use. If a target disappears, cancel and
  release surviving bindings. Never redirect writes to a recycled slot.

Bind roles by ID at playback. Display names can change without rewriting
clip references. Keep world handles and app-specific callbacks out of assets.

## Time and channels

Use seconds. Reject non-finite times, non-positive durations or rates,
negative starts or source offsets, and clips outside the sequence.
For a clip active on `[start, start + duration)`, evaluate

```text
sourceTime = sourceOffset + (sequenceTime - start) * rate
```

Clamp to the source range unless looping is explicit. Trimming the left
edge forward by one second advances the source offset by one second times
the rate. Moving the entire clip leaves the offset unchanged.

Each property has one writer at a time. A walk pose, path position and
look-at rotation can run together. Root translation from the walk must be
disabled if the path owns position. Reject overlapping exclusive writes,
including aliases discovered when two roles bind the same target. Report
both clip IDs and the property. Check for cyclic dependencies before play.
Allow shared reads. Evaluate motion before dependent framing.

For the first version, require continuous coverage of the camera channel.
Adjacent shots cut. Later, explicit transitions can blend compatible outputs
with a defined overlap. Independent audio voices can mix. In the editor,
group clips under actors and derive channel rows from their writes.

## Playback contract

| Operation | State and side effects |
| --- | --- |
| Play | Validate, capture controlled properties, sample zero and dispatch zero-time markers once. |
| Advance | Consume a nonnegative host delta. Process crossed boundaries in time order, even if a whole clip falls inside one step. Dispatch markers in (previous, current], breaking ties by declaration order. |
| Pause / resume | Freeze the sequence clock and owned playback. Resume without replaying entry markers. |
| Seek | Reconstruct the target state silently. Set the marker cursor there. A subsequent forward crossing can fire a marker again. |
| Finish | Evaluate final endpoints, dispatch end markers once, apply exit policies and report completion once. |
| Skip | Resolve the same terminal properties, dispatch only remaining markers marked for skip, then complete once. |
| Stop | Cancel, restore captured properties and release bindings without completion events. |

At a shared boundary the incoming clip owns the sample. For properties
marked **Keep**, use the outgoing endpoint if there is no successor and
hold it through gaps. This lets a gate stay open even when a step jumps
past the entire opening clip. **Restore** returns captured values on exit.
**Release** hands the current state to gameplay. Destroy only objects
spawned by this player. Repeated terminal calls are inert. Seeking to the
end is a preview and does not commit completion.

## Integration points

Follow [application-owned world timing](../application_owned_world_timing.md).
The host advances simulation, supplies subject data and consumes the evaluated
frame. Rendering twice at the same simulation time must not advance a clip.

1. IslandApp's `DescentNodes` already parses the camera
   graph and builds shot banks by state name. Keep that mapping in the app.
   An authored shot uses `SampleShot` to evaluate a selected composition at
   local time without ticking the graph. It shares framing math with
   [CinematicCamera](../../engine/include/Engine/Camera/cinematic_camera.h).
2. For Chase, keep one stateful camera per view and playback. Reuse
   `MountainDescent` subject preparation,
   including its handling of outliers. Advance the rig only for elapsed time
   inside Chase. Combine rig cuts and editorial cuts into a single pending
   cut consumed by `ForestDescent` through
   `NotifyCameraCut()`. Preserve the app's canopy correction.
3. An authored shot can sample directly given the subjects at the target.
   A reactive shot depends on earlier headings, state transitions and holds.
   Forest Descent already replays 120 Hz physics and updates its camera every
   two steps during seek. For reproducible preview, replay the same inputs
   and camera update cadence as playback from entry or a complete checkpoint.
   Suppress historical effects. If history is unavailable, report that seek
   is unsupported before changing playback state.
4. For a future pose channel, integrate with
   [World::AdvanceAnimations](../../engine/src/App/world.cpp). The first
   animator writing a shared page claims its pose. Reserve the page before
   normal advancement, sample the sequence pose once and suppress competing
   writes. Reject independent poses on the same page until the runtime can
   render them separately.

## Camera acceptance tests

Source format, cooking, editor, spawning, pose and audio adapters remain follow-ups.

- Bind two players to different groups. Advancing one leaves the other's
  clock and rig unchanged. A missing role fails before capture.
- Step from 1.9 to 2.1 seconds. Chase receives 0.1 seconds, the marker fires
  once and the next presented frame consumes one cut. Repeat at exactly 2.0.
- Compare a continuous run with silent replay to the same tick using identical
  inputs and update cadence. Compare shot name, eye, target and field of view.
- Cross multiple markers in one update, seek backward, skip and stop twice.
  Check marker order, skip filtering, completion count and restored ownership.
- Reject an overlapping camera clip, a gap, a stale binding and aliased
  writers. Verify that adjacent clips are accepted.
