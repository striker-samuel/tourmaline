# Animation clips and state graphs

Open `Editor --project <directory>` and choose **Animation clips**. The editor
starts in **Project assets** without generating a scene. **Empty scene** is
an explicit scratch document. If a level is already open, use **Workspace**
to switch tools. **Return to scene** resumes the same level. Open **Window**
in any asset workspace to set presentation and the interactive FPS limit.
These settings apply to the editor window across workspaces.

## Inspect imported motion

Choose a clip in the library and then the take in its file. Imported and
standalone `.anim` and `.tourAnim` files share this inspector. Play, pause,
step a frame at the authored rate, set playback speed or enter an exact
time in seconds and press Enter. The ruler works even on takes with no tags.

- Short, medium and tall notches mark individual frames, fives and tens.
  Zoom to see ticks that would otherwise fall inside one pixel.
- Drag to scrub by frame. Hold Shift for subframe timing.
- Scroll over the timeline to zoom around the pointer. Drag with the middle
  button to pan. **Fit** restores the whole take. Playback follows the playhead.
- Choose a joint or morph track to see its key diamonds and sampled curves.
  Click a diamond or use **-Key** and **+Key** to jump to an exact source key.
  The curves follow the same visible range as the ruler. Rotations show
  quaternion components in XYZW order.

The inspector, motion graph and attached prefab use the same timeline
controls. Scrubbing never fires gameplay events or modifies imported keys.

After an external export, choose **Reload**. The inspector
pauses at the same time, clamped to the new duration, and updates the
attached pose. It follows a reordered take only if its name is unique in
both versions. A missing or ambiguous take stops the prefab preview.
Select the intended take and attach it again. If the file is temporarily
missing or invalid, use **Retry loading animation** once export finishes.
Reloading does not rewrite graph bindings or save uncommitted tag text.

Use **New Animation Clip** to create a timed event track without any motion.
[Sound and effect tags](animation_cues.md) are the editable part of a clip.
Click the blue sound markers or green effect markers to pause at a cue.
Click again to cycle through simultaneous tags in the same lane. Use **Save changes to asset** after editing. See the [editor state guide](editor_visual_states.md). These file changes have no scene undo history.

## Author and test a state graph

1. Double-click a `.statemachine` file or choose **State graph** and **New**.
   A new graph starts at `idle`. Save gives it a project identity. Choose a
   fresh path in the project for Save As.
2. Add a state named `run` and a float parameter named `speed`. Connect the
   output on `idle` to the input on `run`. Select the link and choose the
   condition `speed > 0.1`. Arrows show direction. Hover a wire to see its
   condition, or pick a rule from **Transitions by priority**. The first
   matching rule wins, including wildcard rules. Use **Priority up** or
   **Priority down** to reorder. Escape cancels a pending connection.
   A node drag or priority change is one undo step.
3. Select `run`. Single-click a registered animation in the library and
   choose **Bind selected clip...**. Filter takes by name and select a row.
   The picker numbers rows from 1. Hover for track and cue counts.
   **Change take...** reopens the bound file directly, even when the library
   selection has changed. Changing takes preserves speed and loop settings.
   Use **Play once** for one-shots. Enter a speed and press Enter to apply.
4. Choose **Start preview**, set the live value of `speed` above 0.1, then
   click **Tick**. Each tick evaluates one transition using the engine's
   state machine. A green header identifies the current state. The gold
   outline identifies the node selected for editing. Playback advances
   independently. Trigger buttons arm a
   single tick. **Reset** restores entry and defaults. Graph edits, undo
   and redo stop preview. Changes to live inputs never edit defaults.
5. Save with Ctrl+S or **Save**. Saving keeps undo and redo history. The
   asterisk clears when you return to the last saved state. Opening or
   reloading a graph starts fresh history. If the source changed externally, reload
   it or choose a new path. Use **Discard & reload** only to abandon edits.

The optional motion row stores the clip asset GUID, zero-based take index,
loop policy and speed. A state may have no motion. For example, with a
registered clip the graph can contain the following rows.

```text
statemachine 1
state idle
state run
entry idle
param speed float 0
transition idle run speed > 0.1
transition run idle speed <= 0.1
motion run 0123456789abcdef0123456789abcdef 0 loop 1.25
```

The runtime exposes the selected binding through
`StateMachineInstance::CurrentMotion()`. The game owns mapping that GUID to
a deployed clip, starting its animator and choosing any fades. The editor
changes takes immediately.

### After exporting motion again

When you bind a uniquely named take, the editor records the name in a
graph comment alongside its GUID and index. **Refresh takes** reads each
tracked file once and stops preview. It updates reordered indices together
in one undo step, preserving speed and looping. Save the graph before
cooking so the game gets the new indices. Preview refuses to play a tracked
take under a different name. If a name disappears, becomes ambiguous or
has no playable motion, refresh leaves all bindings untouched. Use
**Change take...** for the affected state, then refresh again.

**Bound by index only** marks unnamed or duplicate takes and older bindings
without a recorded name. Inspect these after re-export. Choosing a unique
take in the picker enables tracking, even if the index stays the same.

## Optional skinned preview

In **Project assets**, select a `.tour` containing a compatible skinned
mesh and choose **Edit as prefab world...**. In the clip inspector choose
**Preview on prefab**. The viewport in Animation and State graph only
shows the live pose and viewing controls. Return to Project assets to edit
the prefab source. To preview a graph, enter a state with a motion and
choose **Preview graph on prefab**. The prefab follows the graph timeline.
A state with no motion restores the starting pose. Stop preview to release
the skeleton. Switching takes within a clip file keeps the prefab attached
and moves the playhead to the start of the selected take. Neither path
requires a parent level.

Click an axis tip in the upper right to view the pose from that side.
Click the cube or the projection label to switch between perspective
and orthographic views. Right-click the compass for an isometric view.
These controls also work in free scene cameras and the particle stage.

**Follow motion** tracks the horizontal displacement of the joint center
from its starting pose. This keeps moving characters in view without
changing joint transforms or cancelling vertical motion. Switch it off to
inspect foot placement and travel against the ground. Right-drag to orbit
and use the wheel to zoom.

The preview uses the first skinned page. Joint IDs need to match its
skeleton. There is no automatic retargeting. The preview samples the
selected time directly, without changing the page's attached runtime clip
or its playback clock.

## Measure graph transitions

With an imported Knight project, run

    python tests/editor_animation_replay.py <Editor.exe> <fresh-output-dir> --knight <knight-dir> --round-trips 24

The hidden editor alternates a sparse motion and the complete Knight pose.
Each timing covers an authenticated request to return to the Knight after
the first load. It includes frame scheduling and TCP overhead. Compare runs
with the same display and presentation settings. Use `--present mailbox`
to measure a separate run without strict FIFO pacing. Install Pillow to check
pose images as well as joints.

During playback the editor can reuse the last two parsed animation files
up to 4 MiB each. Every state change checks the registered file's current
bytes. Larger files still play. Stopping preview clears the retained takes.

## Manual verification

- Select a multi-clip `.tourAnim`: all clips and tracks appear, even when
  the file exceeds the generic preview limit.
- Select a malformed animation: the parse error is shown without crashing,
  with a retry control.
- Open a skinned `.tour` in prefab mode, pick an animation clip, and check
  moving poses, looping, speed changes, pause, and scrubbing backwards.
- Stop preview and verify the bind/rest pose returns, with no new prefab
  undo entries or parent-scene edits.
- Select an animation without a prefab open: the inspector provides setup
  guidance instead of attempting to render without a skeleton.
- Select an ordinary text or binary asset: the generic inspector remains
  unchanged.
