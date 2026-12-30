# World notes and collaborative review

## Author a note

Open a scene and choose **Window > World notes**. Start with **New at
target** to use the current camera target or enter coordinates. **Use pivot**
copies the current gizmo pivot. The note stays at that location if the
object later moves. Choose Lore (blue), Hint (green), Danger (red) or Task
(gold), type a message, then choose **Add note**. To revise one, select its
row, change the text or position and choose **Save changes**. Deletion asks
for confirmation.

The panel saves immediately to a UTF-8 companion file next to the active
tour, for example `harbor.tour.notes`. Keep that file with the source tour
when moving or renaming it. Changing the tour target selects its own note
file. Scene undo and redo only affect scene edits. Save a draft before
switching scenes. An asterisk and a bar mark pending edits. Choose
**Discard draft** to leave the current edit without writing. If the
saved file changes outside the editor, a save stops before replacing
that revision. Copy any draft text you want to keep, discard the edit
and choose **Reload**. Each file supports 256 notes of up to 384 bytes each.
Use one editor process per file. A malformed file disables editing until
you repair it and choose **Reload**.

## Read in the world

Hover the colored symbol or aim the center of the view at it in camera
mode. The closest symbol in screen space opens a framed black dialog at
the bottom center. Long messages scroll automatically. Move away to close.
Markers use world coordinates and stay visible through intervening geometry.
The overlay leaves picking, brushes and camera input available.

**TCP pointers** keeps the last spatial action per connection as a named marker or a distant dot. Each pointer
uses the name in the TCP ownership banner. Read [Editor TCP](editor_tcp.md)
for connection setup, authentication and the one-controller rule. Turning
off either overlay affects only local display.

## Review with a local client

Use `python tools/editor_tcp.py PORT notes SCENE` to read saved notes
and their positions as JSON. It follows UTF-8 chunks and rejects a
revision change mid-read. The controller needs an active session and
project writes to change a note. Both interfaces use the same file and
save immediately. See the [request table](editor_tcp.md#world-notes).

## Share a candidate

Choose **Cook candidate** in **Cook & bake** for a single scene with saved
notes and no pending note edits. A candidate reuses saved lighting.
Run the normal lighting bake first if lighting has changed. A regular
cook rebuilds GI and omits notes. With a normal output of `build/paks/harbor.pak`, the candidate goes
under `build/review-candidates/`. The console reports the destination. Open
the resulting manifest or pak in App as usual. The candidate contains a
snapshot of the saved notes. Recook to share changes. Anyone with the
candidate can read those notes.

**Cook** and ordinary project builds omit the review data. To release,
cook again through the normal workflow. Keep candidate artifacts and
authoring files out of distribution. Verify the release archive has no
`CandidateNotes` entry or `#candidate-notes` path. Renaming a candidate
does not remove its embedded notes. Older viewers may reject a candidate
because its optional pak kind is new.
