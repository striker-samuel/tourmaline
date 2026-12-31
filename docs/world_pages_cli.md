# Offline Level pages

`WorldPages` is a local authoring tool for the [workspace proposal](world_repository.md).
A workspace stores a private working copy, local history and frozen changes.
A separate ledger stores published revisions. The C++ library owns both formats.
The optional service runs locally for one OS user. The existing editor scene format, cooked data
and runtime loading are unchanged.

## Build and try it

Build `WorldPages`, `WorldRepositoryTests` and `LevelSnapshotTests` in a top-level Ninja build.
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
- `set-position` takes `scope`, the node GUID in `node`, and `position` as
  three numbers. It changes one working placement, returning the new owning
  page. Root moves also transfer their descendants, retaining local transforms.
  Both pages must be cached. Query `linked-pages` with `scope` for the
  ordered list to supply to `commit` after linked edits.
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
  `choice` set to `local`, `incoming`, `manual` or `merge`. Manual requires a
  complete `edits` list for that group. Incoming, manual and merge reject newer
  local edits. Commit again with a fresh ID before publication. Another
  intervening write can block that new attempt. Earlier comparisons remain
  accessible by their original IDs.

### Light mode

Use **Workspace → Level pages → Workspace → Light mode** when several
people or agents work in one area. Give the change a goal, then commit
locally and submit from **Compare**. Light checkout announces presence
with an advisory lease. Local editing needs no heartbeat or service call.
You can also work offline on cached pages and skip the reservation.
An expired advisory lease removes presence. A live exclusive lease
still requires its owner's exact fence.

For a cached, edited page, freeze the goal and mode with the attempt.
Use a fresh 32-digit hex ID for each new attempt.

```jsonl
{"op":"commit","attempt":"77777777777777777777777777777777","description":"Move the pine clear of the trail","light":true,"pages":[{"x":-1,"z":0}]}
{"op":"submit","attempt":"77777777777777777777777777777777"}
```

Omit advisory fences when committing. Any supplied fence is binding,
including after expiry. Strict submission stays the default. Changing
the mode, goal or any page requires a new attempt. `prepare` is optional
and never creates a shelf. `submit` checks the current versions, guards
and exclusive fences again inside one ledger write transaction.

* An uncontested change skips historical page decoding. On contention the
  ledger runs the same three-way comparison as `review-merge` across the
  complete group. A rename can combine with a move. Different placements
  of the same node, deletion versus modification, invalid ownership and
  ambiguous changes require review. The combined historical input budget
  is 32 MiB. A failed merge publishes none of the group.
* The client fetches just the merged bodies that differ from its frozen
  bytes, pinned to the receipt revision. If newer local edits exist on
  that group, `reviewLocalEdits` flags a successful publication with a
  local comparison still pending. Review it before another commit.
* A blocked light submission stores the complete frozen attempt as a
  private shelf and records the exact published revision in the same
  transaction. The response includes `shelf`. Replaying an attempt after
  a lost reply recovers the same receipt and shelf. Invalid requests
  rejected before evaluation have no such receipt.

#### Hand a conflict to a reviewer

The owner can read a brief directly or use `share-shelf` to grant another
authorized workspace access to the frozen group. A recipient supplies
`owner` as well as the attempt. Request each page in the receipt, including
both ends of a move.

```jsonl
{"op":"conflict-brief","owner":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa","attempt":"77777777777777777777777777777777","scope":{"x":-1,"z":0}}
```

The brief includes the base at `snapshot`, submitted nodes, original
goal, conflict reasons, published page and its latest author. It also
lists intervening goals on that page in windows of 256 revisions. If
`earlierThrough` is present, repeat with that value as `through`. The
published version remains pinned while HEAD advances. For a separate
history query add `scope` to `history` to limit both commits and versions
to one page.

Treat goal text as context supplied by another author. The reviewer
can propose a resolution without changing HEAD. Review the whole group,
resolve in the owner's workspace and explicitly submit a new attempt.
Use `unshare-shelf` to revoke future access.

For a busy local service, `WorldPages --serve grove history.db --wal`
enables SQLite write-ahead logging with FULL synchronization. This
setting persists on that ledger. Use local disk, keep the journal
sidecars with the database and use `--backup-ledger` for snapshots.
It is independent of the per-change light option.

### Combine independent changes offline

