# Editor TCP

[PR #512](https://github.com/striker-samuel/tourmaline/pull/512) proposed
the read-only v1 protocol. Editor implements it and has a separately
enabled, authenticated v2 for local editing. Both start disabled. Neither
option is saved to a project or preferences.

## Fixed GPU memory tiers and live AA

The editor selects one tier at startup, before loading the project. It uses
the largest device-local heap on the selected Vulkan device. A nominal
16 GiB card can expose slightly less memory to Vulkan, so promotion starts
at 15,872 MiB. Smaller or unknown capacities keep the 8 GB tier, including
12 GB cards. Changes to free memory never resize these pools.

| Tier | Geometry | Texture pool | Texture target | `memory S` profile |
| --- | ---: | ---: | ---: | --- |
| 8 GB | 1536 MiB | 1024 MiB | 896 MiB | `runtime` |
| 16 GB | 3072 MiB | 3072 MiB | 2688 MiB | `editor` |

Leave `TOURMALINE_EDITOR_GPU_PROFILE` unset or set it to `auto` for this
selection. To pin a tier use `8gb` or `16gb`. The previous `runtime` and
`editor` values remain aliases. Explicit per-heap overrides still win.
Use the GPU Memory panel or `memory S` to check the actual limits.

In `view S`, `aa` reports the last recorded live viewport's edge AA mode.
After a mode switch, wait for the viewport to render before reading it.
Values are 0 for off, 1 for MSAA 2x, 2 for SMAA 1x, 3 for SMAA T2x and
4 for MSAA 2x with custom resolve. The authored setting remains editable
in the environment panel. A disabled pass or unavailable custom resolve
can give a different live result. The GPU snapshot for mode 4 includes
`MsaaCustomResolve`.

## Watch an editing session from a second local process

For a review on one machine, use two independent project copies with
matching scene hierarchies. Give each process a separate preferences
directory. Start the author first and wait for `0.pose`. Both output
directories must be new, with existing parents. Use a private, trusted
local directory writable only by the author and spectator.

```powershell
$env:TOURMALINE_EDITOR_PREFS_DIR = "$author/prefs"
Editor --project $author --scene "$author/content/scenes/Demo.tour" --editor-publish "$review/poses"
```

In a second terminal, start the observer.

```powershell
$env:TOURMALINE_EDITOR_PREFS_DIR = "$observer/prefs"
Editor --project $observer --scene "$observer/content/scenes/Demo.tour" --editor-follow "$review/poses" --spectator-captures "$review/frames"
```

The optional capture directory receives a viewport PNG of the initial state
and each change up to 64 images total. A live rendered viewport must be
available to take captures. The spectator waits for each capture before
advancing. Without captures it can simply follow.

Only the author accepts editing gestures. Completed translations, rotations,
scales, grouped transforms and their undo and redo travel through a temporary
local journal. The author can use mouse controls or enable authenticated TCP
actions. The spectator disables interactive input and scene saves and rejects
action mode. It checks the hierarchy fingerprint, sequence, live targets and
all matrices before applying the group. A different scene, an unsupported
edit or malformed data stops sharing. Use a new directory to restart after
a change to topology, materials or terrain. The journal includes no project
assets, camera sync or network service. Close the observer separately when
the review ends.

## Start a session

From the editor build directory, run `Editor --project <dir> --editor-tcp 0`.
Use the port in the flushed stderr line
`TOURMALINE_EDITOR_TCP v1 127.0.0.1 49321` from that process. Zero asks
the OS for an available port. A decimal port from 1 to 65535 requests that
exact port. A conflict fails startup.

One editor hosts a single listener. Only one client at a time can own
the live UI. Background clients use the same port. Locks and event
cursors are local to the editor session.

For actions, pass `--editor-tcp-actions` as well. In PowerShell, generate
a fresh 32-byte key in the parent and share it only with the intended
Editor and client. From the repository root, set `$editor`, `$project`,
`$scene` and `$log` to absolute paths for the executable, project folder,
terrain scene and a new log file. Replace the sample port, scene generation
and node ID with values from that session.

```powershell
$env:TOURMALINE_EDITOR_TCP_TOKEN = python -c "import secrets; print(secrets.token_hex(32))"
$options = '--project "{0}" --scene "{1}" --editor-tcp 0 --editor-tcp-actions' -f $project, $scene
Start-Process -FilePath $editor -WorkingDirectory (Split-Path -Parent $editor) -ArgumentList $options -RedirectStandardError $log
# Use the actual announced port from $log. Read the scene generation from state.
python tools/editor_tcp.py 49321 status
python tools/editor_tcp.py 49321 state
python tools/editor_tcp.py 49321 view 3
python tools/editor_tcp.py 49321 render 3
python tools/editor_tcp.py 49321 terrain 3 -415 -8801
python tools/editor_tcp.py 49321 ecotope 3 0
python tools/editor_tcp.py 49321 select 3 55
python tools/editor_tcp.py 49321 tool 3 sculpt
python tools/editor_tcp.py 49321 stroke 3 .3 .51 .7 .59
python tools/editor_tcp.py 49321 undo 3
Remove-Item Env:TOURMALINE_EDITOR_TCP_TOKEN
```

This is plaintext IPv4 loopback on a trusted machine. Do not forward the
port. Any local process can read v1 status. The key authorizes edits and
queries for the lifetime of that process, including subsequent scenes.
Keep it out of arguments, project files and logs. Editor clears the token
environment variable before launching child tools. Ordinary editor autosave
and save-on-exit apply to TCP edits. Use disposable project copies in tests.

## Active and background work

After authenticating, keep one connection open for the entire block. Use
`v2 state` to obtain the live scene generation S. Run `v2 work` for this
connection's mode and session number plus the current active owner. The
server assigns these numbers. They do not grant access.

The editor also assigns a display name to each connection. The `work`
reply includes `name` and `owner_name` (or `none`). Start and end replies
include `name`. The wire uses percent encoding, such as `Joel_5fh4%20Bot`.
The Python work context decodes the same name shown on the editor pointer
and work lock. The server chooses from 1,056 first names and skips names still
held by connected clients. The suffix stays fixed for one connection and
changes when a name is reused. Keep the whole label in work logs. Labels
are display hints and can recur across server launches. They have no role
in authentication or ownership checks.

The client can append a 16-digit hex preference to `v2 auth TOKEN`.
The Python helper hashes the case-folded client name, hostname and optional
stable session label with BLAKE2s (8 bytes). Set `TOURMALINE_EDITOR_CLIENT`
and `TOURMALINE_EDITOR_SESSION` to distinguish tools on one host. No raw
hostname or login token contributes to the visible suffix. The first valid
login fixes the name. A returning client gets its preferred first name when
free, even after an editor restart. Unlabelled clients rotate through the pool.
Asset changes carry `name` (or `none`) and show it under **From** in the
editor. Brush frame traces include `actor` with spaces replaced by underscores.
The editor keeps display attribution out of cooked scene data.

In the 3D view, a colored, named pointer shows the most recent selection,
hierarchy change, transform, snap, note edit or brush endpoint for up to eight
connections. Names stay at full opacity within 160 m and fade to a colored
dot at 240 m. The dot remains at the last successful action until the scene
changes or another connection reuses its slot.
They do not grant editing rights. Use **Window > World notes > TCP pointers**
to hide them. See [World notes](world_notes.md) for the candidate cook workflow.

| Request | Scope |
| --- | --- |
| `v2 start S active` | Acquire the live editor if the user is idle. Omitting the mode also selects active. Workspace, selection, brush, preview and undo commands act on the visible editor. |
| `v2 start S background` | Bind to the current project without reserving local input or switching windows. The reply includes project generation P and change cursor C. |
| `v2 end` | Release this connection's work. Completed commands retain their usual undo and save behavior. There is no group rollback. |

An active owner blocks competing live edits and local input. A visible
banner gives the user **Escape** to take back control. A disconnect or
15 seconds without an owner action also releases control. Send `v2 state`
to renew an active reservation. Status and `work` do not renew it.
Reconnect after `work_lost`. Nested starts fail with `already_started`.
Single requests remain available when no one owns the editor.

Background work can run alongside an active block. A background block
allows only status, `state`, `work`, `end`, lookups (`asset`, `resolve`),
`changes` and `anim`. For project requests use P in place of S, even when
the user switches tabs. A project change yields `stale_project`. End the
block and verify the new project before starting again.

| Background request body | Result |
| --- | --- |
| `changes P C` | Next saved asset's GUID, kind, source, version, next cursor and latest cursor. Active clients can use `changes S C`. |
| `anim P GUID TAKE` | Source version, current cursor, take and cue counts, duration and FPS. Take and row indices start at zero. |
| `anim P GUID TAKE cue ROW` | Cue time in seconds, kind, encoded tag and truncation flag. |
| `anim P GUID TAKE add VERSION TIME KIND TAG` | Insert a sound or effect cue and return the updated version. |
| `anim P GUID TAKE set ROW VERSION TIME KIND TAG` | Replace a cue. Re-read indices after changing time. |
| `anim P GUID TAKE remove ROW VERSION` | Remove a cue from that take. |

Launch with **both** `--editor-tcp-actions` and `--editor-tcp-project`
to allow the three disk edits. All authenticated clients share this opt-in.
Use `sound` or `effect` and percent-encode a UTF-8 tag of up to 255 bytes.
Only registered project animation files up to 16 MiB are accepted. Writes
reject the selected or playing asset, a running cook, and stale source
versions. Read the version as an opaque decimal string. Each edit saves
independently of world undo. The editor resolves the GUID, then a worker
reads and parses the clip and stages any changes. The editor
rechecks the project, asset path, selection and playback before publishing.
It checks the original bytes again before replacing the file. Avoid
simultaneous external writes during the final check and rename.

### Recent project changes

Use **Assets → Changes** to inspect the last 128 events from this project
session, newest first. Select a row to open the current asset by GUID.
The list records notifications and does not store earlier file contents.
An open animation keeps its timeline and draft after an external save.
Use **Reload** in its inspector when ready to replace the local view.

The editor keeps identity and file metadata in the existing project
database. Clip creation, cue saves, state graph saves, new textures and
fixture bakes publish GUIDs to this in-memory list. The project watcher
also reports settled disk changes to registered graphs and standalone clips with sidecars. It skips generated
animation siblings. Source is one of `editor`, `background` and `watcher`. A
zero version means the change had no available source revision.
The browser briefly highlights the updated asset badge. It invalidates
inactive previews and leaves the selected asset alone. Advance C to
`next` until `next=latest`.
`guid=none` means no event. If `reset=1`, refresh from the registry and
resume from `latest`. Discard old cursors across project opens and editor
restarts. Use a fresh registry query for moves or deletions.

The Python client supports `with client.work(scene, "background") as job`.
Read `job["project"]` and `job["cursor"]` inside the block. The CLI
accepts one command body per line, substitutes the generation values,
and releases work on the first failure or EOF.

```powershell
"asset {project} 0 hero", "changes {project} 0" | python tools/editor_tcp.py 49321 block 3 --mode background
```

### Live sculpt feedback

With the sculpt tool active, `brush S onion 1` enables **Live height changes**
in the viewport and World Map. Set it to 0 to hide the overlay. A complete
`stroke` or `paint` request ends before the next frame, so it leaves no tint.
The response includes `raised` and `lowered` counts of distinct height samples
relative to the start of the stroke. Their sum equals `changed`. A sample that
returns to its starting height counts toward neither direction.

### World resolution

Open World Channels on the current terrain, or select `tool S channels`
and wait for the source to load. `resolution S` returns the square world
extent in metres, source width and pitch, the proposed copy's width and
pitch, and the cooked height width for the current source. `world`,
`height`, `ecotope`, `density`, `coverage` and `nav` are effective divisors
of 1, 2 or 4 per axis. `dirty` includes pending paint and cook changes.
A grid proposal alone leaves the original source clean. Read
`target_metres`, `masks` and `filter` to check the proposed world size,
channel width and resampling method before copying.

Read `resolution S channel 0` and increment the row index up to
`count - 1`. Each reply describes one proposed channel. `id` is a surface
slot (S), painted row (E), table name, or hexadecimal registry ID.
`width` and `cooked` count cells along one side. `tpm` and `cooked_tpm`
are texels per metre. Zero indicates no independent grid. The packing,
precision and name strings use the usual field encoding.

The following operations require an active work block. Replace `S` with the
current scene generation.

| Command | Effect |
| --- | --- |
| `resolution S resize 30000 2048 10240 nearest` | Set the square extent in metres, height width, channel width and filter together. Use `nearest`, `bilinear` or `adaptive`. |
| `resolution S grid 6144` | Select a new width, from 1024 through 8192 in steps of 1024. |
| `resolution S spacing 5` | Select the nearest available metres per sample. Read `pitch` for the actual value. |
| `resolution S preset balanced` | Set the world profile and replace channel overrides. Also accepts `full`, `half` or `quarter`. |
| `resolution S saved` | Restore the saved cook profile and grid proposal. Painted masks are unchanged. |
| `resolution S copy` | With `--editor-tcp-project` enabled, publish a new project terrain and scene. Takes no path argument. |

Copy requires saved shared sources and a changed extent or grid. Poll `resolution S`
until `job=ready`, then query `resolution S assets` for the new terrain
`asset` and `scene_asset` GUIDs. On
`job=error`, see the editor console. Copying continues after the work
block ends. It leaves the active scene and save target in place. See
[terrain grid and channel settings](editor_brush_interactions.md#world-resolution).

### Terrain exchange

Open World Channels and wait for `resolution S` to report a source. Query
`exchange S` for progress. Commands that start jobs require
`--editor-tcp-project` and an active session. Use one job at a time.

1. `exchange S export png` starts a height export. Replace `png` with `tiff`
   for float metres. Append `all` for the four masks and `flip` for reversed Z.
2. Poll until `job=exported`. The output is in
   `.tourmaline/terrain-exchange/<id>` under the project. Edit the maps.
3. `exchange S review` starts a dry run with exact sample comparison.
   For a height PNG edited in Photoshop CS6, use `exchange S review photoshop`
   to preserve samples affected only by its 16-bit rounding. The copy reuses
   that review mode. Wait for `job=reviewed`. Check
   `tiles`, changed height samples in `height` and changed mask channel
   samples in `masks`.
4. `exchange S copy` requires a review with changes. Poll for `job=copied`
   to read `asset` and `scene_asset`. Open the new scene in the editor.

Jobs continue after the work block ends. The console reports details on
`job=error`. Repeat the review after changes. TCP accepts no paths and
cannot import from a folder picked locally. The editor never writes
imported changes to the opened terrain. See [terrain exchange](terrain_bridge.md).

The optional `tests/editor_tcp_replay.py --copy-exchange` check uses a
disposable project. It edits an exported height grid, verifies stale review
rejection and resolves both newly published assets by GUID.

### Viewport layout

In the world workspace, `layout S` reports `layout=single|quad|light`,
`panels=0|1` and the zero-based active viewport. In an active work block,
append `single` or `quad` for the V layout and `focus` or `panels` for
the I shortcut. These settings are independent. Repeating a setting leaves
it unchanged. A drag in progress returns `busy`. Focus uses the full
editor window. Check `view S` for primary viewport dimensions and
`render S` for the settled render target on subsequent frames. Rays
and screen coordinates continue to address the primary viewport.

In quad mode, **View > Limit helpers to main camera** limits orthographic
draws, picks and marquee selection to objects whose bounds intersect the
primary live camera frustum. `layout S helpers-main` selects this mode.
`layout S helpers-all` restores independent clipping (default). The
`helpers` field reports the preference. The filter does not use GPU
occlusion or change the full live renderer. UV and meshlet views are
unaffected. Use independent views for positioning outside the shot.

### Linked game control

Use an authenticated live session. Background work cannot start or affect a
game. The editor must already have been built with the chosen static game.
There is no code loading or filesystem path on this interface.

| Request | Action |
| --- | --- |
| `game S` or `game S status` | Read entry type, queued and active flags, current instance, last entry counts and a percent-encoded message. |
| `game S play I` | Start the document (I = 1) or a loaded occurrence from **Mode > Play scene** (I = 2 + zero-based reference ordinal). The C++ hook accepts only the document. |
| `game S replay I HEX` | Pass a recording to the C entry, including embedded zero bytes. Supply 1–32 bytes as pairs of hex digits. Use the editor's file picker for longer recordings. |
| `game S restart` | Stop the active instance and start it again with no recording. |
| `game S stop` | Cancel a queued start or stop the running game. |

Wait for `pending=0` and check `active` and `message`. A successful enqueue
does not guarantee acceptance by the game. With a game running, other live
editing actions return `busy`. Instance numbers belong to the current document.
Request the current scene generation after a rebind.

### Camera orientation

Use `orient S scene|prefab|particles [command]` in an active session. Omit
the command or use `status` to read the camera. The scene target uses
the active viewport. Animation and state graph previews use `prefab`.

- `right`, `left`, `top`, `bottom`, `front`, `back` and `iso` orbit the pivot.
- `perspective`, `ortho` and `toggle` preserve scale at that pivot.

Replies include `projection`, `yaw` and `elevation` in radians, `distance`
and `half_height` in world units. The half height controls orthographic
scale. The target must be open. A bound scene camera or through-light
view returns `locked_camera`. The commands only change the editor view.

### Live panels

Use `panel S memory show` for the live GPU Memory window. Its meters refresh twice per second.
The independent `memory S` query takes a fresh sample without opening a window.

`memory S uploads` reports the logical capacity of mapped rings across all
producers in bytes. `upload_frame` covers frame uploads and tickets,
`upload_compact` and `upload_large` cover active bulk rings, and
`upload_retiring` covers replaced backings awaiting release. These
are independent atomic samples. Sampling does not wait for GPU work.
Temporary oversized buffers are excluded. Staging may use host memory,
so do not add these totals to device usage. `bulk_initial` and `bulk_limit`
are the per-producer large allocation floor and ceiling. See
[bulk uploads](gpu_scene_update_system.md#bulk-uploads) for the controls.

In the world workspace, query `panel S KEY`. The `open` field matches
the Window menu checkmark. The `visible` field reports the last submitted
frame, so a docked tab can be open and hidden behind another tab. A tab
request can take another frame. Check `pending` and poll for visibility.

An active block can append `show`, `hide`, `detach` or `dock`. Showing
a panel also selects its tab. Detach and dock both open the panel. Wait for
`pending=0 visible=1`, then check `separate=1` for a native window and
`separate=0` for a panel in the main window. An editor without platform
windows returns `windows_unavailable`. A background connection cannot
change or inspect these windows.

Use `panel S notes show` to open the World notes panel.

Use `panel S left hide` or `panel S right hide` to collapse a side without
closing its tabs. Use `show` to restore it. These two groups stay in the
main workspace and cannot be detached. Opening a panel on a collapsed
side reveals it. The `channels` key opens the shared brush Inspector. With
the World Map visible it selects the terrain channel map.

Query `map S` for the map source, current tool, camera follow, center X/Z
in metres, and scale in pixels per metre. After `panel S map show`, wait
for `visible=1`. In an active block, use `map S scene` or `map S channels`
to switch sources, then `map S fit`, `local`, `follow` (toggle), `pan`,
`pin`, `ruler`, `paint` or `clear` (pin and ruler). A queued action reports
`pending=1` until the next map draw. Wait for `terrain=1` before selecting
Paint. These commands affect the UI. To apply a brush to the scene
terrain in world coordinates, use `tool S channels` and `paint S ...`.
The TCP paint path always targets the scene terrain.

The keys are `viewport`, `map`, `channels`, `outliner`, `assets`, `inspector`,
`tools`, `material`, `reference`, `overrides` and `console`. Additional tool
keys include `placement`, `particles`, `stage`, `components`, `paths`, `references`,
`materials`, `probes`, `intersection`, `cook`, `export`, `import` and `options`.
Normalized scene coordinates stay relative to the rendered viewport in
either window.

```powershell
python tools/editor_tcp.py 49321 panel 3 tools
"panel {scene} viewport detach", "panel {scene} viewport" | python tools/editor_tcp.py 49321 block 3
```

Run `tests/editor_animation_replay.py EDITOR NEW_DIRECTORY --work write`
for concurrent clients on disposable clips, then use a different directory
with `--work read` to check the default write restriction. Combine
`--work write` and `--knight DIRECTORY` to repeat against a multi-take copy
of the imported animation. With `TOURMALINE_EDITOR_BRUSH_TRACE=1`, compare
the `tcp` timings for `cmd=anim` and `cmd=anim_finish`. They measure editor
thread work. The time waiting for the worker is part of request latency.

### Place reflection probes

In World, `probe S` reports whether placement is armed, manual pin count,
lift and radius in metres. A selected pin also reports `selected`, its true
world `position` and `influence`. The following actions require an active
work block. Each placement uses the same scene command and recovery file
as the pointer tool. Use `undo S tour` and `redo S tour` for individual pins.

| Action after `probe S` | Result |
| --- | --- |
| `arm` or `off` | Start or finish repeat-click placement in the GI probe panel. Esc finishes. |
| `set LIFT RADIUS` | Set world-up lift (0–100 m) and influence (0.1–5000 m) for new pins. |
| `place U V` | Place above the nearest terrain or retained triangle hit using normalized active viewport coordinates. Bounds are excluded. |
| `camera` | Place at the perspective eye without lift. |

Choose **Create > Place reflection probes** or **View > GI probe viz** in
the editor. A teal stem shows the surface contact and the lifted location.
**Drop at camera** is useful inside rooms. Pins are siblings under the
primary root even when the previous pin is selected. Placement rejects a
second pin within 10 cm or a set larger than the cooker's 64 manual pins.
Automatic placement has a separate budget. Placing a pin does not run a bake.

Use `tests/editor_tcp_replay.py --check-probes` with an island camera facing
terrain to compare three ray contacts with created world positions, test
the camera pin and duplicate guard, and undo the lot.

### Local diffuse pages

Open **View > GI probe viz > DDGI pages** in Lit mode. Set the camera pivot
by clicking the terrain. Use `pages S` to poll progress and `pages S plan`
with the same arguments as `start` to estimate a batch without registering
anything. All other operations require active work.

| Action after `pages S` | Result |
| --- | --- |
| `plan terrain 1 1 solar 16 64` | Preview a 3 × 3 patch of broad pages following the local ground. |
| `plan volumes 0 0 solar 16 256` | Preview every SpatialVolume_DDGI_ box, including upper floors. |
| `plan landscape 1 1 solar 16 256` | Combine local terrain relief with all DDGI boxes in the scene. |
| `start pivot 0 0 solar 16 64` | Add one fine page at the pivot, using adaptive sun samples. |
| `start pins 0 0 fixed 16 64` | Add the unique cells containing reflection pins under a paused sun. |
| `pause` or `resume` | Stop after draining the pending readback, or continue dirty work. |
| `refresh` | Invalidate and rebuild every registered page at its existing schedule. |
| `hour H` | Pause the preview clock at 0 ≤ H < 24 while idle. |
| `export` | Save the complete page set to a new project folder. Requires `--editor-tcp-project`. |

After the area, specify cascade (0 for 2 m, 1 for 4 m, 2 for 16 m,
3 for 192 m), radius (0–4 pages,
always 0 for pins and volumes), solar or fixed, iterations per sun key (1–64), and the
total published pool cap (1–1024 MiB). Each page gets one local weather
profile. The clear, storm and heavy counts sum to the proposed area. The
budget includes existing pools and their unused capacity. A refused batch
queues nothing. A session uses one sun schedule. Changing iterations on
an accepted request invalidates earlier work. See the
[interactive bake guide](ddgi_interactive_baking.md).

### Particle Lab

Use `workspace S particles` to author an effect without a scene. To reopen
a registered source use `openasset S GUID`. Use the latest returned `scene`
after opening, switching, discarding, reloading or replacing the document.

| Command in Particles | Result |
| --- | --- |
| `effect S` | Read the document GUID (`none` for a draft), saved source revision, `dirty` and `external`. |
| `effect S new` | Start an untitled draft. Refuses unsaved edits. |
| `effect S save` | Save in place or register a new `.tourfx`. Rejects a changed source or identity. |
| `effect S copy` | Register a new source under its own GUID and continue editing it. |
| `effect S reload` | Read a saved, clean document again. |
| `effect S discard` | Drop changes and read the disk version, or reset an untitled draft. |

Mutating effect commands require an active work block. Save and copy also
need the server's `--editor-tcp-project` option. Without that option,
draft editing and the GPU preview still work. The ledger reports
`kind=effect`. A clean open document follows external source changes with
the content watcher enabled. A dirty document retains its edits.

Run `python tests/editor_animation_replay.py EDITOR NEW_DIRECTORY --effects write`
for isolated GPU and registry checks, and repeat with a fresh directory
and `--effects read` for the no-write case.

In World, `particle S` addresses the scene's point-source graph. In Particles,
it addresses an independent project effect. Each document keeps its own
selection, transport and edit history. The reply includes counts,
selected node, graph history depth and the last evaluation.
`sprites` and `meshes` count compiled emitter rows, not GPU particles.
`preview=idle` means no current evaluation. Other values are `ready`,
`empty`, `limited` (the 11-row budget) and `failed` (see the lab diagnostic).

- `particle S node [ID]` and `particle S link [ID]` return the first row
  at or above the optional cursor. Follow `next` until zero.
- `particle S param ID FIELD` reads a property. Append its numeric value(s)
  to edit it. Sources use `selector`, heights use `height MIN MAX`, and
  emitters support `rate`, `lifetime`, `speed`, `radius`, `size START END`,
  `color R G B` in 0–1, and `mesh BIN` (-1 for billboard).
- Inside an active block, `particle S add KIND [PEER]` creates a node.
  Kinds are `anchor`, `painted`, `terrain`, `placement`, `height` and `emitter`.
  Omit the peer for an unwired node. For emitters the peer supplies the
  input. Other kinds feed their output to the peer.
- `particle S select ID`, `move ID X Y`, `remove ID`, `connect FROM TO`,
  `disconnect LINK`, `insert LINK` (split with a height filter), `undo`
  and `redo` use the same active lease and handlers as other live edits.
  Prefix each operation with `particle S`. History is local to this graph.

For example, on a fresh scene use these lines inside a CLI `block`.
The original emitter is node 2 and the first new source is node 3.

```text
panel {scene} particles show
view {scene} lit
particle {scene} add terrain 2
particle {scene} add emitter 3
particle {scene} param 4 rate 45
particle {scene} param 4 color 1 0.6 0.25
particle {scene}
```

In Particles, `particle S motion ID` reads an emitter's behavior, kernel
key and settings. Within an active block append `continuous`, `wall`,
`surface`, `skinned` or `fracture` to change the program. The skinned
panel shares the surface controls and bends about a second joint. To edit one parameter
append a field and a number, for example `particle S motion 2 settle 0.7`.
All programs accept `count`, `seed` and `life` (seconds). Wall adds
`radius` (m), `delay` and `settle` (s). Surface adds `offset` (m),
`release` (s) and `limit` (m/s). Fracture adds `strength`. Fields that
do not apply to the current program fail without modifying the graph.
Use the same particle undo and redo commands for these edits.

For a visible preview, `particle S stage status ID` reports the sink's GPU allocation
and capture phase. When `measured=1`, requested, granted, expired and
dropped are GPU counts from `sampled_tick`. The sample age in presentations
is `age_frames`. Counts change at spawn and expiry. A restart clears the
sample until the new generation's flight retires. Ignore zero counts
while `measured=0`.

Use `particle S stage` to query playback, camera, selected solo emitter,
simulation tick and target readiness. Inside an active block append one of
`solo ID`, `graph`, `play`, `pause`, `step`, `restart`, `camera YAW PITCH DISTANCE`
(degrees and metres), or `off`. Use `panel S stage detach` to separate
the preview window. In the Particles workspace the stage follows the
active effect asset. It sits below the asset browser when space permits.
Use **Stats** on compact panels and with multiple mesh emitters. Both
`panel S stage hide` and `panel S stage show` operate on this workspace's
preview. Poll the panel until `pending=0` before checking visibility.

With the window visible, `particle S stage pixels`
synchronously summarizes the last rendered 512×320 image. The reply
includes RGB statistics and an FNV hash for repeatable pause checks.
A hidden or stale target returns `stage_unavailable`. Stage commands never
change graph history or playback in the main view.

The optional Highlands replay flag `--check-particles` exercises editing,
undo, rejected wires, filtering, row limits and isolated preview pixels.
Combine with `--check-windows` for a detached lab.

## World notes

The authenticated controller operates on the open scene. S is its generation,
R is the revision from `notes S`, and I is a zero-based row in that revision.
An active block plus `--editor-tcp-project` is required for writes. Background
clients cannot access scene notes. The commands below omit the `v2` prefix.

| Request | Result |
| --- | --- |
| `notes S` | Read `rev`, `total`, `dirty` and `conflict`. |
| `notes S get R I [OFFSET]` | Read `kind`, `xyz` and percent-encoded `text`. Start at byte zero. Repeat with the returned `next` byte offset until it is zero. |
| `notes S add R KIND X Y Z TEXT` | Append a note and return the new revision. |
| `notes S edit R I KIND X Y Z TEXT` | Replace one note and return the new revision. |
| `notes S delete R I` | Delete the note immediately. Following rows shift down by one. |

KIND is `lore`, `hint`, `danger` or `task`. X, Y and Z are world coordinates.
Percent-encode the UTF-8 message as one field. Use `%20` for space, `%0A`
for a line break and `%25` for percent. The limit is 384 decoded bytes
and 1,408 bytes per authenticated request. Replies stay within 256 bytes.
For example, after `notes 4` reports `rev=3`, an active controller can send
`notes 4 add 3 hint 2 4 -8 West%20gate`.

Use `python tools/editor_tcp.py PORT notes S` to inspect the whole list.
The save handler refuses to overwrite a local draft (`notes_draft`) or
a changed companion file (`notes_changed`). Resolve these in the panel.
After `stale_notes`, read the list again and confirm the intended row
before retrying. Revisions apply only to the current editor process.

## Requests

Send one ASCII line with LF or CRLF. Use single spaces. Each connection
receives ordered replies of at most 256 bytes. Requests are limited to
128 bytes before LF, counting CR. Once authenticated, the client can send
up to 4096 bytes for one `v2 paint` or `v2 stroke` request and 448 bytes
for `v2 brush S preset NAME` with a percent-encoded name. The encoded
`v2 asset S CURSOR text TERM` form allows 256 bytes. The authenticated
`v2 anim` form allows 896 bytes. Exceeding the
applicable limit closes the connection. In v1, only
`v1 ping` and `v1 editor.status` succeed.

```text
v1 ok pong
v1 ok sample=82 age_ms=5 tour_dirty=1 selected_nodes=2
```

Status reads the last completed frame publication. It can return
`v1 error not_ready` before the first. Ping can still reply if a modal
dialog stalls frames. Compare the sample sequence within a single process.
The dirty bit covers the tour, and the count covers node selections.

Send `v2 auth <64 lowercase hex digits> [16-digit hex preference]` once per connection and require
`v2 ok authenticated`. A failed attempt clears authorization. Prefix each
command below with `v2 `. Get the current generation from `state` before
editing. In the tables, `S` is this generation and `N` is a node ID.
A scene replacement invalidates earlier generations. Node IDs are
live editor slots and can change on structural edits.

| Command | Behavior |
| --- | --- |
| `state` | Read scene generation, selection, active Inspector page, tool, tour undo and redo depths, edited height entries, active scatter stamps, dirty masks and tour dirty bit. |
| `select S world` | Select the Outliner's global World settings. Returns `inspector=world`, `primary=none` and zero selected nodes. |
| `select S N`, `toggle S N`, `range S N`, `clear S` | Use Outliner selection handlers. Range needs a visible anchor and target in the completed Outliner order. |
| `tool S NAME` | Activate select, sculpt, scatter or channels with current settings. Scatter can initialize a graph as it does in the UI. |
| `brush S` | Read the live settings for Sculpt, Scatter or World Channels. |
| `brush S history` | Read World Channels undo and redo depths, snapshot sizes and Restore storage. |
| `brush S SETTING VALUE` | Change one live setting and return the updated brush. See the table below for units and bounds. |
| `stroke S U0 V0 U1 V1` | Press then release on the primary landscape viewport. Coordinates start at the top left and lie in [0,1). Both hits must land on terrain. |
| `footprint S TYPE X Z PRESSURE` | Predict one Sculpt or World Channels dab using the active tip. Leaves terrain, brush and history untouched. |
| `paint S X0 Z0 X1 Z1` | Apply two map contacts in world metres. Identical endpoints give a single dab. |
| `undo S`, `redo S` | Follow editor focus and the active tool. Scatter and channel histories are separate from tour history. |

### Prefab overrides

Use an authenticated **active** work block. The one-shot `prefab` CLI
opens this block for you. Use the same connection in a block for a
sequence that depends on a row number. `I` is the zero-based reference
index from `reference S`. Rows and source layers start at **1**. Layer 1
is the directly referenced file. Larger layer numbers walk towards its
base. An inherited-from layer of 0 identifies an imported value.

| Operation | Result |
|---|---|
| `prefab S I` | Inspect an occurrence. Local rows come first. Returns counts for layers, property rows and local edits. |
| `prefab S I row N` | Read a property, source-local node, value, inheritance layer and local flag. |
| `prefab S I layer L` | Identify a source layer by file name. |
| `prefab S I revert N` | Remove the local property from this instance. Use `all` in place of N for every local property. |
| `prefab S I apply L N` | Write one local property or `all` to an existing layer. Requires `--editor-tcp-project`. |
| `prefab S I variant NAME N` | Create a new layer containing row N, `all` or `empty` and relink only this instance. Requires `--editor-tcp-project`. |

Writes return the pre-change description with `pending=1`. Poll `state`
until the scene token changes, then read the occurrence again. Never reuse
row numbers across edits or reloads. A successful rebind resets undo history
and leaves the parent unsaved. Source writes take effect immediately.
See [the editor workflow](editor_prefab_overrides.md) for supported fields,
name restrictions and save semantics.

### Project workspaces and animation

Omit `--scene` for asset editing. The same v2 opt-in and authentication apply.
`state` returns the generation even without a world. Use the new `scene` value
returned after each workspace, asset or prefab change. A command carrying the previous value
fails with `stale_scene`. World tools are unavailable outside the scene
workspace. `asset` and `resolve` remain available in all workspaces.

| Command | Behavior |
| --- | --- |
| `theme S [graphite/light/midnight/evergreen]` | Inspect or change the editor palette. Returns the selected theme and the loaded and expected SVG counts. The next frame adopts the colors. The editor saves the preference on exit. Available without a world. |
| `workspace S [assets/animation/graph/particles/world]` | Return or change workspace. Reports the open world, selected GUID and graph dirtiness. Both full-editor and side-by-side prefab sessions report `prefab=1`. World requires an open scene. |
| `openasset S GUID` | Select a registered project file. Clips open Animation, state machines open Graph and effects open Particles. |
| `openprefab S GUID` | Request an existing project `.tour` as a separate preview at the next frame boundary. Check `workspace` for completion. |
| `clip S`, `clip S select INDEX` | Inspect the clock, track and cue counts or select a zero-based take. Graph preview owns its take. |
| `clip S reload` | Reread the selected animation from disk, including the attached pose. Use the returned scene generation for subsequent actions. A failed reload detaches the pose and returns `reload_failed`. This command takes no path and cannot reload graph bindings. |
| `clip S play`, `pause`, `next`, `prev`, `seek SECONDS` | Play or pause the active clip. Stepping and seeking pause. |
| `clip S track INDEX`, `prevkey`, `nextkey` | Select a channel, or pause on its previous or next source key. Joint channels come first, followed by morphs. The clock reports `tracks`, `morphs` and zero-based `track` (-1 for none). `no_key` leaves the clock unchanged. |
| `clip S range START END`, `clip S fit` | Zoom the ruler and curves to an interval in seconds, or fit the complete take. Read back `begin` and `end`. The minimum span is one frame or the entire take if shorter. Pause first to keep a range away from the playhead. |
| `clip S loop 0/1`, `clip S rate FACTOR` | Set preview loop and speed (0.05 to 4). |
| `clip S cue INDEX` | Pause at the exact marker and return kind, time and percent-encoded tag. Check `truncated` before using a long tag. Editing and saving can invalidate S. Use the returned scene for the next command. |
| `clip S add sound NAME`, `clip S set INDEX effect NAME`, `clip S remove INDEX` | Edit the inspected take at the playhead. Both commands with names accept sound or effect and a percent-encoded name. Sound gets `st_`, effect gets `et_`. Read `dirty` and the new sorted count. |
| `clip S save`, `clip S discard` | Save all pending takes in the active asset with project writes enabled, or explicitly discard and reload. Plain reload refuses dirty assets. Background `anim` uses exact stored tag names and refuses files with pending editor edits. |
| `clip S follow 0/1` | Toggle horizontal camera tracking for the prefab. The clip and graph share this preview preference. |
| `clip S prefab 0/1`, `clip S joint INDEX` | Detach or attach the selected motion to a skinned preview. Query its page-local transform by node index, with basis columns x, y, z and origin o. |
| `machine S state NAME`, `machine S param NAME TYPE` | Add a state or a parameter to the open graph. Types are bool, int, float and trigger. |
| `machine S connect FROM TO PARAM [OP VALUE]` | Append a transition. Use `*` for any source. Omit the condition for triggers. Defaults are true for bool and greater than zero for numbers. |
| `machine S move NAME X Y` | Move a state or the wildcard to absolute canvas coordinates. The entire edit is one undo step. |
| `machine S`, `machine S reset`, `machine S tick`, `machine S stop` | Inspect, enter the initial state, evaluate one step or end preview. An inactive machine reports `active=-`. |
| `machine S set NAME VALUE` | Set a live input. Use 0 or 1 for booleans and 1 to fire a trigger. |
| `machine S transition INDEX` | Select a transition and read its percent-encoded label in evaluation order. The index is zero-based. The visible priority number starts at 1. |
| `machine S priority INDEX DESTINATION` | Move a transition to a zero-based position in one undo step. Other transitions retain their relative order. The response includes the new index and label. |
| `machine S refresh` | Stop preview and match uniquely named graph takes after a source re-export. Index repairs are one undo step. Missing, ambiguous or unplayable matches return `refresh_failed` and leave all bindings unchanged. |
| `machine S take GUID INDEX` | Read a registered animation's zero-based take without switching views. Reports total count, percent-encoded name, duration in seconds, playback FPS, motion and morph track count, cue count and playability. Check `truncated` for long names. |
| `machine S bind STATE GUID INDEX loop/once SPEED`, `machine S unbind STATE` | Edit one state's motion using a registered clip and positive playback speed up to 100. Choose one of the two loop policies. |
| `machine S undo`, `machine S redo` | Use graph history independently of the scene. Save graph edits in the editor. |

For example, after opening a graph with an `idle` state, these actions add
a second state and test the transition. Substitute the current generation
for `S`. Quote comparison operators and the wildcard in a shell.

```text
machine S state jog
machine S param speed float
machine S connect idle jog speed > 0.1
machine S reset
machine S set speed 1
machine S tick
```

Graph responses include `states`, `params` and `transitions` counts. A bool
condition accepts `==` or `!=` with 0 or 1. Numeric comparisons also support
`<`, `<=`, `>` and `>=`. Saving still requires the editor.

For a GPU-backed loopback check run
`python tests/editor_animation_replay.py <Editor> <fresh-output-directory>`.
The test creates its own two-clip project and verifies that playback and
binding edits leave the source files untouched. Optional `--knight <directory>`
uses a private copy of the imported Knight fixture to check joint motion,
backwards seeking and pose restoration. When Pillow is installed, this also
compares the settled clip and graph images for the same pose. See the [animation workspace](editor_animation_preview.md).

### Brush controls

| Active tool | Settings |
| --- | --- |
| Sculpt | `radius` (0.5–256 m), `strength` (0.01–64), `spacing` (0.05–2 radii), `fit` and `onion` (0 or 1). Reports full-pressure `effective` radius, sample `pitch` and height `quantum` in metres. `limited=1` indicates capped fitting. |
| Scatter | Same radius and spacing ranges as Sculpt. `strength` is opacity (0.01–1). |
| Channels | `radius` in metres from the reported `pitch` to `max_radius`, `flow` (0.01–1), `hardness` (0–1) and `spacing` (0.05–0.9 radii). |

### Presets and pen controls

Each tool keeps its own tip and pressure switches. The World Map and 3D
viewport share those settings. For example, to sculpt a pressure-sensitive
line with a constant radius, run these commands after authentication.

```powershell
python tools/editor_tcp.py 49321 tool 3 sculpt
python tools/editor_tcp.py 49321 brush 3 presets
python tools/editor_tcp.py 49321 brush 3 preset "Clay Buildup"
python tools/editor_tcp.py 49321 brush 3 pressure 1 0
python tools/editor_tcp.py 49321 brush 3 profile bell
python tools/editor_tcp.py 49321 brush 3 alpha chisel
python tools/editor_tcp.py 49321 brush 3 orientation 0 96
python tools/editor_tcp.py 49321 brush 3 focus .29
python tools/editor_tcp.py 49321 brush 3 depth 8.75 0
python tools/editor_tcp.py 49321 brush 3 tip
python tools/editor_tcp.py 49321 paint 3 --path -415 -8801 1 -401 -8791 .45 -390 -8810 .8 -375 -8801 .25
```

| Request | Result |
| --- | --- |
| `brush S presets [CURSOR]` | Start at zero and follow `next` until zero. Read one display name per reply in picker order. Check `total` for an empty list and skip names with `truncated=1`. Restart after editing preset files. |
| `brush S preset NAME` | Load an exact name from the active tool's picker. The CLI handles UTF-8 percent encoding, so `Clay Buildup` becomes `Clay%20Buildup` on the wire. Maximum 127 decoded bytes. |
| `brush S gesture MODE` | Choose the Sculpt or Scatter gesture for both `stroke` and `paint`. Use `freehand` to follow every contact, `dot` or `drag_dot` to stamp the first or last position, `line` to connect the endpoints, or `drag_size` and `drag_force` to control a stamp from the drag distance. The setting lasts for the session, separately per tool. |
| `brush S tip` | Read the tool operation, gesture, profile, alpha, pressure switches, follow and invert switches, texture presence, focus, angle in degrees, half-depth and imbed in metres. |
| `brush S pressure STRENGTH RADIUS` | Set both switches independently with 0 or 1. |
| `brush S profile NAME` | Choose `smooth`, `bell`, `plateau`, `crease` or `linear`. |
| `brush S alpha NAME` | Choose `off`, `square` or `chisel`. This replaces any imported alpha and clears inversion. Load an image alpha through a saved preset. |
| `brush S orientation FOLLOW DEGREES` | Follow the stroke direction (1) or keep a fixed orientation (0). Apply a rotation of -180 to 180 degrees from world +X toward +Z or relative to the stroke direction. Requires a local alpha or a rake. |
| `brush S invert FLAG` | Reverse the local alpha with 1 or restore it with 0. Requires an alpha. |
| `brush S focus SHIFT` | Adjust the profile between -0.95 and 0.95. Negative values concentrate it near the center. |
| `brush S depth HALF IMBED` | Restrict Sculpt or World Channels to a band around the dab center. Half-depth is 0.01 to 4096 m, or 0 to disable. Positive imbed moves the band down, with a range of -4096 to 4096 m. |
| `brush S reset_tip` | Restore the default profile and clear masks, texture and rotation settings. Retain the operation, radius, strength, spacing and pressure switches. |

The setters return the current tip. Use `brush S` separately to read
radius, strength or flow and spacing. Local presets override shipped
presets of the same kind and name. An unknown name or invalid palette
row leaves the brush unchanged. Loading a Scatter preset can also change
density, scale and spacing on the active graph. Those changes make a
separate Scatter undo entry before the next gesture.

### World Channels

Use `brush S layer density`, `brush S layer coverage` or `brush S layer ecotope`
for **Paint only**. This changes the live weights to isolate the requested
channel. A weighted brush reports `layer=mix`. Read `brush S inputs` before
isolating a layer so you can restore its weights. In Paint mode,
`brush S target 0.8` sets the
scalar input for the selected density or coverage operation. Ecotope
palette rows use the controls below. Coverage below 0.5 opens
holes in the terrain. Use `terrain S X Z` to inspect the resulting bytes.

### Choose the operation for each channel

Use **Paint** in the World Map or the channel menu next to **3D overlay**
in the viewport panel. **Paint only** sets one weight to 1 and the others
to 0. **Preview weighted mix** lets you inspect one channel while painting
several. The World Map's separate **Overlay** menu changes only the display.

| Command | Result |
| --- | --- |
| `brush S ops CHANNEL [CURSOR]` | List one registered operation, starting at cursor 0. Follow `next` until 0. |
| `brush S op CHANNEL` | Read the channel's current operation, including when its weight is zero. |
| `brush S op CHANNEL KEY` | Select a registered operation and return to Paint. The weights and targets stay unchanged. |

`ecotope` accepts palette operations such as `blend`, `remove` and
`underpaint`. The latter fills unused weight without displacing existing
rows. `density` and `coverage` accept scalar operations such as `set`,
`add`, `subtract`, `multiply`, `min` and `max`. Each computes a target
before flow and brush falloff. Use `key` for selection. The percent-encoded
`label` is for display, and `active` identifies the selected operation.
The editor resolves project operations from its registered implementations.
An unknown or incompatible key returns `unknown_operation` without changes.
Keys on this interface allow up to 64 ASCII letters, digits, dots, underscores
or hyphens. Longer keys return empty with `truncated=1`. A long label can
also set this flag. Picking a new sample resets operations to blend and set.

For a mixed brush, first inspect the current operations and inputs if
you want to restore the brush later. Undo reverts the stroke only.

```sh
python tools/editor_tcp.py 49321 tool 3 channels
python tools/editor_tcp.py 49321 brush 3 ops ecotope
python tools/editor_tcp.py 49321 brush 3 weights 1 1 1
python tools/editor_tcp.py 49321 brush 3 rows 0
python tools/editor_tcp.py 49321 brush 3 op ecotope underpaint
python tools/editor_tcp.py 49321 brush 3 op density add
python tools/editor_tcp.py 49321 brush 3 op coverage multiply
python tools/editor_tcp.py 49321 brush 3 targets .2 .75
python tools/editor_tcp.py 49321 paint 3 --type dab -415 -8801
python tools/editor_tcp.py 49321 terrain 3 -415 -8801
python tools/editor_tcp.py 49321 undo 3 channels
```

### Restrict paint by elevation and slope

With World Channels active, open **Elevation and slope** in the viewport
brush controls or **Spacing, terrain filters and overlay** on the World
Map. Drag across the full terrain height range or Ctrl-click a slider
to type metres. The two panels share a brush.

| Command | Effect |
| --- | --- |
| `brush S filters` | Read both enabled flags, the stored limits and the terrain's `base` and `top` in metres. |
| `brush S test X Z` | Read the mask cell centre (`cell_x`, `cell_z`), its `height` in metres, slope in `degrees`, and the independent `height_blocked` and `slope_blocked` flags. |
| `brush S elevation LOW HIGH` | Enable an inclusive height band within the terrain's vertical extent. |
| `brush S slope DEGREES` | Enable the maximum incline from 0 to 90 degrees. Zero limits painting to flat ground. |
| `brush S elevation off`, `brush S slope off` | Disable one filter and retain its values. |

With either filter on, hover over the map or viewport to see which
limits block the cell under the pointer. The read-only `test` command
samples the same cell even with both filters off. A passing cell may
still receive no paint due to a hole, the brush tip or an unchanged
target. Adjacent cells in a wide dab may give different results.

Each mask sample must pass both enabled filters. The scene uses live
heights, including sculpt edits. A stroke that changes no samples
reports `changed=0` and leaves paint history intact. Changing brush
controls does not add a paint stroke. For example, on Highlands, paint
only gently sloping ground within a 200 m band.

```sh
python tools/editor_tcp.py 49321 tool 3 channels
python tools/editor_tcp.py 49321 brush 3 filters
python tools/editor_tcp.py 49321 brush 3 elevation 900 1100
python tools/editor_tcp.py 49321 brush 3 slope 25
python tools/editor_tcp.py 49321 brush 3 test -415 -8801
python tools/editor_tcp.py 49321 paint 3 --type dab -415 -8801
python tools/editor_tcp.py 49321 brush 3 elevation off
python tools/editor_tcp.py 49321 brush 3 slope off
```

### Sample and paint several channels

World Map and the viewport share a one-shot **Pick** tool. Click either
view to sample or press Esc to cancel. Alt-click also samples in World Map.
Sampling leaves the terrain and history alone. A TCP stroke returns `busy`
while a local pick is armed.

| Command | Effect |
| --- | --- |
| `brush S inputs` | Read the three weights, two targets, foundation weights and any sampled palette rows. |
| `brush S weights E D C` | Set independent strengths for ecotope, density and coverage. Zero locks a layer. At least one must be positive. |
| `brush S targets D C` | Set density and coverage targets without changing strengths or operations. |
| `brush S pick X Z` | Sample the live source document in world metres. Keep strengths and switches for pressure, reset the operations to Blend and Set, then enter Paint mode. |

Weights and targets range from 0 to 1. These commands return the same
input record. `foundation` lists base, red and blue in order. `sampled`
lists the picked palette IDs and byte weights or `none`. See `brush S`
for explicit row choices. A partial palette mix leaves the unspent weight
for the foundation at the destination.

For example, sample a palette, then copy half its strength and set the
density target to 80%. Coverage stays locked. Check `changed` before undo.

```sh
python tools/editor_tcp.py 49321 tool 3 channels
python tools/editor_tcp.py 49321 brush 3 weights .5 1 0
python tools/editor_tcp.py 49321 brush 3 pick -415 -8801
python tools/editor_tcp.py 49321 brush 3 targets .8 .75
python tools/editor_tcp.py 49321 paint 3 --type dab -336.875 -8801
python tools/editor_tcp.py 49321 terrain 3 -336.875 -8801
```

### Inspect World Channels history

With Channels active, run `python tools/editor_tcp.py 49321 brush 3 history`.
The counts `undo` and `redo` cover completed World Channels gestures.
The `inspector` field in `state` and selection replies identifies the active
page (`none`, `world`, `node`, `material` or `asset`) even when the panel is
collapsed. Picking a scene node or dragging a rectangle over meshes returns
to the node page. A Shift-drag over empty space leaves the current page alone.

The `state` command reports the tour stack separately. Check the history
after undo to see how much can be redone before starting another stroke.

The reply includes `undo_bytes`, `redo_bytes`, `restore_bytes`,
`max_strokes` and `budget_bytes`. The two stack sizes include block data
and the per-tile snapshot records. Container and allocator overhead, the
live document and the GPU preview are excluded. The separate Restore data
survives history eviction. See [retention rules](editor_brush_interactions.md#world-channels-history).

### Painting ecotope rows

Use `ecotope S INDEX` to look up the name and surface weights for a row
in the bound landscape. After selecting the channels tool, choose
`brush S layer ecotope` to isolate the palette. Then use
`brush S rows FIRST` for one row or `brush S rows FIRST SECOND WEIGHT`
for a blend. Row indices are zero-based. The weight belongs to the second
row and ranges from 0 to 1. In a weighted brush the other lanes keep
their existing weights.

```sh
python tools/editor_tcp.py 49321 tool 3 channels
python tools/editor_tcp.py 49321 brush 3 layer ecotope
python tools/editor_tcp.py 49321 brush 3 rows 1 4 .25
python tools/editor_tcp.py 49321 paint 3 --type dab -415 -8801
python tools/editor_tcp.py 49321 terrain 3 -415 -8801
python tools/editor_tcp.py 49321 undo 3 channels
```

The example targets 75% of row 1 and 25% of row 4. Flow, falloff and
the current row operation affect the actual mix. Inspect `terrain` for
the resulting row IDs and byte weights. A `brush` query reports the
target as `row`, plus `second` and `blend` when active. The special
readbacks `sampled` and `foundation` indicate the eyedropper or base
weights. Choosing rows clears a sampled mix and returns to Paint mode,
as in the panel. Invalid row indices leave the brush untouched.

### Typed strokes and direct queries

Insert a stroke type after the scene generation, for example
`v2 paint 3 lower -415 -8801 -375 -8801`. The CLI uses
`python tools/editor_tcp.py 49321 paint 3 --type lower -415 -8801 -375 -8801`.
The default `line` delegates spacing to the brush. `dab` takes just one
coordinate pair. `erase` applies the pen eraser behavior. Sculpt also
accepts `raise`, `lower`, `flatten`, `smooth` and `rake` as one-stroke
overrides without changing the preset. On Channels, `smooth` uses the
Shift brush and `erase` restores the source like Ctrl. Both honor layer
weights and leave the brush mode intact after the stroke.

### Pressure paths

With `--path`, give each contact as three numbers. Use `U V PRESSURE`
in the primary viewport or `X Z PRESSURE` in world metres. For example,
after selecting a brush tool, run one of these commands.

```sh
python tools/editor_tcp.py 49321 stroke 3 --path .3 .51 1 .44 .6 .45 .53 .49 .8 .7 .59 .25
python tools/editor_tcp.py 49321 paint 3 --path -415 -8801 1 -401 -8791 .45 -390 -8810 .8 -375 -8801 .25
python tools/editor_tcp.py 49321 paint 3 --type dab --path -415 -8801 .5
```

On the wire the second command is
`v2 paint 3 line path -415,-8801,1 -401,-8791,0.45 -390,-8810,0.8 -375,-8801,0.25`.
Use one contact for `dab` or 2 to 64 for the other types. Preserve each
original point when replaying a curved drag or checking exact mask bytes.
A straight line between the endpoints can round differently. The whole
gesture must fit in 4096 bytes. Pressure ranges from 0 to 1.
The active brush applies its pressure toggles for size and strength.
An enabled axis uses the same 5% minimum as initial stylus contact.
A regular line or dab without `--path` uses full pressure.

All contacts are checked before the gesture starts. A viewport miss or
out-of-map coordinate rejects the request. Each path is one gesture.
Spacing and ridge breaks work as in the corresponding editor tool.
Inspect `changed` before undoing. A path never holds a brush between
requests.

### Preview a sculpt dab

With Sculpt active on a landscape, use `footprint` before a World Map
stroke to check whether the tip reaches any height samples. The CLI
defaults to `--type dab` and `--pressure 1`. The wire form requires both.
For example, to preview and then apply one half-pressure dab, run

```sh
python tools/editor_tcp.py 49321 footprint 3 -415 -8801 --pressure .5
python tools/editor_tcp.py 49321 paint 3 --type dab --path -415 -8801 .5
```

`predicted` counts changed samples after grid fitting, masking, height
clamping and rounding. `raised` and `lowered` split that count by direction.
`peak_up` and `peak_down` give the largest change in each direction as a
positive distance in metres, or zero. `bounds` lists the minimum X and Z
then maximum X and Z of the changed sample centers, or `none` for a no-op.
`radius` is the effective radius in metres.

Use `dab` for the current tool operation. The other types are `erase`,
`raise`, `lower`, `flatten`, `smooth` and `rake`. Each previews the first contact
with no travel direction. Flatten samples its target height there. A later
contact can depend on previous edits and the direction of travel. This
query does not reserve the scene between commands. A radius above 128
height sample spacings returns `footprint_too_large` to bound work on the
UI thread. The limit applies only to this query.

### Preview a World Channels dab

Turn on **Preview dab** in the World Map or viewport panel and hover
before pressing. The readout counts changed mask cells. When a brush
would cut or fill terrain holes it shows those counts as a warning.
The checkbox starts off and only affects the display. The authenticated
`footprint` query works independently of it.

```sh
python tools/editor_tcp.py 49321 tool 3 channels
python tools/editor_tcp.py 49321 brush 3 layer coverage
python tools/editor_tcp.py 49321 brush 3 op coverage set
python tools/editor_tcp.py 49321 brush 3 target .25
python tools/editor_tcp.py 49321 footprint 3 -415 -8801 --pressure 1
```

With World Channels active, use `dab`, `smooth` or `erase` for one contact.
The effective `radius` includes pressure. `predicted` counts changed source
cells once. `ecotope`, `density` and `coverage` count changes by channel,
so the same cell can appear in more than one count. `holes` and `filled`
count crossings below and back up to coverage byte 128. Compare `tiles`
with `changed` after applying the same contact. `rgba` and `mix` predict
the resolved bytes and raw row weights at the cell under the pointer.
Use `terrain` to check them after painting. A brush can affect neighbours
even when the centre stays unchanged.

Previews leave the mask, undo stacks and publication revision alone.
They return `footprint_too_large` above 128 mask cell spacings in radius.
Brushes still paint at their full supported size. Project interactions
default to `no_preview`. The optional fourth argument to `Register` is a
`tour::brush::Evaluation`. Use `Preview` for deterministic, side-effect-free
operations restricted to the editor thread. Use `Parallel` only if they
also allow concurrent worker calls. `EditOnly` is the default. Zero-weight
channels never require a callback.

### Brush results

Run `python tools/editor_tcp.py 49321 brush 3 strength .12` to change the
same control as the inspector. Brush settings are session edits. They do
not create undo entries or rewrite the preset. The effective radius uses
the current operation. A one-stroke rake override can need a larger tip.
See [grid fitting](editor_brush_interactions.md#sculpt-on-a-coarse-grid).

Both `stroke` and `paint` report `changed` for the completed gesture.
**Skip undo when `changed=0`** or it could revert an earlier edit.
A contact may succeed without changing anything after rounding or masking.

| Tool | `changed` counts | Document total |
| --- | --- | --- |
| Sculpt | Distinct height samples changed | `heights` counts overrides |
| Scatter | Stamps added, including eraser stamps | `stamps` counts stamps on the active graph |
| Channels | Distinct tiles in this undo entry | `masks` counts dirty tiles |

A second edit to a dirty tile can return `changed=1` while `masks`
stays the same.

| v2 command | Behavior |
| --- | --- |
| `select S export` | Select the active non-spatial export profile. The Inspector reports `export` with no transform selection. |
| `selection S CURSOR` | Read up to 12 selected node IDs in selection order, the primary node, total count, next offset and an order checksum on page zero. |
| `children S N CURSOR` | Read up to 12 immediate children in scene order. Use zero to start and pass back `next` until it is zero. |
| `rename S NODE NAME` | Commit a percent-encoded UTF-8 name to the sole selected node. The server rejects a changed selection. Undo uses scene history. |
| `group S`, `parent S`, `unparent S` | Apply Ctrl+G, P or Shift+P to the current object selection. |
| `node S N` | Read the Outliner name, Inspector type, parent, mesh presence, hierarchy visibility, selection and enclosing reference. |
| `textures S N` | Inspect the node's material and current texture streaming levels. |
| `transform S N` | Read local translation, Euler angles in degrees and scale. |
| `screen S [N]` | Project the selection or one node to a normalized viewport rectangle without changing selection. |
| `matrix S N` | Inspect the live world affine transform. Columns `x`, `y`, `z` include scale and shear. `o` is the world origin in metres. |
| `reference S` | Count top-level reference entries, including the root source when present. |
| `reference S INDEX` | Inspect a zero-based occurrence. `anchor` is the current scene node or `none`. `visible` reports authored visibility independently of `loaded`. |
| `reference S INDEX import` | Same as **Import into Scene** in the Outliner. Requires a loaded, enabled prefab in the active session. Keeps the anchor, local edits, geometry assets and nested references. The containing scene owns this copy. Undo restores the link. Inspect returns `local=1` for an imported slot. |
| `reference S INDEX open_prefab` | Open the source as the active world with its own Outliner, Inspector, picking and history. Wait for the new scene generation. |
| `reference S INDEX open_beside` | Open this source in a second pane with independent picking and its own node tree. The parent stays active. |
| `reference S INDEX edit_prefab` | Same active-world action as `open_prefab`. The usual unsaved-change checks apply. |
| `reference S INDEX load\|unload\|reload` | Queue the Outliner action. The reply contains the old binding and `pending=1`. Poll `state` for the next scene token and query the occurrence again before using node IDs. The root source rejects these actions. |
| `gizmo S` | Inspect the selection, mode, requested space, effective axes, pivot and world centre. |
| `gizmo S pivot node\|bounds` | Choose primary origin or combined subtree bounds in the Q menu. |
| `gizmo S space world\|local` | Choose handle orientation. Scale always uses local axes. |
| `gizmo S mode move\|rotate\|scale` | Choose the W, E or R transform tool. |
| `gizmo S mode cycle` | Cycle Move, Rotate and Scale with the same handler as the toolbar button and G. |
| `frame S [all]` | Fit the selection or last clicked terrain patch (F), or all mesh instances (Shift+F). Returns target, distance, projection and far clip. |
| `frame S terrain U V` | Set the orbit and zoom pivot on visible terrain at normalized primary viewport coordinates in [0,1). The reply gives the pivot and its distance. The camera pose and zoom stay fixed. A nearer mesh blocks the hit. Use `frame S` to center it. |
| `frame S camera X Y Z DX DY DZ` | Place the primary perspective eye with a nonzero forward direction. The initial pivot is 10 m ahead. |
| `bounds S [N]` | Read the world-space minimum and maximum XYZ of the selection or a node subtree without changing selection. |
| `bounds S all` | Scan current mesh poses across the scene, including transform edits since the last topology change. |
| `translate S N X Y Z`, `rotate S N X Y Z`, `scale S N X Y Z` | Set an absolute local triple through the inspector's undoable command stack. Leave selection unchanged. |
| `offset S DX DY DZ` | Translate the selection by a world-space vector in metres. |
| `ground S N origin\|base\|contact [SURFACE]` | Measure one node's vertical gap to the placement surface without selecting or moving it. |
| `snap S origin\|base\|contact [OFFSET [EMBED]] [SURFACE]` | Lower each anchor by a percentage of its subtree's height and apply a signed offset in metres. Both default to zero. |
| `spin S X Y Z DEGREES` | Rotate the selection around the current gizmo pivot and a nonzero world axis. |
| `resize S FACTOR` | Scale uniformly around the current gizmo pivot by a factor from 0.05 to 50. |
| `undo S STACK`, `redo S STACK` | Target `tour` for transforms and sculpt, `scatter` for placement, or `channels` for masks. Omit the stack for normal focus routing. |
| `project S X Y Z` | Project a world point through the primary viewport camera. Returns its clip status and, when inside, normalized pointer coordinates and reversed depth. |
| `ray S U V` | Primary viewport pick at a normalized point. Distance starts at the unprojected near plane. |
| `trace S X Y Z DX DY DZ` | Cast from a world point in a nonzero direction. The editor normalizes the direction. |
| `scatter S X Z` | Read the active scene Scatter preview at a world XZ. Returns the tile and preview state. A ready tile includes the bilinear density mask and accepted and candidate counts. |
| `nearby S X Z R` | Count accepted Scatter preview points within R metres of XZ and identify the closest one by stable ID and graph trace index. |
| `graph S [CURSOR]` | Read one node, its canvas position and pin names in the active Placement Graph. |
| `graph S add GRAPH KIND X Y` | Add one registered node at canvas coordinates. Use the schema token without `placement.`, such as `noise`. |
| `graph S insert GRAPH TARGET INPUT KIND` | Insert a field on the wire feeding an input. Use `slope` for Multiply by slope. Undo restores the original branch in one step. |
| `graph S control GRAPH NODE KNOB on\|off` | Expose or unpin a named knob in Layer controls. Change its value with the normal knob command. |
| `graph S preview GRAPH NODE` | View a connected field in the active overlay. Zero restores Final layer. The reply reports `preview=-1` for Final layer. Preview changes do not edit the asset. |
| `graph S move GRAPH NODE X Y` | Move a placement node to an absolute canvas position in one undo step. |
| `prototype S GRAPH NODE [ROW]` | Read a prototype's weight and spacing radius. Omit the row to read row zero and the total count. |
| `prototype S GRAPH NODE ROW WEIGHT RADIUS` | Update both values together. |
| `prototype S GRAPH NODE add`, `prototype S GRAPH NODE ROW remove` | Append a placeholder or remove the specified prototype. |
| `source S GRAPH NODE [scene\|analytic\|group ID]` | Inspect or change the heightfield used by a Terrain node. |
| `knob S GRAPH NODE [NAME [VALUE ...]]` | List numeric controls, inspect one, or set its components in one undo step. |
| `wire S GRAPH TO INPUT` | Inspect the wire feeding a graph input. Append `FROM OUTPUT` to connect or replace it, or `clear` to disconnect it. |
| `pin S` | Read the placement pinned in the graph trace. Use `pin S clear` to release it. |
| `pin S pick U V` | Pin a displayed dot in the primary viewport. |
| `pin S map X Z PX_PER_M` | Pin a Scatter dot on a virtual World Map centered at XZ. |
| `pin S id HEX32` | Pin an accepted placement by the stable ID reported by `nearby`. |
| `pin S rejected INDEX` | Pin a sampled rejection and read its density and random threshold. A missing sample does not imply acceptance. |
| `pin S value I` | Read instruction I of the pinned placement’s graph trace. |
| `terrain S X Z` | Read editable ground height, surface normal, height sample spacing, resolved mask bytes and painted palette weights at world XZ. |
| `ecotope S INDEX` | Read a terrain palette row by zero-based index. Returns a percent-encoded name, truncation flag and heath and wetland bytes. |
| `region S U0 V0 U1 V1` | Sample the centers of nine equal cells in the normalized rectangle, row-major from top left. The bottom and right edges can be 1. |
| `markers S U0 V0 U1 V1` | Measure accepted placements and the sampled dots in a normalized screen rectangle. Requires the Placement Graph overlay. |
| `box S CURSOR U0 V0 U1 V1` | List mesh nodes intersecting the selection rectangle in the primary viewport. Leaves selection untouched. |
| `marquee S replace\|add U0 V0 U1 V1` | Apply that rectangle with the Select tool in Mesh mode. Uses the viewport drag or Shift-drag handler. |
| `pixels S U0 V0 U1 V1` | Measure component-wise minimum, mean and maximum RGB in the actual primary viewport image. Returns the frame, view, terrain layer, profile, configured scale, pixel origin, size and RGB fingerprint. |
| `view S` | Read the viewport mode, UI rectangle size and authored scene postprocessing settings. A preview mode can override those settings. |
| `pacing S [MODE FPS]` | Read or change window presentation and the interactive frame limit in any workspace. No scene required. |
| `preview S` | Read or change editing quality, MatCap material and channel overlay. See the controls below. |
| `thumbnail S` | Inspect the live material preview. Returns `open`, `material` (GUID or `none`), `shape`, `ready` and `save`. |
| `thumbnail S show GUID SHAPE` | Preview a loaded project material in the World workspace. Use an active work unit. |
| `thumbnail S save GUID SHAPE` | Publish the current preview to the material's Assets tile. Requires an active work unit and `--editor-tcp-project`. |
| `thumbnail S close` | Close the preview in an active work unit. |
| `rayscene S` | Read the shared device's ray-query and opacity micromap capabilities, acceleration readiness and revision counters. |
| `rayscene S inspect` | Inspect the live ray panel, requested settings, published generation and save state. |
| `rayscene S ground` | Read preview generation, triangle count, stale and upload failure flags while the ray panel is open. Stale counts describe the last bake, which is hidden. |
| `rayscene S rebuild-ground` | Regenerate the whole terrain preview in an idle Lit viewport. Works with hull cells off. Export cooks saved terrain independently. |
| `rayscene S stats` | Read the published anchor tile, stamps, occupied cells, holes, splits and triangles. |
| `rayscene S inspect VIEW CELL OPENINGS [RADIUS]` | Open live ray inspection and set the draft for the next explicit bake. |
| `rayscene S graph` | Open the first RT world output, creating a canopy graph in the active scene if needed. Requires the live Lit ray panel. |
| `graph S bundle GRAPH NODE STEM` | Set the RT output's project sample library. The Python CLI uses `graph S --bundle GRAPH NODE STEM`. |
| `rayscene S rebuild` | Bake all enabled [placement graph outputs](rt_placement_hulls.md#placement-graph-outputs) around the viewport pivot. |
| `rayscene S rebuild-crowns` | Request the same bake and require an enabled Isosurface output. A missing or invalid source leaves the published result intact. |
| `rayscene S save` or `rayscene S load` | Save or reload the current world's project bake. Save requires `--editor-tcp-project` and also works after closing inspection. No arbitrary paths. |
| `rayscene S close` | Leave ray inspection and restore normal rendering. |
| `render S` | Read the current preview profile, enabled features, scale, offscreen target size, view, terrain layer and editor frame without downloading pixels. |
| `memory S uploads` | Sample active and retiring ring capacities without scanning texture mips or querying device budgets. |
| `memory S` | Return the startup profile and effective `geometry`, `textures` and `working_set` limits. `capacity`, `budget` and `usage` refer to the largest device-local heap. A zero budget means unavailable. When `streaming=1`, `resident` counts resident mips and `full` counts all mip levels. Sizes are bytes. |
| `gpu S` | Snapshot the last retired GPU frame, returning its submission number, readback frame, primary view, profile, scale, milliseconds and number of valid pass timers. |
| `gpu S FRAME INDEX` | Fetch one pass timer by zero-based index from that snapshot. |
| `view S MODE` | Use the primary viewport's keyboard handler for lit, unlit, matcap, baked, meshlets, cascades, lods, colors, uv0, uv1 or pom. |
| `asset S CURSOR TERM` | Scan up to 128 registry entries for a literal path or kind substring or exact GUID. Use a printable ASCII token of up to 64 bytes or `*` for all. |
| `asset S CURSOR text TERM` | Search for a percent-encoded term of up to 64 decoded UTF-8 bytes. The CLI chooses this form for spaces and non-ASCII text. Both forms reject path separators and control characters. |
| `resolve S GUID` | Look up a stored project registry row by its primary key. Use 32 lowercase hexadecimal digits. Returns one asset or `guid=none`, with `next=0`. |

Ray results use `terrain`, `mesh:N`, `bounds:N` or `miss`. These CPU tests
combine the editable heightfield with visible static mesh picks. A mesh
without retained geometry uses its bounds. The samples do not test texture
alpha, procedural GPU vegetation or the final depth buffer. Thin objects
can fall between rays. Use `region` for orientation and individual rays for
precise targeting.

### Move a selection

Use Select in object mode. These authenticated actions share the viewport
gizmo's transform code and return `state`. Select the primary object last.
The editor's current pivot setting chooses the primary origin or the
selection bounds center. A selected child inherits its selected ancestor's
motion exactly once. Its local transform stays unchanged. Rotation under
nonuniformly scaled parents uses a local rotation and a world-space orbit
of each origin, preserving the local scales.

```text
v2 select S 56
v2 toggle S 58
v2 offset S 2 0 -1
v2 spin S 0 1 0 15
v2 resize S 0.75
v2 undo S tour
```

Substitute the live scene generation and two movable node IDs. This undo
reverts the scale for both objects. Each changed gesture adds one history
item. Neutral actions leave history alone. Save expands a gesture into
ordinary per-node transform records, including any pivot translation.
Use `--check-group A B` in the replay with siblings or a parent and direct
child to verify local poses through undo and redo.

### Walk the hierarchy

```text
v2 children S 55 0
v2 children S 55 78
```

For example, if the first page returns `parent=55 count=12 next=78`, use
`78` as the second cursor. It is the last returned sibling ID. Following
that node's link avoids rescanning hundreds of thousands of earlier
siblings. The CLI accepts `children S 55 --cursor 78`. Read `nodes` as a
comma-separated list or `none`. Only direct children are included.
Collapsed branches, search text and visibility flags leave the results
unchanged. Deleted nodes and the contents of disabled references are
excluded. These pages reflect the current hierarchy. Restart at zero
after an edit or `invalid_cursor`, which indicates that the cursor no
longer identifies a live child of this parent.

### Group and reparent selected objects

Use authenticated actions in Select object mode. The same editor handler
runs for Ctrl+G, P, Shift+P and Outliner drops. `S` is the current scene
generation. Example with two editable siblings in the main scene region

```text
v2 select S 56
v2 toggle S 58
v2 group S
v2 undo S tour
v2 parent S
v2 select S 56
v2 unparent S
v2 node S 56
v2 matrix S 56
v2 undo S tour
v2 undo S tour
```

- `group` inserts an identity transform below the nearest shared ancestor.
  Only selected roots move. Undo restores sibling order and selection.
- `parent` moves selected roots under the primary node, selected last.
- `unparent` moves selected roots to scene root 0. Ownership boundaries still apply.

Each gesture adds one live undo item. On disk it expands to ordinary
creation and parent records. When an imported child changes coordinate
systems, `parent -type "affine" -t` stores its four local XYZ columns so
a rotated, nonuniformly scaled parent can preserve shear. Check the
world-space result with `matrix`. Scene globals use float precision.
The replay option `--check-hierarchy A B` checks all three gestures,
undo, redo, cycle rejection and world matrices on two non-root siblings.
Use `--check-hierarchy-batch FIRST STEP COUNT` on a disposable scene to
exercise up to 512 siblings whose IDs follow an arithmetic progression.
The replay checks every child page and the exact selection order on undo.

A rejected operation returns `no_selection`, `not_selecting` or
`invalid_hierarchy` without appending history. Treat a cycle, a region
crossing, a singular destination or an empty move as invalid.

### Inspect and frame a group

```text
v2 tool S select
v2 select S 56
v2 toggle S 58
v2 matrix S 58
v2 bounds S 58
v2 bounds S
v2 gizmo S pivot bounds
v2 gizmo S space world
v2 gizmo S mode scale
v2 frame S
```

With this setup, `space=world axes=local` means the next translate or rotate
will use world handles and the current scale handles use local axes. The
explicit `offset` and `spin` commands always take world vectors. The
`gizmo` query reports `active=1` in object selection mode, where changes
to the gizmo are allowed. Without a selected node, `center=none`.
The pivot and mode controls leave scene history unchanged.

Each selected subtree contributes its mesh bounds. A subtree without
meshes contributes its root origin, including in mixed selections. The
`all` scope omits the terrain heightfield, GPU procedural detail and standalone
locators. Its first request after a pose, topology or geometry change scans
the live mesh table. A following `frame S all` or `bounds S all` reuses that
result while the scene stays unchanged. The replay accepts a measured
`--check-frame-delta X Y Z` to reproduce a pointer translation before checking
that the selected nodes and scene both fit their respective cameras.

Framing uses the viewport aspect, lens and combined world bounds even
with the pivot set to `node`. The editor can extend the orbit far clip for
large groups. Locked scene cameras and flat UV views return `no_viewport`.
The UI falls back to framing the scene on an empty selection. TCP returns
`no_selection` to catch a missed pick. Check the returned target with
`project S X Y Z` on a subsequent frame. The replay's `--check-frame A B`
checks centering, world matrices, an offset and its undo on two movable nodes.

### Place props on the terrain

In Mesh selection mode, open **Q → Snap to terrain**. Use **Snap origins**
for trees with pivots at their roots. **Snap bases** uses the bottom
center of each subtree's world bounding box. A locator with no mesh
descendants uses its origin. Set **Offset (m)** to a negative value to
lower a rock or a positive value to raise a prop. **Embed (%)** adapts
to different sizes in a selection. At 25%, a 2 m stone sinks 50 cm and
a 40 cm stone sinks 10 cm before the offset is applied.

For example, check a rock, embed its base by 12.5 cm, then verify the gap.
These commands use authenticated TCP and the current scene generation.

```sh
python tools/editor_tcp.py 49321 ground 3 56 base
python tools/editor_tcp.py 49321 tool 3 select
python tools/editor_tcp.py 49321 select 3 56
python tools/editor_tcp.py 49321 snap 3 base -0.125
python tools/editor_tcp.py 49321 ground 3 56 base
python tools/editor_tcp.py 49321 undo 3 tour
```

`point` is the world anchor before any further move. `height` and
`normal` describe the terrain at that XZ. A positive `gap` means the anchor
is above ground. `span` is the vertical extent of the subtree's world
bounds in metres, including its current rotation and scale. The target
gap is `OFFSET - span * EMBED / 100`. A locator with zero span only
uses the offset. On a slope, check the edges of wide objects separately.

The default `surface=bed` samples the finest terrain triangles and
permanent surface bumps, including their fade near the waterline.
The normal follows the slope of that surface. Camera motion, transient
tracks, displacement textures, water meshes and other props do not
affect the anchor. To sample editable heights and normals exactly as
`terrain` does, check **Raw heightfield** in Q or pass `--surface field`
on both `ground` and `snap`. The optional last wire argument is `bed` or
`field`. Both surfaces reflect live sculpt edits.

**Snap contacts** checks static mesh vertices in the entire subtree and
chooses the one with the smallest vertical gap. This helps on sloped
ground where the low end of a fallen log can be far from the center of
its box. For example, measure a log with
`python tools/editor_tcp.py 49321 ground 3 44316 contact`. Once selected,
`python tools/editor_tcp.py 49321 snap 3 contact -0.02` embeds its first
contact 2 cm. The log keeps its tilt. This is a vertex test. A triangle
can still cross terrain between its corners. Alpha masks, animation and
collision shapes are outside this calculation.

Contact mode requires retained static geometry in each selected subtree.
An unsupported mesh or empty subtree returns `no_static_geometry`.
The whole operation shares a budget of 4,096 nodes, 65,536 vertices
and 393,216 indices. On `contact_limit`, try smaller selections or snap
by base. Failure leaves all transforms and undo history intact.

For the Highlands ridge rocks, the placement rule buries the origin
by 39% of each upright rock's height. Repeat that placement after
moving the selection with
`python tools/editor_tcp.py 49321 snap 3 origin --embed 39 --surface field`.
The corresponding wire request is `v2 snap 3 origin 0 39 field`. The client
uses explicit or default values on every request, independently of
the current Q menu controls.

`snap` preserves orientation, scale and horizontal position. Each
selected parent carries its children once. The entire edit shares one
undo step. Repeating a settled placement leaves history unchanged.
The offset range is -4096 to 4096 metres. Embed accepts 0 to 100 percent.
A scene root, an invalid transform or an anchor outside the terrain
rejects the entire edit.
Use `--check-ground A B` in the replay with two independent props over
terrain to check both anchors and surfaces, signed offsets, repeat,
undo and redo. Use `--check-contact A B` for two independent static props
that fit the contact budget together.

### Find a world point on screen

Use `project` with a known world position, such as a contact on the island.
For a map location, take Y from the `height` in the `terrain` response.
This example assumes the sampled height is 981.01074 m.

```sh
python tools/editor_tcp.py 49321 terrain 3 -415 -8801
python tools/editor_tcp.py 49321 project 3 -415 981.01074 -8801
```

The reply identifies the editor frame and view. When `clip=inside`,
`uv=U,V` is measured from the top left in the same [0,1) units as
`ray` and `stroke`. The `depth` value is reversed, with 1 at the near
plane and 0 at the far plane. It comes from the projected point. The
command does no GPU readback or occlusion test. Run `ray` at that UV to
check for a closer pickable surface. Keep the camera still between calls.

For `clip=outside` (past a side edge), `behind` (at or behind the eye),
`near` or `far` (beyond the corresponding depth plane), the reply omits
UV and depth. Flat UV views and unavailable viewport rectangles return
`no_viewport`. The query leaves selection, tool and history unchanged.

### Inspect a projected node

Use the CLI to measure a selection, inspect a named node's surroundings,
or sample the rendered colours over its projected area.

```sh
python tools/editor_tcp.py 49321 screen 3
python tools/editor_tcp.py 49321 screen 3 188595 --region
python tools/editor_tcp.py 49321 screen 3 188595 --pixels
```

The wire query returns the primary view, frame, scope, source and clip
classification. A mesh leaf uses its oriented mesh box. Groups, nodes with
children and multiple selections use the same world bounds as F. A
meshless locator projects to a point. Hidden and occluded nodes still
have geometric projections. This query does not prove pixel visibility.

For `inside` and `partial`, `rect=U0,V0,U1,V1` runs from the top left
to the bottom right, clipped to the viewport. It uses the same normalized
mouse coordinates as `box` and `pixels`. Off-screen, behind-eye and depth
rejections return `outside`, `behind`, `near` or `far` without a rectangle.
An empty selection returns `no_selection` when no node was specified.

The CLI option `--region` includes the view, render settings and a 3×3
grid of CPU hits. `--pixels` adds GPU RGB statistics over the same crop.
Neither issues a crop for an absent or zero-area rectangle. These reports
span multiple frames. The CLI repeats the projection and settings checks
at the end and returns 2 if they disagree. Keep the camera and scene still
during inspection.

### Verify the current selection

`python tools/editor_tcp.py 49321 selection 3` reads the live selection in
scene 3. This works independently of the camera and also includes selected
locators. Use `--cursor` with the returned `next` offset until it is zero.
An empty selection has `nodes=none` and `primary=none`. For a long read,
repeat the first page at the end and check `total`, `primary` and `order`
for changes. Each request observes a separate editor frame.

Page zero computes `order` over the entire selection. Start at
14695981039346656037. For each numeric ID, XOR the accumulator with the
ID and multiply by 1099511628211 modulo 2⁶⁴. This diagnostic lets a
mouse replay and a scripted edit compare the order of large selections
without sending every ID. Query all pages when exact equality matters.

### Inspect a selection rectangle

Use `box` to find small meshes between the nine `region` rays. It tests
projected mesh bounds in the same order as dragging a selection rectangle.
Hidden nodes are skipped. Occluded meshes can be included because this
is a bounds test. It excludes terrain, GPU-only placements and icons.
Marquee selection and the query both clip crossing boxes to the near and
far planes. A mesh fully outside the depth range is skipped.

Start at cursor 0. Read `total` for the whole rectangle and `nodes` for
up to 12 node IDs in draw order, or `none`. Use `next` as the next offset
until it is zero. The editor reuses the most recent ordered result while
the camera, viewport size, rectangle, geometry, transforms, hierarchy and
visibility stay unchanged. Hiding a parent also invalidates the result.
Pages are live queries. Keep the camera and scene fixed while paging.
An offset past the last entry returns `invalid_cursor`.

The CLI supplies the initial cursor. For example, inspect the upper left
of the viewport, then select that set and extend it to the lower right.

```sh
python tools/editor_tcp.py 49321 box 3 .125 .125 .625 .625
python tools/editor_tcp.py 49321 tool 3 select
python tools/editor_tcp.py 49321 marquee 3 replace .125 .125 .625 .625
python tools/editor_tcp.py 49321 marquee 3 add .5 .25 .875 .75
```

Append `--cursor 12` to the first command if the previous page reported
`next=12`. Both corners use normalized viewport coordinates, from the
upper left to the lower right. An explicit marquee bypasses the mouse
drag threshold. Replace clears the selection on an empty hit. Add skips
duplicates. Both keep the primary node if it survives, otherwise they
use the last selected node. In other tools or subobject modes, the
marquee returns `not_selecting`.

### Inspect a screen location

Use the CLI to combine the live queries into one JSON report on the
existing authenticated connection. To inspect the center of the primary
viewport and sample the central quarter of its area, run

```sh
python tools/editor_tcp.py 49321 inspect 3 .5 .5 --span .5 --pixels --neighbors
```

The report includes the center ray, a 3×3 grid of nearby hits, the
currently active view, terrain layer, configured render passes and
preview settings. A terrain hit adds height, normal, mask bytes,
painted palette rows with their raw weights and the remaining unpainted
`base_weight` out of 255. A mesh or bounds hit adds the
Outliner node and its enclosing reference asset if it has a GUID.
The enclosing asset can be a whole scene. The pick uses editor geometry
and can differ from what the GPU draws.

`--span` is the width and height in normalized viewport units, from
0.001 to 1, default 0.05. The grid and optional pixel readback use the
same rectangle, clipped at screen edges. The ray always uses the supplied
coordinates. Add `--neighbors` to resolve the other distinct mesh and
bounds hits in the grid. The report lists them under `neighbors` and
groups their enclosing assets by GUID under `references`. Each shared
reference is queried once.

With the Scatter tool active, add `--scatter` to include the density
mask and available placement counts at the center terrain hit. For example,
`python tools/editor_tcp.py 49321 inspect 3 .3 .51 --scatter --pixels`
also samples the displayed color around that hit. Use `--nearby 4` to include
both the Scatter results and the closest accepted placement within four
metres. The client repeats both queries and checks the returned identity
as well as the counts. A miss or an intervening
mesh leaves out `scatter`. The client reads the mask and counts again
before returning, and marks the report inconsistent if they change.

With Sculpt or World Channels active, use `--brush` to predict one contact
where the center ray hits terrain. The default contact type is `dab`.
Use the same types and radius limits as `footprint`. Pressure defaults to
1 and ranges from 0 to 1.

```sh
python tools/editor_tcp.py 49321 inspect 3 .3 .51 --brush dab --pressure .5 --pixels
python tools/editor_tcp.py 49321 inspect 3 .3 .51 --brush erase
python tools/editor_tcp.py 49321 inspect 3 .3 .51 --brush raise
```

The `brush` result includes the settings, tip and footprint. World Channels
also reports the current input weights, operation keys, filters and the
terrain test for the hit cell. A mesh hit or miss omits this field.
An unsupported tip or incompatible tool returns the underlying query error.
The client repeats the brush queries and the terrain sample before
returning. It also checks the terrain sample when `--brush` is omitted.
A change to the sampled bytes can invalidate a report even with a
stationary camera.

Omit `--pixels` for CPU queries only. Picking leaves selection,
camera and tools unchanged.

Keep the camera still. The report spans several frames. Check
`render.frame`, `end_frame` and `consistent`. The client returns 2 if
the repeated ray or settings changed or the sampled views disagree.
A match cannot rule out changes between samples. A protocol error
returns 1.

### From a pick to a project asset

A mesh or bounds hit includes a live node ID. Use `node` to inspect it
without selecting or framing the object. For example, if `ray` reports
`mesh:188595` for scene generation 3, run the second command below.

```sh
python tools/editor_tcp.py 49321 ray 3 .5 .5
python tools/editor_tcp.py 49321 node 3 188595
```

`name` uses the same namespace as the Outliner. Percent-decode the field
for display and check `truncated`. The parent of a root is `none`.
`mesh` reports whether a mesh row exists. `visible` follows the scene's
hidden flags including ancestors and disabled references. It does not
test camera culling or occlusion. `selected` reports membership even for
a secondary selection.

`ref` is the closest tracked scene reference placeholder on the current
parent chain, including the node itself. Use `node` on that ID to see the
group label. Use `resolve` with its `guid` for an indexed lookup. For
example, substitute the GUID returned by the node query in

```sh
python tools/editor_tcp.py 49321 resolve 3 6ca43930d45fe2a47ea8b74863d833bf
python tools/editor_tcp.py 49321 asset 3 "Shore stones"
```

The indexed lookup reads the registry even if the source is offline.
This identifies the enclosing reference, which can change on reparenting.
The root scene has no placeholder. Missing placeholders and GUIDs are
reported as `none`. No filename or namespace is used to infer identity.

### Check texture detail at a screen point

For a blurry object, inspect its live material by node ID or pick a screen
point and include the surrounding hits.

```sh
python tools/editor_tcp.py 49321 textures 3 188595
python tools/editor_tcp.py 49321 inspect 3 .57 .50 --span .025 --textures --neighbors --pixels
```

`textures` reports the frame, node, world material index and streaming mode
(`streaming`, `coarse`, `paused` or `off`). The six fields are `base` for
base color, `mr` for metallic and roughness, `normal`, `ao` for ambient
occlusion, `emissive` and `cavity`. A value of `3/1/11` means the sharpest
resident mip is 3, the streamer wants mip 1 and the full chain contains 11
levels. Mip zero is the sharpest. Shared textures reflect demand across
objects, including cooldown. These values describe residency. They cannot
tell you which mip a GPU sample used.

* `none` means the slot is empty. With `material=none` there is no resolved
  material on this node. Inspect a mesh child if you selected a group.
* `unmapped` means the material slot has no current editor handle while
  streaming is active.
* `untracked` means there is no matching streamer entry or streaming is off.

The query reads the node's primary material slots. Additional material
layers, terrain maps and per-instance overrides are outside its scope.
It leaves demand, selection and history unchanged. `inspect --textures`
adds a `textures` object keyed by node ID for the center mesh or bounds hit.
Combine it with `--neighbors` for the other distinct nodes in the grid.
The client reads each result again and marks the report inconsistent if
any field except the frame number changed, including a mip upgrade.

### Inspect the landscape

Use `terrain` to check a brush contact without moving the camera. It samples
the CPU heightfield even under trees or a terrain hole. Height and spacing
are in metres. The normal comes from neighboring height samples. GPU
displacement and tessellation are excluded. Outside the map the query
returns `outside_map`.

`rgba` lists heath, density, wetland and coverage bytes. With the channel
document bound, `source=document` reads the eyedropper's full-resolution
values, including unpublished brush edits. Otherwise `source=packed` reads
the scene's loaded mask at its configured channel resolution. The query
never opens a document. `packed` always gives the last CPU mask published
for rendering. Downsampling can change individual bytes. Allow one live
frame for brush edits to publish. This field does not wait on GPU work.

`mix` lists up to four painted `index:weight` pairs
or `none`. The unpainted source contributes the remainder out of 255.
Use the returned `rows` count to enumerate the palette. Names are display
labels. Preserve the ordinal as the identity.

### Inspect a canopy cell

Use the active scene generation from `state` in place of 4. Both requests
require an authenticated action session and use the same point lookup
as **World Channels → Source → Canopy candidate**.

```text
v2 canopy 4 -327.60 -8892.54
v2 canopy 4 stand -327.60 -8892.54
```

The Python CLI equivalents are `canopy 4 -327.60 -8892.54` and
`canopy 4 --stand -327.60 -8892.54`. Each reply identifies the containing
generation tile, cell and stable ID. The first reports the jittered point,
density, threshold and random draw. A rejection is a successful query
with `accepted=0 reason=density`. For accepted sites both replies include
species and scale. The stand query adds the mask channel, stand index,
packed word, crown tint and relative tickets in palette order. A zero
ticket word selects uniformly. Match the stable ID across the two replies
and repeat both queries after painting.

This lookup brings pending CPU mask tiles up to date if the scene brush
is open. It leaves the cursor, selection, history and files untouched.
It never requests a graphics readback. A scene without a canopy returns
`no_canopy`. Map bounds include the minimum and exclude the maximum.

### Editing quality and debug views

`preview S` reads the live editor controls. The following requests change
one group of controls and return the new settings. They preserve the
current camera, active tool, selection, terrain and scene render settings.

| Command | Values |
| --- | --- |
| `preview S quality SCALE DETAIL` | Linear scale 0.5, 0.75 or 1. Set procedural detail to 0 or 1. Applies to Unlit, MatCap and LODs. |
| `preview S focus U V RADIUS` | Pick a visible surface in the active Lit viewport. U and V are measured from the top left in [0,1). RADIUS is the maximum blur in render pixels (0 to 64). The preview changes only after the depth sample succeeds. |
| `preview S focus` | Poll the active session for `pending`, `miss`, `dof`, `focus_m` and `radius_px`. A sky miss preserves the previous settings. |
| `preview S lit FLAG` | Select Lit and reset the preview masks, including the startup AA gate. An explicit non-off AA launch setting enables that gate. Use 0 for Lit without RT GI, 1 for Full lit. |
| `preview S shadows` | Read the active editor's directional shadow setting and page width in metres. |
| `preview S shadows MODE WIDTH` | Set `cascades`, `camera` or `feedback` and a page width from 8 to 256 m. This changes viewport settings only. Virtual modes require raster PCF shadows. |
| `preview S pass KEY FLAG` | Allow (1) or suppress (0) one pass in the live viewport. Keys are `rt_gi`, `motion_blur`, `sun_shadows`, `fog`, `ao`, `ssr`, `bloom`, `dof`, `particles`, `placement`, `terrain_detail`, `sky` `sky_fallback` and `aa`. Anti-aliasing defaults to off for scene and prefab previews. Allowing a pass honors the scene and renderer settings. |
| `preview S matcap_water FLAG` | Show or hide the water surface in MatCap. |
| `preview S map_layer KEY` | Select a World Map channel, including `clouds`, `cloud_cover` and `cloud_convection`. |
| `preview S matcap FINISH ANGLE RELIEF` | `clay`, `silver` or `terracotta`. Light angle from -180 to 180 degrees. Relief from 0.5 to 4. |
| `preview S grid VISIBLE CELL EXTENT` | Active session only. Set the ground grid visibility (0 or 1), cell size in metres (0.05 to 50) and half-extent in cells (2 to 512). Cell size also sets move snapping. These workspace preferences persist across launches. |
| `preview S overlay FLAG` | Set to 0 to see the surface while painting, or 1 to show the active channel. |

To inspect the same surface under a different light, save the original
`preview` reply, select MatCap and turn off the channel overlay. Check
`render` after the viewport updates. Restore the saved settings afterwards.

```sh
python tools/editor_tcp.py 49321 preview 3
python tools/editor_tcp.py 49321 view 3 matcap
python tools/editor_tcp.py 49321 preview 3 overlay 0
python tools/editor_tcp.py 49321 preview 3 quality .75 0
python tools/editor_tcp.py 49321 preview 3 matcap silver -90 2
python tools/editor_tcp.py 49321 render 3
python tools/editor_tcp.py 49321 pixels 3 .25 .25 .75 .75
```

The ray panel uses the same actions as **View → Ray scene**. Changes require
an authenticated active work unit. `inspect` without arguments and `stats`
are queries. `VIEW` accepts `lit`, `layers`, `base`, `probe`, `diffuse`,
`metallic`, `roughness` or `emissive`. `CELL` accepts `off`, `auto`, `2`, `4`
or `8`. The opening fraction is an integer percentage from 0 to 100.
`RADIUS` is 0–32 whole 32 m tiles around the pivot tile, default 7.

Changing the draft never builds geometry. `pending=1` indicates an unapplied
cell size, radius or opening setting. `unsaved=1` means the published
geometry has not been saved. A load refuses to discard it. The `generation`
on both replies identifies the uploaded asset in this renderer instance.
After a forced rebuild, wait for the next rendered frame before checking
the device's `world_rev`. See [offline placement hulls](rt_placement_hulls.md).

For thumbnails choose `sphere`, `cube` or `plane` as `SHAPE`. Find the project material
GUID with `asset`. The material must be loaded in the current scene. In the
Material panel, **Open preview** and **Save thumbnail** perform the same
operations. The preview uses fixed lighting and a 256 × 256 sRGB target.
Only saving downloads pixels. After `show`, poll `thumbnail S` until
`ready=1`. A save request must match the displayed GUID and shape. Poll
again after `save=pending` until `save=saved` or `save=failed`.
The editor resolves the destination from the registry and checks the
source GUID before replacing `<name>.material.png`. A changed material
mapping invalidates the preview. The UI also offers **Save as...** for
a manually chosen PNG. The TCP command takes no filename.

Use `rayscene` before and after a view switch to detect ray-scene updates.
`world_rev` advances on builds, transform updates and clears. `texture_rev`
tracks changes to slots used by the ray scene, including streamed opacity
changes. `binding_rev` also counts unrelated texture activity. A static
island can change that last counter while retaining its ray scene.
`ready=1` means the device has a usable acceleration structure. A MatCap
view can retain it while ray tracing is idle. Another viewport can replace
it. `supported` and `omm_supported` describe device capabilities. Use
`ray` or `trace` separately to pick editable geometry.

Use `view` for the authored look and `render` for the current preview.
For example, the scene may save `ssr=1` while the Unlit editing profile
has `enabled=none`. The available profiles are `full`, `editing` and
`helper`. The feature list combines the preview pass configuration with
the runtime switches for bloom, motion blur, DOF, SSR and fog. Other
entries report the pass configuration for cascaded shadows (`csm`),
terrain detail, procedural placement, motion vectors and particles.
The render graph can still skip work depending on inputs and visibility.

`target` is the output texture size, which a helper view can share with
other viewports. `scale` is the configured linear render scale. The
internal resolution may differ with dynamic scaling or reconstruction.
Like `pixels`, `render` requires a fresh offscreen frame.

Compare the `size` and `fnv` fields to spot spatial changes even when
the RGB averages stay the same. `fnv` is 64-bit FNV-1a, in lowercase hex
without leading zeroes, over row-major R, G, B bytes. It ignores alpha.
Compare settled frames at the same camera and resolution. Animated effects,
jitter and streaming can change the fingerprint from frame to frame.

Use `pixels` for image checks on demand. It reads the 8-bit RGB output
before ImGui composition. Values are stored display codes in [0,255].
Both `view` and `pixels` report the rendered `terrain` layer. During world
channel painting the ecotope, density or coverage overlay takes precedence
over albedo or MatCap when enabled. Use `preview S overlay 0` to see
the base layer without leaving the tool.
The primary F5 view (`view S lods`) shows the actual terrain patch grid
alongside mesh LODs. It reports `terrain=lods` even during channel painting.
A view change can report `pending` until the next render. A debug viewport
that omits live terrain reports `none`.
The normalized rectangle refers to the same viewport as `region`. A live
viewport can render at a lower resolution than its UI rectangle. Docked
debug views can include gizmos. The query requires a freshly rendered
offscreen target, so direct swapchain views can return `no_preview`.
Allow a few frames after a view or resolution change. Check the returned
`frame`, `view`, `terrain`, `profile` and `scale` alongside the RGB values.
The editor rounds the requested bounds outward and clips to whole pixels
inside the viewport. The zero-based `origin=X,Y` is relative to the top
left of the output texture. Together with `size=WxH` it identifies the
exact crop for comparison with a full capture. A crop with no whole pixels
returns `empty_region`. Only the crop is copied, up to 16,777,216 pixels
per request. Larger crops return `unsupported_extent`. Readback still waits
for the GPU. Exclude these requests from frame-time benchmarks.

Start asset searches at cursor zero. Repeat with the returned `next` while
nonzero, including when a scan returns `guid=none`. Use the GUID for identity.
The kind and basename are percent-encoded display labels. Check `truncated`
before using a label. Restart scans after registry changes. The CLI takes
the term first and an optional `--cursor`. The plain ASCII form keeps
percent signs literal. Text matching folds ASCII case only. No request
runs a disk rescan.

### Checking scatter placement

With the scene Scatter brush active, use `python tools/editor_tcp.py 49321 scatter 3 -415 -8801`.
The mask is a local value from 0 to 1. The accepted count covers the
whole 128 m preview tile after the graph and cross-tile spacing filter.
The candidate count includes the editor preview cap. These are preview
results, which can differ from the live game's streamed instances.

* `preview=ready` means the tile is resident. A fully erased mask can
  still have a resident tile.
* `preview=empty` means no stamps overlap the tile.
* `preview=outside` means painted but outside the nearest 16 preview tiles.
  The reply includes the same bilinear mask value as a resident tile.
  Only the four texels around the query point are reconstructed. The
  query leaves preview focus unchanged and omits the placement counts.

On the World Map, amber shading shows an overview of the authored
density. Fine strokes can fall between samples at wide zoom. Dots show
nearby placements, sampled by stable ID when zoomed out. Hover or use
the TCP query to get the full-resolution mask and available tile counts.

The last stamp sets the preview center during a stroke and after release.
Moving the camera target into a different 128 m tile resumes camera tracking.
A cancelled stroke restores the previous focus. Focus is local to the editor
session and does not change the stored paint or move the camera.

A dirty preview returns `not_ready` until the editor refreshes it. Keep
the overlay visible or open the World Map in Scatter mode. The same
readout appears when hovering over the terrain in either view.

### Find the nearest placement

Use `nearby S X Z R` with Scatter active. It counts accepted preview
points within a horizontal radius of R metres, including the boundary.
It searches across tile edges after the spacing filter. A query leaves
the preview center, graph trace and selection alone.

```sh
python tools/editor_tcp.py 49321 nearby 3 -415 -8801 4
python tools/editor_tcp.py 49321 inspect 3 .3 .51 --nearby 4 --pixels
```

With a hit, `nearest` is the current zero-based **Trace #** in the
Placement Graph. Exact ties use the first trace entry. The reply
includes its XYZ `position`, `prototype`, tile-local `candidate` and
the 128-bit `stable` ID, printed as the four trace words without spaces.
Use that ID to compare undo, redo or a replay. The trace index can move
when the accepted set changes. Prototype numbers belong to the placement
graph. Use `resolve` only with a project asset GUID.

With no hits, the reply includes `count=0 nearest=none`. If `limited=1`,
the preview covers the nearest 16 painted tiles to the focus or, for a
graph that bypasses the mask, a single patch around the camera target.
Other tiles may contain closer points. These results refer to the
placement preview and exclude GPU-only runtime instances. When the
mask is disconnected, `nearby` still inspects that patch. Mask sampling
and painting return `no_mask` and leave existing strokes intact.

### Inspect and rewire the active Placement Graph

Drag from an output on the right of a node to an input on the left of
another node. The target gets a ring as the cursor crosses it. Dropping
on a connected input replaces its wire in one undo step. Release on
empty space to cancel. Select a wire and press Delete to disconnect it.
The **Brush...** menu holds presets, tip, pressure, radius, strength
and spacing. Use the wheel or drag with the middle button to pan.

Over authenticated TCP, start with `graph S` and follow each `next`
until zero. The CLI accepts `--cursor`. Each row includes the active
`graph` ID, a graph-local `node`, its registered `type`, `xy` position and comma-separated
`inputs` and `outputs` (`none` for an empty list). Graph node IDs are
independent of scene selection. Use the IDs and pin names from your
own graph. For example, on a fresh terrain Scatter graph with ID 1,
node 3 is Accept and node 2 is Density.

```sh
python tools/editor_tcp.py 49321 graph 3
python tools/editor_tcp.py 49321 graph 3 --cursor 3
python tools/editor_tcp.py 49321 wire 3 1 3 density
python tools/editor_tcp.py 49321 wire 3 1 3 density 2 out
python tools/editor_tcp.py 49321 undo 3 scatter
```

The example connects Density directly to Accept and then restores the
painted density mask. A query returns `from` and `output` or `from=none`.
Check `changed=1` before undoing a scripted edit. Repeating the same
connection or clearing a vacant input leaves history alone. A different
active graph returns `stale_graph`. Bad pins, self-links and incompatible
types return `invalid_pin`. A cycle returns `invalid_graph`. Rejected
connections preserve the original wire and redo history. You can edit
an incomplete graph, but the preview needs its required inputs connected.

### Edit numeric controls

Select a node in the graph to expose its properties. Each slider drag
is one Scatter undo step. The following commands list the numeric controls
on Density, read the current value, then adjust Density and Accept.

```sh
python tools/editor_tcp.py 49321 knob 3 1 2
python tools/editor_tcp.py 49321 knob 3 1 2 value
python tools/editor_tcp.py 49321 knob 3 1 2 value 0.49
python tools/editor_tcp.py 49321 knob 3 1 3 scale 0.99
python tools/editor_tcp.py 49321 undo 3 scatter
```

Undo restores the Accept scale and leaves Density at 0.49. A listing
returns comma-separated names or `none` for nodes without registered
numeric controls. A named query returns `type`, `value`, `step` and
optional inclusive `min` and `max`. Supply one number for `float` or `int`, two
for `vec2` or `ivec2` and three for `vec3`. For example, Grid accepts
`cells 8 12` as a pair of integers. An unknown name returns `invalid_knob`.
Wrong width, fractional cell counts and out-of-range values return
`invalid_value`. Repeating the current value returns `changed=0`.
Neither rejected nor unchanged edits consume undo or invalidate redo.
The command only accesses registered numeric controls. It cannot change
asset references, scripts or arbitrary attributes.

### Choose the Scatter terrain

Select the Terrain node to see the active source. **Scene terrain** samples
the loaded scene heightfield. To use a painted terrain group, select that
group in the scene and choose **Selected terrain group**. **Analytic hills**
reveals the origin, size, resolution, amplitude, frequency and noise seed.
Switching back to live heights preserves those settings and the paint stamps.

For a Terrain node with ID 14 the following sequence inspects the binding,
previews analytic hills at 88 samples per axis and restores the scene.

```sh
python tools/editor_tcp.py 49321 source 3 1 14
python tools/editor_tcp.py 49321 source 3 1 14 analytic
python tools/editor_tcp.py 49321 knob 3 1 14 resolution 88
python tools/editor_tcp.py 49321 source 3 1 14 scene
```

Use `source S GRAPH NODE group ID` with an existing terrain group ID.
The reply includes `source`, `available`, `changed` and, for groups, `group`.
A missing binding reports `available=0`. Choosing a missing source returns
`missing_source`. With a live binding the Terrain node lists no analytic
controls and named requests return `inactive_knob`. The noise seed is
edited in the UI. Each change uses Scatter history. Undo and redo keep
the inspector open when the same node remains in the active graph.

### Edit Scatter prototypes

Select the Prototypes node. Each row holds a mesh reference, a relative
pick weight and a spacing radius in metres. The placement kernel accepts
one to eight rows per layer. Saving keeps the exact number and order of
the rows. Removing a row shifts the remaining references, weights and
radii together. Choose the mesh reference in the inspector.

Use the node ID returned by `graph`. With Prototypes at node 5 and two
initial rows, these commands add a third row, adjust it and remove it.

```sh
python tools/editor_tcp.py 49321 prototype 3 1 5
python tools/editor_tcp.py 49321 prototype 3 1 5 add
python tools/editor_tcp.py 49321 prototype 3 1 5 2 1.5 0.5
python tools/editor_tcp.py 49321 prototype 3 1 5 2 remove
```

Rows are zero-based. Use weight 0 to 100 and radius 0.05 to 32 m.
Replies give `rows`, `row`, `weight`, `radius` and `changed`. Adding
returns the new row. Removing returns the row at that index or the
new last row. Read indices again after a removal or undo. The last row
cannot be removed. This and a ninth addition return `row_limit`.
A missing row returns `invalid_row`. Each edit uses Scatter history.
TCP never sends mesh paths.

### Arrange nodes

To arrange nodes, drag the node body or run
`python tools/editor_tcp.py 49321 graph 3 --move 1 2 278 82`.
Coordinates refer to the top left of the node in canvas pixels, independent
of pan. TCP accepts coordinates between -1,000,000 and 1,000,000 on each
axis. A move returns the updated node row with `changed=1`. Repeating
the position returns `changed=0`. Layout edits preserve cached Scatter
tiles and participate in `undo S scatter` and `redo S scatter`.

### Trace a placement while painting

In Scatter, **Shift-click a dot** on the World Map or in a viewport.
A ring on the map and a cross in the viewport follow the placement.
Choose **Graph trace** in Tool Settings to inspect the field program.
You can also enter a zero-based **Trace #** directly in the Placement
Graph. The pin follows the stable ID through a resort, erase and undo.
It leaves scene selection, brush history and the saved map alone.

```sh
python tools/editor_tcp.py 49321 pin 3 map -414.07141 -8801.708 4
python tools/editor_tcp.py 49321 pin 3
python tools/editor_tcp.py 49321 pin 3 value 0
python tools/editor_tcp.py 49321 pin 3 clear
```

`pick` takes the same normalized UV coordinates as `ray`. It needs a
visible primary 3D viewport with the placement overlay enabled. `map`
uses world XZ in metres and the same zoom range as the World Map
(0.00001 to 4096 pixels per metre). It works with the panel closed.
Both target the closest sampled dot center within seven UI pixels.
Ties favor the first trace entry. An empty click or `no_marker` leaves
the previous pin in place. Use `id` to reach an accepted point even
when zoom or marker sampling hides it.

`state=ready` includes the current `index`, `stable`, `prototype`,
`candidate` and XYZ `position`. `state=missing` retains the ID if the
placement disappears or its preview tile leaves memory. It resolves
again when the point returns. Clearing the pin, changing graphs or
loading another scene releases the ID (`state=none`).

`value 0` returns the first instruction's `slot`, `total` instruction
count, editor `node` (-1 if unmapped), scalar `value` and `stable` ID.
A node can emit several instructions. Read through slot `total - 1`
and check the ID on each reply if another user can change the pin.
Queries use the live graph and the pinned tile's paint mask. An absent
point returns `no_trace` and an out-of-range slot returns `invalid_cursor`.

### Check placement dots in a screen region

Use `python tools/editor_tcp.py 49321 markers 3 0 0 .5 1` to inspect the
left half of the primary viewport. The result counts accepted point centers
in the rectangle and the subset shown as placement dots. It clips centers
to the camera depth range, includes the top and left edges, and excludes
the bottom and right edges. Dots overlay the scene even if another surface
occludes the point. The query excludes rejected points, the picked cross
and the 2D World Map.

The viewport samples by stable ID across the entire preview, targeting
about 4,000 accepted markers. A sort change does not shift the sample.
The `order` fingerprint starts at 14695981039346656037. For each shown
marker in trace order, XOR each of its four unsigned ID words in turn
and multiply after each word by 1099511628211 modulo 2⁶⁴. Use it to compare
a stroke and its redo at a fixed camera. The `limited` flag has the same
meaning as for `nearby`. A hidden overlay returns `no_overlay`. A pending
preview returns `not_ready`.

### Inspect GPU cost

Use `gpu` for a single frame time. Add `--passes` to retrieve the individual
timers as JSON, in execution order. Run this after the camera settles.

```powershell
python tools/editor_tcp.py 49321 gpu 3
python tools/editor_tcp.py 49321 gpu 3 --passes
```

`frame` identifies the submitted frame. `read_at` is the later editor frame
that handled the request. The view, profile and scale describe the primary
preview when `frame` was submitted. Times cover the whole editor GPU frame,
including the UI. They cannot isolate the cost of a screen rectangle.
Async passes may overlap. Use the measured frame `ms` for total GPU time.

The query reads existing timestamps without enabling extra instrumentation,
waiting for the device or copying pixels. Unavailable frame timestamps or
a missing primary preview return `no_timing`. A device can supply frame time
with zero valid pass pairs. Each timer row reports `frame`, `index`, `ms`,
a percent-encoded `name` and `truncated`. Timer capacity can limit coverage.

The editor holds one snapshot. A new successful `gpu S` replaces it. Pass
queries can span multiple editor frames and never refresh the snapshot.
A replaced frame returns `stale_frame` and an out-of-range index returns
`invalid_cursor`. The CLI fails if another client replaces the snapshot
during a read. Retry the whole inspection to get a consistent frame.

### Gallery, navigation and inspector actions

Use an authenticated active session with actions enabled. Replace `S` with
the scene generation from `state`. Editing the project requires
`--editor-tcp-project` as well. A queued world change completes at the
next safe frame boundary. Query again before selecting a bay.

| Request | Effect |
|---|---|
| `gallery S` | Read the loaded page, asset count, selected GUID, exclusive state, camera distance and focus. |
| `gallery S open` or `gallery S page INDEX` | Load a page into the live viewport. Page indices start at zero. Auxiliary files are written only with project writes enabled. |
| `gallery S pick INDEX` | Select a loaded model by its zero-based reference index on the current page. Empty or failed bays cannot be selected. |
| `gallery S frame` or `gallery S all` | Use the same camera fit as F and Shift+F. Query after the next visible gallery frame. |
| `gallery S place INDEX` | Place and save a reference at the scene camera pivot using the original scale. Requires a clean scene and project writes. End the work unit to release the pending rebind, then read the new scene generation. |
| `gallery S close` | Return to the live scene. |
| `flags S NODE` | Read enabled, static and channel state. |
| `audio-source S NODE` | Read the authored volume, spatial mode, autoplay, distance limits and sound slot count. Mixer playback is separate. |
| `audio-source S NODE spatial BIT` or `audio-source S NODE play_on_load BIT` | Set an Inspector checkbox in an active work unit. |
| `audio-source S NODE FIELD NUMBER` | Set `volume` (0–16), `min_distance` (0–1000 m) or `max_distance` (0.01–10000 m) with normal undo. An unchanged value adds no history. |
| `flags S NODE enabled BIT` or `flags S NODE static BIT` | Set a node property with normal undo. |
| `flags S NODE receive INDEX BIT` or `flags S NODE emit INDEX BIT` | Toggle a light channel at index 0 through 31. |
| `layered S BASE_MATERIAL_INDEX NEW_NAME` | Create and bind a separate layered asset on the selected mesh. Requires project writes. |
| `nav S open` or `nav S` | Open Navigation or query the current agent, collection and page set. |
| `nav S agent HEIGHT RADIUS STEP SLOPE` | Set agent dimensions in metres and slope in degrees. |
| `nav S center X Z` or `nav S terrain BIT` | Set the working area or toggle terrain inclusion. |
| `nav S include` or `nav S block` | Add selected geometry as a surface or obstacle. |
| `nav S portal AX AY AZ BX BY BZ` or `nav S bridge AX AY AZ BX BY BZ` | Add a connection or a walkable span. |
| `nav S build` or `nav S publish` | Preview a cook or publish the recipe and pages. Publishing requires project writes. |

### Editor window pacing

The editor requests Immediate with no CPU cap by default.


Use `pacing S` to read the current session before changing it. For
example, `python tools/editor_tcp.py 49321 pacing 3 mailbox 90` requests
Mailbox and a 90 FPS limit. Supply both fields or omit both. Valid modes
are `fifo`, `mailbox`, `immediate` and `relaxed`. FPS is an integer from
0 to 1000. Zero removes the CPU cap. Immediate and relaxed FIFO may tear.

The reply includes `requested`, `active`, `limit`, `benchmark` and `pending`.
The window applies a mode change at the next frame boundary. Query again
until `pending=0` and check `active` for the driver's actual selection.
If a mode is unavailable, the driver can fall back to another one.
`benchmark=1` means that the host bypasses the CPU cap for this run.
These settings apply across viewports and leave scene assets untouched.

### Scheduling

The editor starts one request per frame in arrival order. Background
`anim` requests have a dedicated slot. Live commands, registry queries
and session controls share a second slot and can proceed while a clip is
being parsed. A request to an occupied slot returns `busy`. The same
response can also mean an active gesture,
dialog or text field. Wait for channel loading after `not_ready`. Recheck
the document after `stale_scene`. Queued work expires after five seconds.
A disconnect can lose a reply to an applied edit. Check state before
deciding whether to repeat it. There is no console or script execution.

One nonblocking worker services up to four clients. Each has 4097 bytes of
input space including LF and 4096 bytes of output space. The worker processes
up to eight lines per client per pass.
Deadlines are 30 seconds idle, five seconds to finish a partial line
excluding server pauses, and five seconds without write progress. Shutdown
joins the worker before editor teardown.

## Level pages

The editor opens [private Level workspaces](world_pages_cli.md) independently
of the loaded world. Use `v2 levelpages S` followed by the operation below.
Here `S` is the editor scene token, `WS` and `ATTEMPT` are full 32-digit
hex IDs, and `X Z` are signed page coordinates. No operation accepts file
paths, secret keys or a remote host.

| Operation | Meaning |
| --- | --- |
| `status` or no argument | Panel state, busy flag, counts and last action outcome. |
| `selection` | Workspace, attempt, coordinates, cached snapshot, dirty flag and `mergeable` for the whole group. |
| `service` | Connection, last head, lease count, own fence, watching and first notice ID. |
| `placement` | Working node GUID, XYZ metres, parent-local flag, review token and linked page count. |
| `select-node WS NODE` | Select a working node by full GUID on the current page. |
| `position WS REVIEW X Y Z` | Apply one position edit. For a root the whole subtree follows to the destination page. |
| `review-group WS X Z` | Review the applied undo groups linked to the selected page. |
| `group-at REVIEW N` | Inspect linked page N in the current group, including signed coordinates, base snapshot and generation, before and after node counts and the changed flag. |
| `commit-group WS REVIEW` | Freeze all reviewed pages together, with known exclusive fences. |
| `open`, `close`, `refresh` | Show, hide or refresh the panel. Explicit refresh checks the selected placement in an adjacent [private checkout](asset_udp.md). Inspect status for `asset_verified`, `asset_partial` (32 MiB budget), `asset_missing` or `asset_error`. |
| `workspace WS`, `page WS X Z`, `compare ATTEMPT` | Select a private workspace, cached page or pending change. |
| `connect NAME`, `disconnect` | Use a same-user local service. |
| `sync WS X Z REVISION` | Fetch an exact revision. |
| `undo WS`, `redo WS` | Apply one complete local undo group. |
| `commit WS X Z` | Freeze the changed page currently under review. |
| `commit-light WS X Z GOAL` | Freeze a page with a goal and enable automatic merging at submit. |
| `commit-group-light WS REVIEW GOAL` | Freeze the complete reviewed group with the same merge policy. |
| `checkout-light WS X Z HEAD` | Check out with assets and an advisory lease. The same project and authorization checks apply. |
| `shelve WS ATTEMPT`, `submit WS ATTEMPT` | Shelve or submit the selected change. |
| `shelves WS`, `next-shelves REVIEW` | Load the first or next page of visible shelf keys. |
| `shelf`, `shelf-at N` | Get the current shelf review and list count, or the owner, attempt and recipient at zero-based index N. |
| `review-shelf REVIEW N` | Read one immutable proposal from the current list. |
| `share-shelf REVIEW RECIPIENT`, `unshare-shelf REVIEW RECIPIENT` | Grant or revoke access to the reviewed shelf you own, using the recipient workspace GUID. |
| `apply-shelf REVIEW` | Recheck access and replay the reviewed shelf as one private, undoable edit. |
| `merge WS ATTEMPT` | When `mergeable=1`, combine independent edits in one local undo group. Expect `outcome=merged`. A conflicting field or changed working copy prevents the merge. |
| `keep-local WS ATTEMPT`, `take-incoming WS ATTEMPT` | Resolve the entire selected group. Take incoming discards the reviewed local version. |
| `checkout WS X Z HEAD` | [Check out with assets](asset_udp.md) on the connected local service. Requires project writes, operator configuration and a clean workspace. Use the head from `service`. Wait for `checked_out` and query `service` for the fence. |
| `reserve WS X Z TTL`, `exclusive WS X Z TTL` | Request a lease for the selected page, for 1 to 3600 seconds. |
| `renew WS X Z FENCE TTL`, `release WS X Z FENCE` | Use the exact returned fence. Renew once or release the reservation. |
| `hold WS X Z FENCE TTL` | Renew now and then every TTL/3 seconds while the panel stays open on this page. Expect `holding`. Loss produces `lease_lost`, disconnects and preserves private edits. A manual renew stops automatic renewal. |
| `preview WS ID` | Read the latest matching inbox item into the isolated file preview. A stale registry or invalid file returns `outcome=deferred`. |
| `watch WS X Z POLICY`, `unwatch`, `dismiss WS ID` | Watch the cached snapshot with `notify`, `refresh` or `ignore`, stop watching, or dismiss an inbox row. |

For [light mode](world_pages_cli.md#light-mode), pass the goal as a single
quoted argument to `tools/editor_tcp.py`. Raw TCP clients percent-encode
spaces (for example `Clear%20trail`). The checkout mode and commit mode
are independent. Submit the immutable attempt with `submit WS ATTEMPT`.
A blocked light attempt is also a private shelf under that ID. Check
`status` for local comparisons even after successful publication.

Use `placement` after selecting a node or reviewing a group. Pass the
returned `review` as `REVIEW` while that view is current. Changing
selection or refreshing the view invalidates the token. Position
values are double-precision world metres for roots and parent-local
metres for children. An unconfirmed position in the UI blocks competing
commands until the user applies or resets it.

Before a group commit, check each index from zero through `linked - 1`
with `group-at` using the same review token. Compare `before` and `after`
to catch deletions. A rename or transform can set `changed=1` with equal
counts. A stale token returns `stale_review`. An index outside the reviewed
list returns `missing_page`. The query leaves selection unchanged.

For [shelf recovery](world_pages_cli.md#recover-a-private-shelf), wait for
`outcome=listed`, then read `shelf` and `shelf-at N`. Check that their
`review` tokens agree before calling `review-shelf`. After `outcome=reviewed`,
query `shelf` again and use its **new** token. Verify owner and attempt
before applying or sharing. Grant and revoke refresh the list and clear the
selection. A missing grant, stale review, local edit or mismatched page
base prevents import. Keys and counters are the only shelf data returned
over TCP.

The status, selection, service, placement, group-at, shelf and shelf-at queries are
separate to fit bounded replies. Other operations require active work.
Position edits, sync, undo, redo, both commits, shelve, share-shelf,
unshare-shelf, apply-shelf, submit, resolution,
leases, starting a watch and dismissing notices also require
`--editor-tcp-project`. The explicit TCP verb and exact identifiers replace
mouse confirmation. Wait for `busy=0` before sending another command.
An initial `busy=1` acknowledges queued work only. Read the resulting
`outcome` and refresh the selection and service queries before relying on
any returned identifiers.

## Repeat the mouse test over TCP

Build `EditorTcpTests` and run `ctest -R editor_tcp` for the CPU protocol
and loopback tests. To compare [brush input](editor_brush_interactions.md)
in the actual editor, use a fresh project copy with reachable terrain and a
scatter domain, a fresh log filename and the shared pipeline cache.

```sh
python tests/editor_tcp_replay.py <Editor> <project-copy> <scene.tour> <new-log> --nodes 55 56 --range-end 60 3 --paint -415 -8801 -375 -8801 --asset Trees_Octahedral
```

Replace the example nodes, expected range size, asset term and map coordinates for
your scene or omit those checks. The hidden run uses private preferences
and discards on exit. It injects any requested marquee gestures followed
by brush pointer input, then repeats the checks through a real authenticated
socket on the same document.
It compares changed entry counts, height, scatter mask, tile acceptance
and channel bytes at the pointer contact. It samples again after undo,
redo and a second undo. Use a map location where the brush changes both
the height and mask. These point checks cannot establish equality across
the entire stroke.

Add `--profile` to print CPU times grouped by pointer action and TCP
command after verification. The report lists the slowest frame per group
so you can find it in the log. See [brush timings](editor_brush_interactions.md)
for how screenshots, presentation changes and nested timers are counted.

Add `--check-path` to send [simulated HID pen reports](tablet_pen_input.md)
through SDL and the viewport. The replay verifies hover, four pressure and
tilt samples, lift and exit, then repeats the stroke in one TCP request. With `--paint`
this also checks a bent path between the given endpoints. Leave room on
both sides of that segment for a lateral offset of 25% of its length.
The test rejects a path with an out-of-map middle contact, samples all
four map positions through undo and redo, and checks a half-pressure dab.
It then interpolates 64 pressure contacts along the same route, checks that
an invalid final contact cancels the entire request, and verifies that the
valid request takes one undo per tool.

Add `--check-presets` with `--check-path` and `--paint` on a disposable
project with the stock brush presets and a placement graph. The test
cycles through eight presets, checks pressure isolation across tool
switches and verifies all four contacts after undo, redo and undo. It then
sets up a fixed 96-degree chisel on each tool, including depth masks
where supported, and checks the customized strokes against their history.

Add `--check-pixels NEW_DIR` with Pillow installed and a stable MatCap
view where sculpting and channel painting are visible. Use a fresh
directory for each run. The pointer replay saves 12 full viewport PNGs
across the three tools. The test compares the full RGB images before and
after undo and redo. The TCP replay checks two corner pixels, two
contact regions and a strip around the stroke before and after each
gesture, then after undo, redo and a second undo. It compares all 75
sets of RGB statistics and fingerprints with the pointer captures.
It also projects the recorded brush contacts and the hits of a 3×3 Unlit pick
grid back to the viewport within one input pixel. Scatter
markers are drawn later by ImGui. The pointer replay Shift-clicks a
visible Scatter dot when one is available. The TCP client picks the same
viewport coordinates, compares the stable ID, trace index and instruction
values, then checks the pin through undo and redo. Keep animated detail
out of the RGB comparison.

Add `--present mailbox` to request Mailbox during the whole hidden run.
Other choices are `fifo`, `immediate` and `relaxed`. Omitting this option
keeps the editor default. The script prints the requested mode and the
active mode reported over TCP. On a fast machine, Mailbox can reduce the
time spent waiting for a frame boundary between queries.

The hidden TCP replay starts with 1,810 measured frames. After the pointer
phase, each authenticated command keeps at least 256 frames available
for the next check, up to 8,192 measured frames in total. This lets the
client compare captures while the editor keeps rendering. Idle sessions
still exit automatically. Interactive sessions and ordinary fixed-cycle
brush benchmarks keep their own timing.

Add `--check-pacing` to switch through all four presentation modes,
verify a fresh Unlit region after each change and restore both settings.
This replay checks configuration and swapchain changes. Measure FPS
limits separately in an interactive session.

Add `--check-ray-cache` on a static scene with live ray tracing in Lit.
The replay alternates Lit and MatCap six times. It checks that the
acceleration structure stays ready and its world and texture revisions
stay fixed after the first Lit frame. Run this check on a ray-query
device with no concurrent world edits or opacity streaming.

Add `--check-box` to test inspection, paging, replace and additive
selection using the two rectangles above. The hidden editor starts on
World, then sends a single-frame drag, a two-frame drag and a Shift-drag
through the viewport input handler. Extra motion after release checks
that each rectangle ends at the button-up event. After the brush replay
the TCP client repeats those gestures and compares all selected IDs in
order, the primary node and the Inspector page. Keep the viewport and
scene fixed. The first rectangle must contain at least one mesh, the
second must add one, and each must contain at most 768 nodes within
the replay frame budget. The test inspects the primary
node before and after clearing selection. With `--asset` it also checks
the enclosing reference GUID against the project registry when present.

Combining `--check-frame A B` with `--check-pixels NEW_DIR` also prints
two `Overview pixels` fingerprints per mode and scale after Frame All.
Compare these lines across runs with the same project, camera, GPU and
editor layout. The test visits Unlit, LODs and MatCap at 0.5, 1 and 0.75
with procedural detail disabled, then restores the previous settings.
The editor's GPU Scene task/mesh path can skip meshlets whose expanded
bounds miss every pixel center in the internal render target. Lit preview
uses the current projection for depth, color and motion. The previous
visibility mask only divides work between depth phases. The check leaves
CPU selection and projected boxes unchanged. Wireframe and profiles that
allow MSAA skip this test. No minimum object size is required.

On a renderer with pass timestamps, add `--check-gpu` to exercise the
snapshot across full Lit and editing MatCap. With `--check-frame` it also
samples the overview. The replay verifies the Main timer, repeated reads,
out-of-range requests and stale frame rejection.

Use `--check-overview` to frame the scene, sample the first four pages
and the tail of a large rectangle, then verify the selection count and
primary node after replace and Shift-add. This requires at least one
visible mesh and works with more than 768 hits.

For a camera looking into a dense green or brown forest, add
`--check-foliage`. The test toggles procedural detail over a Clay preview.
It checks that placement is active, that vegetation changes the central
region and that packed tree metadata does not show through as saturated
blue. Skip this color check for water, blue-tinted biomes and sparse views.

Use `--check-workspaces` with `--paint` at a point with two or more available
ecotope rows and a different initial mix from `0:128,1:127`. The replay
leaves a stroke unsaved while switching between the scene, animation,
graph and project workspaces four times. It checks stale command rejection,
the active brush, channel data, undo and redo.

Add `--check-scatter-history` with `--paint` to stress a long World Map
session. Leave 80 m of editable landscape around the first point. The
test finishes with 72 alternating lines of 127 stamps each and verifies
undo and redo around the former 8,192-stamp cutoff. Use a disposable
project with a fresh mask. These lines exceed the 50 stored history
states and the test keeps them in the temporary session until exit.
The 16-tile preview window limits resident placement cells only. All
authored stamps remain in the document and its recovery file.

Scatter recovery groups up to 256 consecutive points that share an
erase mode and brush definition in each `place.paint` row. It records
the position of each point and any change to radius, strength or tip
angle. Reloading preserves the order of the dabs, including erasers.
Use a current editor to reopen these files. Earlier builds may skip
grouped points or pressure changes and lose paint when saving again.

Add `--check-scatter-focus` with `--paint` to require a visible viewport
stroke with a traceable placement and to repeat the pin test across
the World Map, viewport and stable ID. Aim at the first map contact.
The test moves a second dab 52 m west, checks the same trace through
eraser and undo, then replays a 64-contact Scatter path in both directions. Allow 1,120 m on either side of the first X
coordinate and 160 m either side of Z. Each run checks that the endpoint
remains visible after release and redo, even after querying the other end.

Add `--check-wiring` on a disposable default Scatter graph to include
the focus check, enumerate graph nodes, rewire the density input,
reject type mismatches and cycles, then compare the restored placement
count, stable ID and graph values. This also exercises disconnect and undo.

Add `--wide-paint` with `--paint` to replay a maximum-radius line for
density, ecotope and coverage separately. Choose a start point surrounded
by editable terrain with room for at least 2.5 radii on either side.
The test centers each line on the first X coordinate and offsets Z by
minus 3/16 of a radius. It prints seven RGBA samples and checks the full
sample replies after undo, redo and a second undo. With two or more
palette entries it also tests an equal mix of rows 1 and 0, smoothing
at its edge, and source restoration. Choose a point where those edits
are visible and the terrain extends past the tip. On Highlands the
example above straddles the 1 km tile edges at X = -1000 and X = 0.
Use `--wide-paint 8` to repeat each line eight times. The default with
the flag is one and the maximum is eight within the hidden frame budget.
Repeats check the tile count and the endpoint before and after undo.
Reported times include the paint request, TCP and frame scheduling.
Sampling and undo run outside the timer. Use the brush trace for per-frame
CPU costs.

With the disposable Highlands project, add `--check-operations` and use
`--paint -415 -8801 -375 -8801`. This checks the mixed palette, density and
coverage operations against the World Map mouse samples, including a
closed path that crosses itself. The 500 m brush places 65 dabs at 50 m
intervals. Each path is one undo item even when a later contact overlaps
a freshly cut hole. The test checks the mask and explicit palette rows at
each turn, then verifies undo and redo. It reports six request durations
including TCP and frame scheduling.

Use `--check-reopen` on a disposable .tour to reload it twice through the
editor's open command before the first mouse gesture. The test enables
strict resource checks, compares the number of registered textures across
all three imports and rejects a TCP command for the previous scene.

Use `--sculpt-session` with the Highlands start to accumulate 64 raised
paths with a 128 m radius. The replay compares the 261,882 height overrides
in the editor's recovery file before and after cycling five history items.
It then undoes all strokes and checks that no height overrides remain.
The timings include the recovery write, transport and frame scheduling.

Use `--paint-session` with that Highlands start to accumulate 64 strokes
across a grid with 920 m between adjacent paths. The replay checks all
81 dirty tiles, samples each path center, cycles the last five undo items,
then rewinds the full stack and checks the original samples and retained
memory. The first and last 32 request timings include TCP and scheduling.
These actions stay in memory. Saving source files remains a local action.

For a longer profile, add `--mixed-drags 64` to the same Highlands replay.
This enables `--check-operations` and `--profile` and accepts 1 to 128
repetitions. Each request gets a render frame marker before timing starts.
The round trip includes transport and scheduling. Use the four CPU rows
to separate brush work from the following frame's mask upload preparation.

| CPU row | Measurement |
| --- | --- |
| `mixed/frame` | Full CPU frame that handles the stroke |
| `mixed/handler` | Time inside the paint handler on that frame |
| `mixed/next_frame` | Full CPU frame immediately after the stroke |
| `mixed/masks` | Time publishing masks on the following frame |

The handler and mask costs are already included in their respective frame
times. These measurements do not measure GPU completion. Missing markers,
unexpected intervening commands or a missing publication frame fail the run.

The optional `--sample-corner X Z` check needs a grid intersection on a
coarse heightfield with an unmasked round tip. It assumes a 12 cm raise
rounds away with fitting off and raises four samples with fitting on.
A 1 cm raise at the same spot must leave the preceding undo entry intact.
On the 40 km Highlands test copy, use `--sample-corner -400.390625 -8808.59375`.

### Lighting and the clay camera

Use the current scene token in place of S. Editing and changing the UI
require an authenticated active work session. These operations share the
Inspector's light creation, property and undo handlers.

- `lighting S point` and `lighting S spot` create and select a light.
  `lighting S range R` sets metres in [0,500]. Spot `inner A` and `outer A`
  set half-angles in degrees in [0,89].
- `lighting S faces 59` updates shadow faces on the selected point light.
  Mask bits 0 through 5 enable +X, -X, +Y, -Y, +Z, -Z in world space.
  59 disables the upward face. Use 63 for all or 0 for none. Status
  reports the enabled mask. This is separate from looking through a face.
- `lighting S bounce 1` includes the selected point or spot lamp in diffuse
  DDGI transport. Use `0` to remove it. The status reply from `lighting S`
  includes `bounce=0` or `bounce=1`. Changes use the Inspector undo history.
  See [fixed lamps](world_probes.md#fixed-lamps) for bake requirements.
- `layout S light` opens the dual view. `lighting S lens` reports validity,
  world eye, forward and full vertical field of view. For a point light,
  `lighting S face N` chooses +X, -X, +Y, -Y, +Z or -Z (0 through 5).
  `layout S single` exits the dual layout.
- With deferred-shadow visualization compiled in, `lighting S cost`,
  `affected`, `visibility`, `compare` or `off` select the corresponding
  [lighting view](editor_light_tile_diagnostics.md). Use `ceiling N`
  (1 through 96), `overlay 0|1` and `glyphs 0|1` to control the display.
- `lighting S readback 1` opts into statistics. Poll `lighting S` for
  a nonzero frame before using `tile X Y` (tile indices), `pin` or
  `compare`. `clear` removes the baseline. `readback 0` drops samples and
  the baseline and keeps a GPU-only overlay. `sorted=none` denotes an
  unresolved light.
- `lighting S performance 1` enables independent pass timing. Query
  `lighting S performance` for total GPU median and p95 in milliseconds.
  `lighting S performance 0` turns off this timing request.
- `lighting S pass GPUSceneCascadeBuild` queries one pass from that same
  rolling window without enabling instrumentation or reading tile data.
  Use an exact, case-sensitive pass name from `gpu S FRAME INDEX`, with
  the same percent encoding and up to 64 decoded bytes. `Frame` is reserved
  for the total. `samples` counts frames, including a frame with several
  dispatches only once. `pass_p50` and `pass_p95` are milliseconds after
  summing the valid intervals with that name within each frame. Missing
  names and disabled timing return `samples=0 pass=unavailable`. The
  panel filter never affects TCP queries.
- `lighting S paths` reports the camera routes on the most recent timed
  frame. For `trees`, `cards` and `opaque`, the `_mesh` and `_indexed`
  counters count layers assigned to task/mesh and indexed draws. Ground
  scatter uses `scatter_mesh` and `scatter_vertex`. Both values are zero for
  an inactive group. A canopy layer can have separate solid and card routes.
  These counts precede GPU culling. The query requires no tile readback,
  changes no settings and returns `frame=0 paths=unavailable` until a timed
  frame retires or whenever timing is off.

## Console and component selection

The square cube in the toolbar cycles Mesh, Face and Vertex. The fill
shows which part is selectable. Use File > Build or Ctrl+Shift+C for
Build. GI tools remain available through the command palette.

The Console defaults to Info. Choose Errors, Warnings, Info or Trace to
include entries up through that severity in the live pane and on stderr.
Trace includes background activity. All four levels share a bounded history
of 512 nonempty lines, each capped at 4096 UTF-8 bytes. Select freezes a
copy for text selection while the live log keeps collecting. Live resumes
tailing. Copy copies the filtered text. These levels govern editor messages,
independently of raw driver messages and the engine profiler.

With authenticated v2 actions, substitute the current scene token for
`S`. Use an active work session to change settings.

- `v2 select-mode S` reads the current mode. Append `cycle`, `mesh`,
  `face` or `vertex` to use the same commands as the toolbar.
- `v2 console S` returns the display level, first and last sequence
  numbers, and shown and retained counts. Append `level error`,
  `level warning`, `level info` or `level trace` to change the filter.
- `v2 console S next CURSOR [LEVEL]` returns one matching line after
  CURSOR. Start at 0. Carry forward each nonzero `id`. An explicit level
  overrides the display filter for this query only. The reply level is
  the returned line's severity. Decode percent escapes in `text`.
  `cut=1` means the wire limit clipped the line. An id of 0 means no
  match yet. If CURSOR + 1 precedes `first`, older lines have expired.
- `v2 console S clear` clears the retained history without recycling ids.
  Reset the cursor on editor restart.

## Prefab material weights

Use `openprefab S GUID` and wait for the asset and its preview to become
ready. Refresh the scene generation after opening the asset. Run the
following commands in an active work block. Coordinates refer to the
prefab image alone. See [the wall workflow](editor_multiworld_prefab.md#paint-a-layered-wall).

| v2 command | Behavior |
| --- | --- |
| `vertex-paint S` | Read on, layer, radius, strength, changed, undo, redo and dirty. |
| `vertex-paint S on` or `off` | Enable or disable the brush. |
| `vertex-paint S layer N` | Select R, G, B or A by index 0 through 3. Use 0 for the base. |
| `vertex-paint S radius M` | Set a world radius of 0.01 to 5 metres. |
| `vertex-paint S strength W` | Set strength from 0.01 to 1. |
| `vertex-paint S stroke X,Y,P ...` | Send 1 to 64 samples, top left origin, X and Y in [0,1), pressure P in [0,1]. One undo entry per accepted stroke. |
| `vertex-paint S undo`, `redo`, `revert` | Use the prefab history, shared with transforms. Revert discards all unsaved edits to this prefab. |
| `vertex-paint S save` | Write the prefab source through the panel’s save handler. Requires `--editor-tcp-project`. Normal editor save-on-exit also applies to unsaved changes. |

The editor tests all contacts before applying a remote stroke. A miss or
a change of mesh or side rejects the stroke. If the surface reports
`unchanged`, try a larger radius or a different layer. Pressure scales
the smooth falloff. The `changed` count describes the most recent
successful brush update, including contributions between contacts.

### Procedural audio

Use `v2 ambience S` to inspect the active placement graph. It reports the graph ID and counts of point emitter and soundscape outputs. These actions require an active work unit and the
current graph ID. Percent-encode spaces in project WAV paths.

```text
v2 ambience S point GRAPH content/audio/birds.wav
v2 ambience S bed GRAPH content/audio/forest.wav
```

The same placement graph controls apply in the editor. Use the existing
graph knob commands to change output settings, and scatter history for
undo and redo. Save the scene explicitly to keep the result.
