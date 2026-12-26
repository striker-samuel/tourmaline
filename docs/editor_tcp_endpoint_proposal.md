# Proposal for a local Editor TCP endpoint

**Status — proposed, documentation only.** The flags and wire examples below
describe a future implementation. Merging this document opens no sockets.

A script that launches Editor should be able to answer three questions without
driving ImGui or scraping diagnostics. Did I reach the right service? Has the
editor completed a frame? Is the current tour marked dirty?
Give the running Editor process a small, opt-in TCP listener. A script can
connect with a standard socket library and keep using the same connection.

The first version supports only `ping` and `editor.status`. It has no MCP,
HTTP, WebSocket, tool registry, SDK dependency or separate daemon. It cannot
run console input, replay `.tour` text, change selection, open paths, save,
cook or start a game. No changes to App, EditorLauncher or packaged games.

## Launch and discovery

From the build directory, after building Editor as described in the
[README](../README.md), a parent process would run

```sh
./Editor --project "/path/to/project" --editor-tcp 0
```

- Omit the option for the current behavior. No networking initialization,
  socket, thread, snapshot publication or discovery output.
- Accept one `--editor-tcp PORT` or `--editor-tcp=PORT`. Require ASCII decimal
  digits in 0 through 65535. Reject a missing, repeated, signed, overflowing
  or partially parsed value through the existing usage error path. Keep
  `--project` mandatory. Do not persist the option in project files or prefs.
- Bind IPv4 `127.0.0.1` exclusively. Zero lets the OS assign a free port.
  For a fixed port, fail startup if unavailable. Never silently increment it,
  share it with another listener or expand the bind address.
- After listen succeeds and the worker is ready, write exactly one flushed
  stderr line like `TOURMALINE_EDITOR_TCP v1 127.0.0.1 49321`. Obtain the
  actual port with `getsockname`. The parent watches its own child's stream,
  drains it continuously and sets a startup deadline. Treat exit or timeout
  without the line as failure. Never scan ports or reuse a previous launch's
  announcement. Two projects can run independently with port zero.

The announcement means the service can accept requests. A queued `--scene`
may still be loading. Even the first published frame makes no promise that an
import, GPU upload or bake has completed.

## Wire contract for version 1

Use ordinary TCP streams with one ASCII command per line. Prefix each request
with `v1` and one space. End with LF, accepting CRLF on input. Replies are
ASCII lines ending in LF. There is no greeting. The following alternating
request and reply lines illustrate one connection.

```text
v1 ping
v1 ok pong
v1 editor.status
v1 error not_ready
v1 editor.status
v1 ok sample=42 age_ms=8 tour_dirty=1 selected_nodes=2
v1 save
v1 error unknown_command
```

| Request | Meaning |
| --- | --- |
| `v1 ping` | The socket worker is responsive. It never waits for a frame. |
| `v1 editor.status` | Return the latest complete sample or `not_ready` before the first publication. Reading never triggers a refresh. |

All four status fields are required, space-separated and unsigned decimal.
Emit them in the shown order. Clients should read by name and ignore additional
fields. A change to existing meanings or grammar requires another version.

| Field | Source and interpretation |
| --- | --- |
| `sample` | Process-local 64-bit publication counter starting at 1. Repeated reads can return the same value. It is neither a document revision nor a render frame index. |
| `age_ms` | Whole milliseconds from publication to reply construction on the same steady clock. Excludes delivery time. |
| `tour_dirty` | 0 or 1 from `m_tourDirty`. Covers only the tour flag. Other project edits can be unsaved even when this is 0. |
| `selected_nodes` | Size of `m_selection`. Excludes non-node selections and exposes no IDs or names. |

A caller waiting for the editor to advance should observe a larger sample
within its own deadline. A modal dialog or a paused frame loop can leave a
valid old sample while ping still succeeds. Clients must discard old samples
on process restart. A reconnect alone does not establish process identity.

### Framing and failures

1. Accumulate bytes per connection until LF. Strip at most one final CR.
   Process all complete lines in order, preserving any partial tail. TCP
   reads can split even the CR/LF pair or combine multiple requests.
2. Allow 128 bytes before LF, counting an optional CR. On byte 129 before
   LF, close that connection immediately. Discard incomplete input at EOF.
   Clients should keep both directions open until replies arrive.
3. Match exactly `v[0-9]+ [a-z][a-z0-9_.]*` against the entire stripped
   line. Empty lines, extra arguments, tabs, NUL and non-ASCII bytes yield
   `v1 error bad_request`. For valid syntax check the version first
   (`v1 error unsupported_version` for anything except literal `v1`), then
   the command (`v1 error unknown_command`). Never echo input.
4. Send one reply per accepted line in arrival order, including errors.
   Keep the connection usable after line errors. No request IDs, unsolicited
   events or interleaved replies. On disconnect or timeout pending replies
   may be lost. Both reads are safe to retry on a new connection.

Plain lines keep this small fixed vocabulary easy to inspect. There are no
quoted arguments or arbitrary strings to escape. Revisit framing before
adding structured payloads. Do not grow a second scene scripting language.

### Example client

Pass the port from the launch line as the sole argument. This example checks
one sample, so an early call may print `not_ready`.

```python
import socket
import sys

with socket.create_connection(("127.0.0.1", int(sys.argv[1])), timeout=2) as sock:
    with sock.makefile("rb") as stream:
        sock.sendall(b"v1 ping\nv1 editor.status\n")
        if stream.readline(257) != b"v1 ok pong\n":
            raise RuntimeError("unexpected service or closed connection")
        reply = stream.readline(257)
        if len(reply) > 256 or not reply.endswith(b"\n"):
            raise RuntimeError("missing or oversized status reply")
        print(reply.decode("ascii").rstrip("\n"))
```