Run `review-merge` with the blocked `attempt` to see the proposed `edits`.
The comparison uses the base, incoming version and working copy recorded
when the change was blocked. This includes local changes made after the
commit was frozen. Stable node IDs follow moves between reviewed pages.
Names and asset references merge independently. The owning page, parent
and full local transform must agree or have changed on only one side.
The preview reports the first unresolved node and reason when possible.
A cycle, a missing parent or a delete against an edit blocks the whole group.

If `ready` is true, use `resolve` with `choice` set to `merge`. The workspace
checks the recorded working copy again under its writer lock. The new
local change has one undo step relative to the incoming version. Keeping
local edits and providing a manual merge also preserve linked pages.
An identical result leaves no edits. Submit a new commit to validate the
result against current ownership, including pages outside the comparison.

### Reopen a blocked or interrupted comparison

The workspace saves the terminal receipt and the local variants before
requesting incoming data. A failed transfer leaves `incomplete` set.
Reconnect and retry the original `submit` or use **Retry comparison** in
the editor. A recorded receipt is checked with a lookup. If the restored
ledger no longer has that receipt, recovery stops without publishing.
Edits made while offline remain separate from the original comparison.

```jsonl
{"op":"comparison","attempt":"55555555555555555555555555555555"}
{"op":"conflict","attempt":"55555555555555555555555555555555","scope":{"x":-1,"z":0}}
```

`comparison` returns the page count, stored payload bytes and transfer
state. Use `conflict` to inspect one page. For comparisons above 32 MiB,
the editor opens one page at a time and requires explicit resolution.
`conflicts`, `review-merge` and automatic merge require a complete group
within that budget. Explicit resolutions still cover the whole group.
The undo log stores prior versions per page, so restoring a large incoming
base is independent of the 32 MiB limit on new edits. An invalid final
page rolls back the entire operation, including its undo cursor.

### Compare page content across snapshots

Use `compare-content` to discover which pages need new placement bytes.
An optional sparse quadtree can skip unchanged areas. `scan` still reports
exact generations, including tombstones. Publication and workspace sync
always use exact versions. Asset subscriptions run independently.

For the example above, a ledger owner can build one 2 × 2 square at
revision 1. This maintenance operation accepts a direct ledger path only.
It reads an immutable snapshot, folds live page digests in quadrant order,
and writes the result at that revision. Run it outside interactive work.
It never advances the ledger head. Indexing the same square at another
revision is a separate operation.

```jsonl
{"op":"index-region","at":1,"min":{"x":-2,"z":0},"max":{"x":-1,"z":1}}
{"op":"coverage","at":1,"min":{"x":-2,"z":0},"max":{"x":1,"z":1}}
{"op":"compare-content","from":0,"at":1,"min":{"x":-2,"z":0},"max":{"x":1,"z":1}}
```

* Bounds are inclusive signed page coordinates. For indexing, each side
  must be the same power of two and each minimum must be divisible by
  the side length. Index only complete regions with at most 65,536
  occupied or deleted keys per exact scan.
* `coverage` accepts arbitrary rectangles, locally or through the service.
  It returns disjoint `covered` squares and explicit `unindexed` rectangles
  at one snapshot. With no index the entire request is unindexed. Damaged
  summary rows fail their checksum and fall back to smaller squares or
  unindexed regions. Unindexed means unknown. Never infer deletion from it.
* `compare-content` requires `from <= at`. It returns `changed` versions at
  the later revision, `matched` squares skipped and `scanned` exact rows
  across both snapshots. The client matches only equal digests at identical
  bounds and format, with up to 32 remaining exact rectangles. Unmatched
  squares and uncovered areas use the ledger. Narrow the request if it
  exceeds the exact scan limits. Never advance guards from this result.
  Removal and recreation with the same bytes will compare equal.

The format 1 hash input is ASCII. The prefix is
`tourmaline/pages/1/PROJECT/LEVEL/WORLD/X/Z/DEPTH/` with lowercase GUIDs,
decimal integers and depth zero for a single page. Append `empty` for no
live content, `page/DIGEST` for a live leaf, or `quad/D0/D1/D2/D3` for
a branch. Use SHA-256 with lowercase hex digests. Children run low X then
high X within low Z, followed by the same pair within high Z. A separate
row checksum binds the summary to its exact bounds and revision.

### Export published placements for a recipe

Use `export-map` with a local ledger or a connected service. The CLI writes
on the calling machine. It reads a specific published revision, including
pages outside the local workspace. Local edits, unpublished commits and
the open editor scene are excluded. The export never updates a recipe or
an existing map.

