# Editor TCP

[PR #512](https://github.com/striker-samuel/tourmaline/pull/512) proposed
the read-only v1 protocol. Editor implements it and has a separately
enabled, authenticated v2 for local editing. Both start disabled. Neither
option is saved to a project or preferences.

## Start a session

From the editor build directory, run `Editor --project <dir> --editor-tcp 0`.
Use the port in the flushed stderr line
`TOURMALINE_EDITOR_TCP v1 127.0.0.1 49321` from that process. Zero asks
the OS for an available port. A decimal port from 1 to 65535 requests that
exact port. A conflict fails startup.

For actions, pass `--editor-tcp-actions` as well. In PowerShell, generate
a fresh 32-byte key in the parent and share it only with the intended
Editor and client. Run from the repository root with your own paths.

```powershell
$env:TOURMALINE_EDITOR_TCP_TOKEN = python -c "import secrets; print(secrets.token_hex(32))"
Start-Process -FilePath $editor -WorkingDirectory (Split-Path -Parent $editor) -ArgumentList @('--project', $project, '--editor-tcp', '0', '--editor-tcp-actions') -RedirectStandardError $log
# Use the actual announced port from $log. Read the scene generation from state.
python tools/editor_tcp.py 49321 status
python tools/editor_tcp.py 49321 state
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

## Requests

Send one ASCII line with LF or CRLF. Use single spaces. Each connection
receives ordered replies of at most 256 bytes. An input over 128 bytes
before LF, counting CR, closes the connection. In v1, only
`v1 ping` and `v1 editor.status` succeed.

```text
v1 ok pong
v1 ok sample=82 age_ms=5 tour_dirty=1 selected_nodes=2
```

Status reads the last completed frame publication. It can return
`v1 error not_ready` before the first. Ping can still reply if a modal
dialog stalls frames. Compare the sample sequence within a single process.
The dirty bit covers the tour, and the count covers node selections.

Send `v2 auth <64 lowercase hex digits>` once per connection and require
`v2 ok authenticated`. A failed attempt clears authorization. Prefix each
command below with `v2 `. Get the current generation from `state` before
editing. A scene replacement invalidates earlier generations. Node IDs are
live editor slots and can change on structural edits.

| Command | Behavior |
| --- | --- |
| `state` | Read scene generation, selection, tool, tour undo and redo depths, edited height entries, active scatter stamps, dirty masks and tour dirty bit. |
| `select S N`, `toggle S N`, `range S N`, `clear S` | Use Outliner selection handlers. Range needs a visible anchor and target in the completed Outliner order. |
| `tool S NAME` | Activate select, sculpt, scatter or channels with current settings. Scatter can initialize a graph as it does in the UI. |
| `stroke S U0 V0 U1 V1` | Press then release on the primary landscape viewport. Coordinates start at the top left and lie in [0,1). Both hits must land on terrain. |
| `paint S X0 Z0 X1 Z1` | Apply two map contacts in world metres. Identical endpoints give a single dab. |
| `undo S`, `redo S` | Follow editor focus and the active tool. Scatter and channel histories are separate from tour history. |

### Typed strokes and direct queries

Insert a stroke type after the scene generation, for example
`v2 paint 3 lower -415 -8801 -375 -8801`. The CLI uses
`python tools/editor_tcp.py 49321 paint 3 --type lower -415 -8801 -375 -8801`.
The default `line` delegates spacing to the brush. `dab` takes just one
coordinate pair. `erase` applies the pen eraser behavior. Sculpt also
accepts `raise`, `lower`, `flatten`, `smooth` and `rake` as one-stroke
overrides without changing the preset.

| v2 command | Behavior |
| --- | --- |
| `transform S N` | Read local translation, Euler angles in degrees and scale. |
| `translate S N X Y Z`, `rotate S N X Y Z`, `scale S N X Y Z` | Set an absolute local triple through the inspector's undoable command stack. Leave selection unchanged. |
| `undo S STACK`, `redo S STACK` | Target `tour` for transforms and sculpt, `scatter` for placement, or `channels` for masks. Omit the stack for normal focus routing. |
| `ray S U V` | Primary viewport pick at a normalized point. Distance starts at the unprojected near plane. |
| `trace S X Y Z DX DY DZ` | Cast from a world point in a nonzero direction. The editor normalizes the direction. |
| `region S U0 V0 U1 V1` | Sample the centers of nine equal cells in the normalized rectangle, row-major from top left. The bottom and right edges can be 1. |
| `view S` | Read the viewport mode, UI rectangle size and authored scene postprocessing settings. A preview mode can override those settings. |
| `view S MODE` | Use the primary viewport's keyboard handler for lit, unlit, matcap, baked, meshlets, cascades, lods, colors, uv0, uv1 or pom. |
| `asset S CURSOR TERM` | Scan up to 128 project registry rows for one literal path or kind substring or exact GUID. Use a single printable ASCII token of up to 64 bytes or `*` for all. |

Ray results use `terrain`, `mesh:N`, `bounds:N` or `miss`. These CPU tests
combine the editable heightfield with visible static mesh picks. A mesh
without retained geometry uses its bounds. The samples do not test texture
alpha, procedural GPU vegetation or the final depth buffer. Thin objects
can fall between rays. Use `region` for orientation and individual rays for
precise targeting.

Start asset searches at cursor zero. Repeat with the returned `next` while
nonzero, including when a scan returns `guid=none`. Use the GUID for identity.
The kind and basename are percent-encoded display labels. Check `truncated`
before using a label. Restart scans after registry changes. The CLI takes
the term first and an optional `--cursor`. No request runs a disk rescan.

### Scheduling

Actions run on the editor thread at a frame boundary. Only one request
can occupy the action slot. `busy` can also mean an active gesture,
dialog or text field. Wait for channel loading after `not_ready`. Recheck
the document after `stale_scene`. Queued work expires after five seconds.
A disconnect can lose a reply to an applied edit. Check state before
deciding whether to repeat it. There is no console or script execution.

One nonblocking worker services up to four clients. Each has 1 KiB of input
and 4 KiB of output. It processes up to eight lines per client per pass.
Deadlines are 30 seconds idle, five seconds to finish a partial line
excluding server pauses, and five seconds without write progress. Shutdown
joins the worker before editor teardown.

## Repeat the mouse test over TCP

Build `EditorTcpTests` and run `ctest -R editor_tcp` for the CPU protocol
and loopback tests. To compare [brush input](editor_brush_interactions.md)
in the actual editor, use a fresh project copy with reachable terrain and a
scatter domain, a fresh log filename and the shared pipeline cache.

```sh
python tests/editor_tcp_replay.py <Editor> <project-copy> <scene.tour> <new-log> --nodes 55 56 --range-end 60 3 --paint -415 -8801 -375 -8801 --asset Trees_Octahedral
```

Replace the example nodes, expected range size, asset term and map coordinates for
your scene or omit those checks. The hidden run uses private preferences,
discards on exit and first injects brush pointer input. It then repeats
the gestures through a real authenticated socket on the same document.
It compares changed entry counts and checks undo, redo and undo again.
These counters cannot establish pixel or byte equality.
