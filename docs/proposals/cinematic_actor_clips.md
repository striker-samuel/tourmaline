# Cinematic actors and clips

**Design proposal.** A sequence casts named roles and schedules operations on
them. The application supplies the clock and the objects. The same sequence
can frame a different group of moving objects on each run.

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

1. [DescentNodes](../../app/src/DescentNodes.h) already parses the camera
   graph and builds shot banks by state name. Keep that mapping in the app.
   An authored shot needs a way to evaluate a selected composition at local
   time without ticking the graph. Extract shared framing math from
   [CinematicCamera](../../engine/include/Engine/Camera/cinematic_camera.h).
2. For Chase, keep one stateful camera per view and playback. Reuse
   [MountainDescent](../../app/src/MountainDescent.h) subject preparation,
   including its handling of outliers. Advance the rig only for elapsed time
   inside Chase. Combine rig cuts and editorial cuts into a single pending
   cut consumed by [ForestDescent](../../app/src/ForestDescent.h) through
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

## Delivery and acceptance tests

Start with a CPU-only player, bindings, markers and exclusive camera clips.
Then integrate the two-shot example as an opt-in Forest Descent mode.
Keep the existing reactive path available without a sequence. Defer source
format, cooking, editor, spawning, pose and audio adapters to follow-ups.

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