## Integration with Editor

| Existing location | Proposed change |
| --- | --- |
| [main.cpp](../editor/src/main.cpp) | Extend `PrintUsage` and argument parsing. Pass an optional port alongside the boot options before `app.Run()`. Preserve the distinction between absent and zero. |
| [editor_app.h](../editor/src/editor_app.h) | Give `EditorApp` an optional endpoint owner. Keep platform socket types private to its implementation. |
| [editor_app.cpp](../editor/src/editor_app.cpp) | Start at the end of successful `Initialize()`, after `OpenProject(m_bootProject)` and other fallible setup. Publish at the end of `DrawFrame()` after `m_fibers.Pump()`, `PollCookProcess()` and `PollBakeProcess()`. Stop first in `Shutdown()`. |
| [editor/CMakeLists.txt](../editor/CMakeLists.txt) | The existing recursive source glob covers new files under `editor/src/`. Link Winsock privately on Windows. Keep socket dependencies out of the engine and launcher. |

Separate the implementation into a pure line decoder/formatter, a latest
sample store, and a socket owner. The first two should build in CPU-only
tests without including `editor_app.h`, ImGui, SDL or Vulkan.

**Main thread.** Copy the two scalar values and timestamp into a fixed-size
record. Try to take the sample mutex once, increment the counter and replace
the record on success. On contention skip this publication. Never wait for a
client, format a response, allocate per request or enqueue work in the frame
loop. No editor pointers, frame-arena references or iterators cross threads.

**Socket thread.** One dedicated worker owns the listener and connected
sockets. Copy the latest record under the mutex, release it before formatting
or writing, and calculate age from the copy. Never call `EditorApp::Log`
from this thread because it updates the editor console. Report fatal worker
failure through a bounded flag for the main thread to log once. Keep the
editor usable if the service fails after launch.

A snapshot makes stalled frames observable and avoids a main-thread request
queue. The cost is that every reply describes a past boundary. A future
operation that edits state will require a separate main-thread dispatch
design and review of undo, document identity and permissions. The existing
[authoring and replay model](editor_tour_and_context.md) remains unchanged.

### Resource limits and shutdown

Proposed initial limits are deliberately small and testable.

- Use nonblocking sockets with `poll` on Linux and `WSAPoll` on Windows.
  Start with four active clients and a listen backlog of four. Close excess
  accepted sockets. Limit each pass to four accepts and eight lines per
  client, rotating the first client. Revisit buffered complete lines before
  sleeping even if no new bytes arrive.
- Reserve 1 KiB input and 4 KiB output per client. Cap each reply at 256
  bytes including LF. Pause parsing and reading when less than one maximum
  reply fits. Resume after draining. Preserve offsets on short writes,
  handle would-block and interrupted calls, and suppress SIGPIPE on Linux.
- Disconnect after 30 seconds idle, five seconds to finish a partial line
  from its first byte, or five seconds without output progress while bytes
  are pending. Use steady time. Exclude server-imposed read pauses from the
  partial-line clock. A slow reader must never block another connection.
- Pair Winsock startup and cleanup with endpoint lifetime. On startup
  failure unwind partial resources, report the failing operation and OS
  error on the main thread and fail the requested launch without announcing
  readiness. Never detach a worker.
- On stop set a stop flag, bound the poll wait to 50 ms and check the flag
  between passes. The worker closes all sockets without draining pending
  output. Join before releasing shared state or tearing down Editor.
  Make stop idempotent and repeat it from the owner's destructor for early
  exits. The 50 ms bound applies to polling, not total OS scheduling time.

### Trust boundary

Version 1 assumes a trusted local machine. Any process able to connect to
loopback can read these counters or occupy client slots. There is no user
authentication, encryption or guarantee against local impersonation. An
ephemeral port is for discovery convenience only. Leave the feature disabled
on shared or untrusted hosts. Do not forward the port. No host override,
file paths, asset contents, log streaming or per-request logging.

Before exposing sensitive data or mutations, revisit client authorization,
consent and local isolation. A future external adapter can use the same
documented socket contract as any other client. This proposal reserves no
adapter-specific messages and adds no adapter code.

## Implementation and acceptance plan

1. **Codec and samples.** Table-test the transcript above, every split point,
   CRLF across reads, adjacent lines, invalid bytes, wrong versions and
   recovery after errors. Verify 128 versus 129 bytes. Use a fake clock for
   age, skipped publications and deadlines. Concurrent readers must never
   observe fields mixed from two samples.
2. **Loopback harness.** Run a standalone CPU-only server with synthetic
   samples on Windows and Linux. Bind two port-zero instances, check the
   actual local addresses, force a fixed-port conflict and run the Python
   example. Exercise partial writes with a fake transport. Fill four slots,
   reject a fifth, free one and reconnect. Stall a reader while another
   repeatedly pings. Verify bounded buffers and stop with pending input and
   output. Repeat start/stop and check handle counts.
3. **Editor smoke test.** Launch without the flag and confirm no listener
   or announcement. Reject invalid flags and a missing project. With a
   valid project and port zero, await a sample, select two hierarchy nodes,
   edit a tour and save it. Observe the count and dirty transitions after
   new publications. Pause publication and verify an unchanged sample with
   increasing age. Exit with a connected client and confirm EOF or reset,
   process exit and no surviving listener.
4. **Review before expanding.** Accept v1 when the above checks pass on both
   platforms and an unresponsive peer cannot delay frame work or shutdown.
   Measure frame time with the endpoint disabled, idle and under sustained
   polling on the same scene. Record the results with the implementation PR.
   Keep extra commands out until a concrete client needs them.
