# Proposal for timed animation tags

Keep animation authoring in the source DCC. Give the person tuning a footfall
or an impact one timeline in the existing Assets inspector. A clip owns an
ordered list of point events. Sound and Effect are typed tags. The game maps
a tag to a sound bank entry or an effect, and chooses the emitter or socket.
No new asset database, graph, curve editor or keyframe editing is required.

## Try a footstep

1. Open **Animation Clips** in Assets and choose the walk clip. Both new
   .anim files and legacy .tourAnim files use the same inspector.
2. Open the matching prefab world and start the clip preview. Drag the seconds
   slider to pause at foot contact. The slider also works without a prefab.
3. Choose Sound, enter foot.left and click **Add and save**. Add an Effect
   named dust.left at the same time. Blue marks sound and orange marks effects.
   The list keeps simultaneous tags individually selectable.
4. Select a row to seek, retime or rename it. **Save changes** and **Delete and
   save** write immediately. **New tag** clears the selection. Reload to pick
   up external edits. These file edits have no scene undo history.

The inspector previews the pose silently. Motion tracks stay read-only.
The text format adds optional statements within each clip, for example

```text
clip -name "walk" -duration 1 -fps 30;
cue 0.25 sound "foot.left";
cue 0.25 effect "dust.left";
```

Time is in seconds from zero through duration inclusive. The loader warns
and skips malformed cues and sorts by time, keeping ties in file order.
The inspector accepts tags up to 255 UTF-8 bytes. Existing untagged clips
need no migration. Project reimport carries tags for surviving animation
GUIDs and rejects a shorter replacement that would strand a tag. Removing
an animation removes its derived file. Back up tags before deleting or
renaming source clips or running a standalone exporter outside this pipeline.

## Consume after each world update

```cpp
for (const auto& cue : animator.TakeCues()) {
    if (cue.kind == tour::CueKind::Sound)
        playSound(cue.tag);
    else
        spawnEffect(cue.tag);
}
```

The two handlers are supplied by the game. Only the entity Animator emits
events. The first positive advance includes zero. Later intervals exclude
their start and include their end. At a loop boundary the end precedes
the next zero. A one-shot stops at its end. During a crossfade only the
incoming layer emits. Each advance retains at most the first 256 hits,
discarding further hits and any unread events from the previous advance.
Pause and zero speed emit nothing. Stop and Play clear pending hits.

## Review checklist

- Reopen a multi-clip asset after editing one clip. Compare the other clip
  and all motion keys byte for byte.
- Reimport a model with a reordered named animation. Verify the cues follow
  the same GUID. Shorten it past the last cue and confirm publication fails.
- Run a looping animator and then crossfade. Confirm each footfall is handled
  once and scrubbing the prefab plays no audio.

Future work could offer project-specific tag pickers and opt-in auditioning
once a game supplies a sound and effect registry.
