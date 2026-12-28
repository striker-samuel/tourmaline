# Offline Level pages

`WorldPages` is a local authoring tool for the [workspace proposal](world_repository.md).
A workspace stores a private working copy, local history and frozen changes.
A separate ledger stores published revisions. The C++ library owns both formats.
The CLI has no network listener. The existing editor scene format, cooked data
and runtime loading are unchanged.

## Build and try it

Build the `WorldPages` and `WorldRepositoryTests` targets in a top-level Ninja build.
The executable is under `tools/world_repository` in the build tree unless the
build overrides executable locations. The tool uses the existing SQLiteCpp
and JSON dependencies. SHA-256 uses Windows CNG or OpenSSL Crypto. On systems
without either provider the optional target is omitted.

Run `WorldPages <workspace.leveldb> [ledger.db]`. Send one JSON object per
line on standard input. Each response is a single object with `ok` and
`result`, or `ok: false` and an error. Read `result.status` for a blocked
publication. A blocked change is a successful protocol exchange. Exit codes
are 0 for successful exchanges, 1 for invalid input or a failed operation
and 64 for incorrect invocation. An error stops the stream. Each prior
successful operation is already durable.

From an empty **test directory**, feed these lines to
`WorldPages west.leveldb history.db`. These identities are fixtures. In an
actual project supply its complete project GUID, registered Level GUID,
associated nonzero WorldId and an independent workspace GUID. Use 32
lowercase hex digits for GUIDs and attempts. The WorldId must come from
the project mapping.

```jsonl
{"op":"init","project":"11111111111111111111111111111111","level":"22222222222222222222222222222222","workspace":"33333333333333333333333333333333","world":7}
{"op":"create-ledger"}
{"op":"head"}
{"op":"sync","at":0,"pages":[{"x":-1,"z":0},{"x":0,"z":0}]}
```

Continue with `WorldPages west.leveldb` alone. These local operations work
with the ledger unavailable. The root is a quarter metre west of the origin.

```jsonl
{"op":"edit","edits":[{"scope":{"x":-1,"z":0},"nodes":[{"id":"44444444444444444444444444444444","name":"Oak","position":[-0.25,0,0]}]}]}
{"op":"undo"}
{"op":"redo"}
{"op":"read","scope":{"x":-1,"z":0}}
{"op":"commit","attempt":"55555555555555555555555555555555","description":"Place oak","pages":[{"x":-1,"z":0}]}
{"op":"status"}
```

Reconnect by passing both file paths. Publication is always explicit.

```jsonl
{"op":"prepare","attempt":"55555555555555555555555555555555"}
{"op":"submit","attempt":"55555555555555555555555555555555"}
{"op":"lookup","attempt":"55555555555555555555555555555555"}
{"op":"history","after":0,"at":1}
{"op":"scan","min":{"x":-100,"z":-100},"max":{"x":100,"z":100},"at":1}
{"op":"fetch","scope":{"x":-1,"z":0},"at":1}
```

### Authoring contract

- `head` returns the current revision. Use the same explicit `at` for all
  reads of a snapshot. Zero is always the empty revision. Region bounds
  are inclusive. Region results include deletion generations. An exact read
  distinguishes a never-created scope (generation zero) from a deletion.
  A local `read` on an unfetched page fails.
- `edit` replaces **complete pages** atomically. Supply `"remove":true`
  in place of `nodes` for removal. A node has a required Level-local `id`,
  optional `parent` and `asset` GUIDs, `name`, `position`, unit quaternion
  `rotation` in XYZW order, and `scale`. Defaults are empty strings and
  identity TRS. Roots use world metres. Descendants use local transforms.
  Each root belongs to its 256 m cell and a page owns 32 × 32 cells.
  Move an entire subtree across a boundary with both page replacements in
  the same edit and freeze them together. Never share a local node ID
  between roots even when they reference the same asset.
- `commit` freezes one or more pages and their exact bases. It checkpoints
  affected undo groups. A second pending commit cannot overlap a frozen
  page. Edits can continue there. A successful response advances the base
  but keeps later edits. `sync` updates clean pages and stages a comparison
  on dirty or frozen ones. `read` includes the incoming copy when present.
- `prepare` grants no rights. If a response is lost, use `lookup` and
  retry `submit` with the original attempt to synchronize the workspace.
  The ledger stores the terminal outcome with the publication in the same
  SQLite transaction. Changing the body requires a fresh ID. A convergent
  no-op consumes no revision. The C++ API also accepts strict read guards.
- `frozen` and `conflicts` take `attempt`. A blocked group stays private.
  Review the base, frozen, incoming and working versions. Disjoint edits
  may still be committed and submitted. Use `resolve` with `attempt` and
  `choice` set to `local`, `incoming`, or `manual`. Manual requires a
  complete `edits` list for that group. Incoming and manual reject newer
  local edits. Commit again with a fresh ID before publication. Another
  intervening write can block that new attempt. Earlier comparisons remain
  accessible by their original IDs.

### Scope and validation

The current schema covers transform nodes and shallow placement references.
The library validates ownership, canonical bytes, finite transforms, duplicate
IDs, cycles and missing parents. The ledger keeps every published object and
tombstone. The format is experimental. Keep test workspaces separate from
production content. There is no automatic conversion from a tour, prefab
expansion, pinned asset cooking, named global schema, server, lease protocol,
subscription feed or Merkle optimization here.

Run CTest with `-R "world_repository_tests|world_pages_cli_tests|level_page_address_tests"`.
The native fixture interrupts owner transfer and races retries. The CLI
fixture reopens independent workspaces in separate processes and checks
published object digests against Python's hashlib.