1. Build the project's scene recipe or run its `Project ids` step so
   the local project registry has active Scene content IDs. Use those
   scenes' GUIDs for the placement nodes' `asset` fields. A transform
   without an asset can parent any number of placements.
2. Select a published revision with `head` or `history`, then send an
   export request. Both paths are local to the CLI. This example assumes
   the project root is the current directory.

```jsonl
{"op":"export-map","at":1,"projectRoot":".","directory":"content/maps"}
```

3. Use the returned `file` as the basename in the recipe's
   [map directive](map_streaming_integrator.md#project-build). The
   response also reports the revision, WorldId, SHA-256 digest, live
   authoring pages, nodes, placements and distinct scenes. Keep the
   digest with the build. Supply it as `expectedDigest` on a repeat
   export to reject a changed projection before publication.
4. Build the recipe normally. The existing cooker resolves local
   matrices into world transforms and emits the map manifest and
   individual 256 m tiles. A descendant can stream in a different
   tile from its parent. The game reads the cooked pages directly.

The CLI scans up to 65,536 page versions including tombstones. It uses
the published manifest to pack up to 1,024 small pages or 32 MiB per
request at the same revision. Four or fewer pages always fit and skip
the extra manifest request. The map parser
allows 1,048,576 nodes. The first 64 bits of a SHA-256 digest over the
versioned project, Level and node identity give the stable placement ID.
The exporter rejects zero, collisions, missing or retired scenes, invalid
hierarchies and non-finite world matrices. It publishes a complete sibling
file using a hard link, so use a local filesystem with hard-link support.
An existing `level-<digest>.map` is reused only after a byte comparison.

The digest covers the placement projection and used GUID-to-ID assignments.
Reverting to the same placements can reuse an earlier export. Changes to
names, commit history or the SQLite layout do not affect it. Project Build
remains responsible for scene bytes and transitive dependencies. To reproduce
a release, retain those inputs and the project catalog alongside the map.

### Scope and validation

The current schema covers transform nodes and shallow placement references.
The library validates ownership, canonical bytes, finite transforms, duplicate
IDs, cycles and missing parents. The ledger keeps every published object and
tombstone. The format is experimental. Keep test workspaces separate from
production content. There is no automatic conversion from a tour, prefab
expansion, pinned asset cooking or named global schema here.

Run CTest with `-R "world_repository_tests|world_pages_cli_tests|world_service_tests|level_page_address_tests|level_snapshot_tests"`.
The native fixture interrupts owner transfer and races retries. The CLI
fixture reopens independent workspaces in separate processes and checks
published object digests against Python's hashlib.

### Review inside the editor

Use a private file such as `.tourmaline/workspaces/Ridge.leveldb` under
the active project. Use the actual project GUID from `project.tourproj`
when initializing it. Keep the ledger outside this folder. Never commit
these files or their journals. This feature does not replace scene Save.

Open **Workspace > Level pages** with or without a scene loaded. The panel
accepts regular files directly under the workspace directory and verifies
their stored identities. Choose a workspace, then a pending change or a
cached page. The orange marks show pages whose working content differs
from the local base. No live world nodes participate in these operations.

* **Compare** shows each stable placement in the base, frozen commit,
  incoming page and current working copy. Changed placements come first.
  Hover a value for its full ID or precision. Missing columns mean that
  version is unavailable. A removal means the placement left that page.
  When the entire blocked group can be merged, **Proposed** shows the
  result on each affected page. **Merge... > Merge locally** rechecks that
  group, then combines the independent fields in one undoable edit on top
  of the reviewed incoming versions. Inspect the result and commit again
  to publish it. If two edits disagree on a field, Compare explains why
  manual review is needed.
* **Placement** edits a working node's position. A root uses world metres.
  A child uses parent-local metres. Orange bars mark unconfirmed fields.
  **Apply position** moves a root and its entire subtree together. The
  destination must already be cached. Reset the draft and sync a missing
  destination before retrying. Applying makes one undoable workspace edit.
* **Workspace** undoes and redoes whole working edits, including moves
  between pages. **Commit locally** freezes the selected page. For a move
  use **Review linked pages** and **Commit group locally**. The review
  follows linked edits transitively and includes known exclusive fences
  when connected. The table shows the base snapshot and generation for
  each page, before and after counts and a total across the group. The
  pending mark also covers edits that leave the node count unchanged.
  The editor checks each page's version, snapshot, node counts and working
  digest again under the commit lock. A later edit to any reviewed page
  prevents a stale commit. The CLI's `linked-pages` only reads the keys.
  An accepted submission advances the local base while retaining edits
  made after the commit.
* **Reservations** connects to a named same-user service when enabled.
  Select a cached page to reserve, renew or release it. Switching workspaces
  disconnects. Disconnecting leaves the reservation in effect until expiry.
  Sync page in Workspace fetches one coordinate at the displayed revision.
  Local changes or a pending commit cause it to stage incoming data for review.
* **Compare > Shelve** stores the change separately. **Submit** publishes
  the frozen group after confirmation. A blocked change needs review. Keep
  working copy rebases the current edits for a new local commit. Take incoming
  replaces the entire group after confirmation and refuses newer edits.
  Use the CLI to resolve manually.
* **Asset updates** shows the local inbox offline. When connected, watch
  the selected snapshot for direct references. Changing selection does
  not move this watch. Stop watching before changing the snapshot or policy.
  The panel shows up to 256 recent notices. Preview the latest notice for
  an asset manually, or choose **Refresh preview** when starting the watch.
  The worker checks the local project identity, committed registry version,
  artifact records, file size and timestamp. It only opens regular files
  under project content. A failed check keeps the last good preview.
  Text previews show at most 64 KiB. Small glTF manifests also show mesh,
  node, material and texture counts. This isolated preview never loads
  referenced buffers, replaces an edited document or hot-swaps scene meshes.
  Metadata equality alone cannot detect an unregistered same-size source
  edit within the same timestamp tick.

See [editor TCP](editor_tcp.md#level-pages) for the corresponding controls.

### Verify, back up and restore a ledger

Run these maintenance commands on the service host. They work with the
service disabled as well. Choose a trusted local directory with hard link
support. Each destination must be a new file.

```text
WorldPages --verify-ledger history.db
WorldPages --backup-ledger history.db checkpoint.db
WorldPages --verify-ledger checkpoint.db
WorldPages --restore-ledger checkpoint.db recovered.db west.leveldb
WorldPages --verify-ledger recovered.db
```

The optional workspace argument to restore checks the project GUID, Level
GUID and WorldId against a local working copy. A successful command prints
one JSON report. Compare its revision, record counts and digest across
the checkpoint and recovered file. Failure exits with code 1.

* **Backup** copies one consistent SQLite snapshot, including committed WAL
  pages. Run it during a quiet interval. Copying can hold a read lock on
  the source. Verification then runs on the staged copy. The archive has a
  distinct identity header so it cannot be served or edited as a ledger.
* **Verify** checks the SQLite structure, replays all revisions and
  validates canonical object bytes, page generations, dependencies, node
  ownership, receipt versions and shelf bases. It holds a page body at a
  time and uses temporary SQLite storage for node ownership. A live ledger
  has no prior seal. A backup also checks a digest covering the Level,
  commit metadata, terminal receipts, shelves and settled asset states.
  This detects accidental damage. Only restore trusted files.
* **Restore** repeats verification before publishing the new database.
  Stop the old service before switching clients. Point the service at
  the recovered file, enroll workspaces again with `authorize`, and
  explicitly grant access to shelves as needed. Private shelves survive.
  Client registrations, sharing grants, reservations, leases, event replay
  and optional summaries do not transfer. Renewed subscriptions need a
  fresh baseline. Reacquire reservations and review outstanding work
  against the recovered head before submitting.

A checkpoint contains published placement history and private shelf data.
Protect it accordingly. Keep separate backups of each `.leveldb` workspace,
source assets and project registry. They are outside the ledger. Restoring
does not change existing scene saves or published packages.

### Same-user service

For IPC install Protobuf with the C++ runtime, CMake config and `protoc`.
Configure the top-level Ninja build with `-DTOURMALINE_WORLD_SERVICE=ON`.
Optionally pass `-DTOURMALINE_PROTOBUF_ROOT=<prefix>`. The optional IPC library
keeps generated headers private. Only the authoring CLI and editor use it.
Leave the option off for offline use. The engine and the game host consume cooked
SMPA pages. They do not open an authoring database or an IPC connection.

1. Initialize each workspace separately. With an explicit ledger path run
   `{"op":"authorize"}` once for each one. The local workspace stores a
   256-bit secret and the ledger stores its digest. Protect the entire
   workspace like a credential. Never check it into version control.
2. Run `WorldPages --serve grove history.db`. Add `--registry <project-root>`
   to follow the committed project asset registry. The existing ledger
   determines the only project, Level and WorldId served. Wait for `ready`.
3. Use `WorldPages west.leveldb --pipe grove` with the same JSON operations.
   Supply the workspace alone for disconnected editing. Stop the foreground
   service to close the endpoint. After interruption, retry a frozen submission
   with the same attempt, or look up its receipt.
4. To withdraw a client's access use `{"op":"deauthorize"}` with its local
   workspace and ledger paths. Authorization is checked on every call.
   Revoking access does not release leases. Administrators may explicitly
   revoke a fence with a reason.

Endpoints use local Windows named pipes with a current-user ACL and remote
clients disabled, or a Unix domain socket in a private user directory.
Use 1–48 ASCII letters, digits, underscores or hyphens for the service name.
This is one trusted OS user's tool. A user with direct file access is an
administrator. It does not isolate malicious programs running as that user.
The endpoint never accepts file paths, registry mutations or enrollment.
Each request and reply is a little-endian 32-bit byte length followed by
one [local Protobuf message](../tools/world_repository/src/local.proto)
up to 48 MiB. Service calls are serialized. Local changes carry canonical
page bytes with their digests. This profile uses bounded polls and inline
bodies in place of separate stream and staging services.

### Batches and reservations

`manifest` returns the Level, revision, ordered entries with exact versions
and canonical byte lengths, and contiguous ranges of `first`, `count` and
`bytes`. Each range names a zero-based slice of the request. Missing and
deleted pages occupy zero bytes but keep their slot and generation.
Use `batch` for one slice of at most 1,024 distinct pages and 32 MiB.
The native `Repository::readRange` checks versions, order and lengths
against the plan. The service sends verified stored bytes. Only the
destination decodes node records.

`sync` accepts up to 1,024 keys and automatically splits a large fetch
at the same snapshot. Set `rangeBytes` on `manifest` or `sync` for a
smaller transfer budget. Each page must fit individually. The default
and upper bound are 33,554,432 bytes. Multi-range reads stage in a
temporary SQLite database before acquiring the local write lock.
A missing or corrupt range leaves all workspace pages unchanged.
Sync refuses to rewind. Comparisons after a blocked submission use
the same pinned fetches. The 32 MiB limit on a single authored change
still applies.

### Recover a private shelf

In a service-enabled editor, open **Workspace > Level pages**, select your
workspace and connect under **Reservations**. On **Shelves**, use **Shelve
change** to store the selected pending change, even after a blocked
submission. Use **List shelves** to browse the keys later. Review an owner
copy to choose a recipient from the same Level, or select an existing grant
to revoke it. The recipient can review the listed proposal and use **Apply
to working copy**. **Undo edit** on the Workspace tab undoes the entire
import. Scene saves and the shared head are unchanged.

`shelve` stores the frozen change without publishing, even if it is blocked.
Only the originating workspace can grant or revoke access to one immutable
attempt. Both workspaces must be enrolled on the same ledger. For example,
the owner from the first example can share its change with another workspace.

```jsonl
{"op":"shelve","attempt":"55555555555555555555555555555555"}
{"op":"share-shelf","attempt":"55555555555555555555555555555555","recipient":"77777777777777777777777777777777"}
```

In the recipient workspace, list the accessible keys, review the proposal,
then import it as a single undoable local edit.

```jsonl
{"op":"shelves"}
{"op":"read-shelf","owner":"33333333333333333333333333333333","attempt":"55555555555555555555555555555555"}
{"op":"apply-shelf","owner":"33333333333333333333333333333333","attempt":"55555555555555555555555555555555"}
```

- `shelves` lists only private entries owned by the caller (empty recipient)
  and grants involving that workspace. Pass the last complete row as `after`
  for the next 256 keys. The cursor is exclusive. A list grants no access.
- `owner` defaults to the current workspace. Import checks access again.
  Missing pages fetch their historical bases before the local transaction.
  A different base, a pending change, a local edit or an incoming comparison
  on any affected page prevents the entire import. The 32 MiB edit limit
  applies to the new contents. Historical bases can span several revisions
  and exceed that total. Optional `rangeBytes` bounds each fetch as it does
  for `sync`. The workspace stages the original bytes before writing and
  records a single undo action backed by per-page rows. A failed transfer
  or a local change during the fetch leaves the group unapplied.
- Changes carrying explicit read guards
  require a separately guarded change and can only be inspected here.
- Use `undo` to reverse an import, or freeze the edited pages under a fresh
  attempt. Any reservations must be the recipient's own. Publication remains
  explicit, with the usual version and ownership checks.
- Use `unshare-shelf` with the same arguments as `share-shelf`. Replacing
  or removing either registration also clears its grants. Revocation prevents
  future retrieval. It cannot retract a copy already delivered.

### Request examples

```jsonl
{"op":"manifest","at":1,"rangeBytes":1048576,"pages":[{"x":0,"z":0},{"x":-1,"z":0}]}
{"op":"batch","at":1,"pages":[{"x":0,"z":0},{"x":-1,"z":0}]}
{"op":"reserve","attempt":"66666666666666666666666666666666","exclusive":true,"ttl":120,"reason":"Move grove","pages":[{"x":-1,"z":0}]}
{"op":"leases","min":{"x":-2,"z":-2},"max":{"x":2,"z":2}}
```

Check `granted` and use the actual returned `fence` for each scope.
The following examples assume fence 1. Supply it when freezing an edit.
A replayed reservation returns the original answer including its original
expiry. Use a fresh attempt to acquire again.

```jsonl
{"op":"renew","ttl":240,"fences":[{"scope":{"x":-1,"z":0},"fence":1}]}
{"op":"commit","attempt":"77777777777777777777777777777777","description":"Move grove","pages":[{"x":-1,"z":0}],"fences":[{"scope":{"x":-1,"z":0},"fence":1}]}
{"op":"submit","attempt":"77777777777777777777777777777777"}
{"op":"release","fences":[{"scope":{"x":-1,"z":0},"fence":1}]}
```

Reservations cover exact pages, including empty ones. Acquisition, renewal
and release are atomic across the requested set. TTL uses server seconds
from 1 through 3,600. Expiry is Unix milliseconds. Advisory reservations
coexist with other owners and never block publication. For an exclusive
lease only the holder with its current fence can publish. Stale tokens
always fail. Unlocked edits require no token. The local-only administrator
command `revoke` takes `scope`, `fence` and `reason` and records an audit row.

### Asset subscriptions

Supply exact historical page hints, additional GUIDs, or both. No page
download, lock or publication is required. With `--registry`, the service
checks committed registry changes before each subscription request. For
embedded maintenance use `{"op":"reconcile","projectRoot":"..."}`.
Versions use the registered path, kind, size, mtime and available artifact
hashes. Raw file edits that have not changed this registry state are
invisible. Restart after replacing a registry database file. These tokens
track invalidations, not content for reproducible asset cooking.

```jsonl
{"op":"watch","hints":[{"scope":{"x":-1,"z":0},"snapshot":1}]}
{"op":"poll","policy":"notify","hints":[{"scope":{"x":-1,"z":0},"snapshot":1}],"extra":["44444444444444444444444444444444"]}
{"op":"notices"}
{"op":"dismiss","id":1}
```

`watch` returns a baseline and opaque cursor. Pass it as `cursor` on the next
request with the same hints. A reset requires a new baseline. A batch
carries up to 128 matching deltas. The ledger retains 2,048 recent updates.
Limits per interest are 256 hints, 512 extra GUIDs, 8,192 references and
4,096 distinct assets. Only direct dependencies and explicit extras are
tracked. A historical hint keeps working after a later page drops a reference.

`poll` persists the cursor, latest seen states and notifications in one
workspace transaction. It reconciles automatically after a gap. The first
baseline initializes state. Subsequent changes support `notify` (inbox),
`refresh` (request safe editor refresh) or `ignore` (advance silently).
Poll repeatedly to continue receiving changes. The CLI never loads models,
runs game logic, discards local edits or replaces an open document.

## Check local asset streams

After an [editor checkout](asset_udp.md), send the following JSON line
to WorldPages with the corresponding workspace open.

```json
{"op":"checkout-streams","scope":{"x":-1,"z":0},"asset":"33333333333333333333333333333333"}
```

The asset must appear on the working page. The command opens the adjacent
`.leveldb.sqlite` cache read-only and looks up the project's exact workspace,
snapshot and asset. It checks each stream's SHA-256 before reporting name,
version, digest and byte size. Missing bindings, oversized streams or
damaged bytes fail the inspection. The editor preview uses a smaller budget.
