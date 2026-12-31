# RFC: Offline Level workspaces and the world page ledger

**Proposed contract.** This is a specification and a [Protobuf review schema](world_repository.proto).
The original proposal describes the full target. Existing map saves remain unchanged.

An artist fetches a region, closes the connection, works for a week and commits locally.
Another artist may publish in the meantime. On reconnect the first artist can publish
independent work, shelve a conflict, or resolve it later. A third client can watch the
assets in that same region without acquiring any rights over it.

**Implementation status.** The opt-in [local Level page tool](world_pages_cli.md)
implements a native ledger, exact snapshot reads, disconnected workspaces
and deferred page conflict resolution for transform and placement records.
The optional same-user service supports local Protobuf requests, reservations,
[private shelf sharing and recovery](world_pages_cli.md#recover-a-private-shelf),
batched reads and subscriptions to committed registry changes.
The editor previews independent field merges for entire blocked groups.
The [optional sparse index](world_pages_cli.md#compare-page-content-across-snapshots)
accelerates content comparisons. Exact generations still govern all writes.
[Verified backups](world_pages_cli.md#verify-back-up-and-restore-a-ledger)
replay published history and restore to a fresh ledger with a new asset feed.
Remote networking and automatic cutover remain proposals.

## 1. Decisions and scope

The following are acceptance requirements. Later sections propose a concrete implementation.

| ID | Contract |
|---|---|
| R1 | One native service owns published Level history. No Git executable, repository, hooks, file checkout, synchronization or second publishing authority. Protobuf IPC serves headless clients. |
| R2 | A snapshot can cover a subset of the world. Edit, save, undo and local commit work disconnected. Only explicit client submission asks to publish. |
| R3 | Keep a durable page ledger, with per-page generations and consistent historical reads. Publish dependent changes atomically. |
| R4 | Preserve conflicting work and offer choices. Resolution can be deferred across restarts without blocking other independent work. |
| R5 | Default to unlocked. Support voluntary page reservations including an exclusive mode that blocks competing publication. No mandatory checkout. |
| R6 | Allow sparse and incomplete Merkle indexing. Correctness must survive zero coverage. |
| R7 | A hint alone qualifies for asset events. Each client chooses notify, auto-update or ignore. No lock, submit, asset download or forced update follows from a hint. |

Proposed implementation choices include SQLite, immutable objects, leases, a quadtree,
and a conservative first merge policy. Review these independently of R1-R7.
A single user can host the same repository locally. A shared server serializes publication
per Level. No consensus protocol, mandatory live collaboration, per-frame RPC or gameplay
authority is required. Protobuf describes messages and service methods. Choose the local
pipe/socket binding separately from any authenticated remote transport.

### Relationship to existing work

* Keep the ownership, shallow prefab and runtime boundaries in the
  [Level proposal](transactional_level_authoring.md#3-artifact-and-identity-ownership).
  Replace its checked-in directory authority, external checkout reconciliation and
  Save-as-publication model for repository-backed Levels. This extends its original
  single-workspace scope. A deterministic ASCII export is optional interchange.
  Editing an export requires explicit import into a new pending change. It cannot advance HEAD.
* Keep the current [editor command path](editor_tour_and_context.md) operational
  during migration. Local gestures and inverses belong in the client. Do not send
  [EditCmd](../editor/src/editor_commands.h) memory, undo stacks or runtime pool indices.
  Convert legacy content once, verify resolved state and report unsupported records
  before enabling the new path for that Level. Do not dual-write two masters.
* Use [LevelPageAddress.h](../engine/include/Engine/WorldPartition/LevelPageAddress.h)
  for root cells. Keep [SceneChangeJournal](../engine/include/Engine/WorldPartition/SceneChangeJournal.h)
  as a bounded local invalidation journal. Neither its cursor nor the renderer's
  WorldPage is a published revision. A packaged game continues to load cooked data offline.

## 2. Identity and snapshot boundaries

Scope every request by project and Level GUID (16 bytes each in canonical hex-pair
order). Resolve the Level through the project-owned mapping to a nonzero WorldId
before calling AddressLevelPage. Never truncate a GUID or assign a new asset ID on
a lookup miss. Nodes have stable Level-local 128-bit IDs. References to an instance
include its placement identity. The project asset registry owns asset GUIDs and versions.

An authoring page contains 32 x 32 root tile slots. Descendants inherit the root.
Cell (-1,-1) maps to page (-1,-1), slot 1023. Cell (32,0) maps to (1,0), slot 0.
The page follows the root anchor. A child crossing a boundary stays with its root.
Overlapping bounds create index entries only. Moving a root transfers the entire
subtree with IDs intact. Terrain seams include every changed owner. Global settings
use named, schema-defined scopes with their own generations. (0,0) is a real page.

| Value | Meaning | Changes when |
|---|---|---|
| Snapshot revision | Immutable Level state at a point in published order | A nonempty changelist publishes |
| Scope generation | Monotonic history of one page or global record | Its authored state changes in a publication |
| Content digest | Equality of canonical state for a given format and scope | The canonical bytes change |
| Asset version | Opaque project registry identity for a revision of an asset | The registry publishes an update |
| Workspace revision | Local transaction order | A local operation commits |
| Event cursor | Resume point for one interest set | The event stream advances |

Head returns a concrete revision. Revision zero is the empty Level. Never use zero
as floating latest. Ledger, History and every lazy fetch refer to that pinned view.
Find the newest version per key at or before the snapshot revision. A later write
must never leak into a paginated read. Exact lookups return explicit never-created
(generation 0), live, or deleted states. Region scans include tombstones, omit
never-created keys and deduplicate overlapping ranges. Only a successfully finished,
fully enumerated scan establishes absence for omitted keys. An interrupted stream,
unfetched region or summary does not. Reject out-of-range coordinates and reversed
bounds. Iterate occupied keys without expanding an unbounded rectangle.

The initial fetch records the base version, content bytes and dependency versions
for each materialized scope. An authored snapshot pins its records. A floating
asset GUID may subsequently resolve differently. Reproducible preview or cook
also needs the resolved dependency manifest and retrievable versions. Keep that
manifest separate from the authored page digest. A missing historical dependency
fails a pinned cook explicitly. Never silently substitute latest.

## 3. Workspace behavior

Keep an isolated local database per workspace and Level. Store base versions,
immutable base objects, mutable typed records, undo groups, dirty scopes, local
commits, pending attempts, conflicts and asset bindings. Apply each edit and its
inverse, dirty set and ownership changes in one local transaction. Recovery needs
no server. Eviction must retain bases, local payloads and dependencies needed by
dirty work, pending commits and unresolved conflicts. A cold offline miss is
unavailable, never an empty page.

| User action | Durable effect |
|---|---|
| Save | Checkpoint local working state. No network. |
| Commit locally | Freeze a named changelist with exact bases and desired final states. Continue editing on a new local revision. |
| Sync selected region | Fetch a pinned view. Fast-forward clean scopes. Retain dirty bases and stage incoming versions for comparison. |
| Shelve | Upload a private immutable pending change with its bases, even if stale or locked. Return an ID usable from another authorized workspace. HEAD stays put. |
| Submit | Explicitly request all-or-nothing publication. No automatic submit on reconnect. |
| Revert local | Restore selected local bases with recovery history. |
| Restore published | Submit an ordinary new change containing selected historical state. Generations keep advancing. |

After a selective sync, scopes may have different base snapshots. Store each
separately. Do not advertise a mixed workspace as a single pinned build input.
If two local commits touch the same scope, submit the predecessor first and
rebase the successor against the actual result, or explicitly squash them.
An acknowledgment checkpoints only the submitted frozen version. Preserve newer
edits made while the request was in flight. Cross-scope changes stay grouped.

## 4. Native ledger and publication

Suggested storage on the service host, with one transactional metadata database
and immutable payload objects. Clients never open the server database directly.

| Relation | Key and invariant |
|---|---|
| levels, commits | Level, revision. HEAD points to a durable commit including author, time, changelist and changed keys. |
| versions | Level, scope, generation. Unique (Level, scope, revision) and indexed for historical reads. Store digest or tombstone. |
| heads | Level, scope. Latest version, including deleted keys. Rebuildable from versions. |
| owners, references | Level-local entity to owner and reverse references. Validate the candidate state across untouched pages too. |
| objects, shelves | Verified immutable bytes, schema epoch, size and reachability. Shelves retain base and proposed objects. |
| attempts | Principal, Level, workspace, method and request ID. Store canonical request fingerprint and terminal result. |
| leases | Scope, holder, mode, expiry, durable fencing counter. Separate from snapshots. |
| dependencies, outbox | Page version to asset GUIDs, reverse lookup, registry watermark and resumable event records. |
| summaries | Format, snapshot, region and digest for proven coverage. Disposable acceleration index. |

Validate canonical typed state against the [Level record rules](transactional_level_authoring.md#5-the-source-artifact).
Use stable record order, lossless numeric encoding, schema version, explicit lengths
and separate tags for object kinds. Reject duplicate identities, invalid ownership,
unknown required types and nonfinite numbers. Proposed digest is SHA-256 over
canonical object bytes including kind, epoch and scope. Raw Protobuf serialization
does not define canonical state. External referenced asset bytes, lock state,
timestamps, generation and author do not enter a page digest. Explicitly authored
asset pins do. Verify bytes on upload and read. Bound object sizes, decoded rows,
scopes per request and outstanding streams.

### Submit algorithm

1. Stage missing objects by digest. Chunks must describe one object with contiguous
   offsets from zero. Verify size and digest before making the object available.
   Persist payloads before database references. Pin staged objects through submission.
2. Prepare may preview blockers against one snapshot. It grants no rights.
   Submit authenticates the principal, authorizes Level and scope writes, and
   serializes with competing publications and lease mutations. Check attempts
   before evaluating a retry. Same ID and same body returns the original outcome.
   Different body with reused ID is an error. Lookup after a dropped reply before
   issuing a new attempt. Never infer failure from a timeout.
3. Check every base against its claimed historical snapshot, scope and Level.
   Reject duplicate edits and missing required fields. Compare every explicit
   read guard with current state. Recheck server-derived ownership, schema,
   dependency and reference constraints even if the client omitted a guard.
4. Enforce current exclusive reservations and any supplied fences. Compare each
   base generation with current. An identical desired state is a no-op. A changed
   generation with identical base content can be revalidated for a state-only edit.
   Strict generation guards still fail. Otherwise preserve the divergence for merge.
   Never overwrite a newer value merely because the client was offline.
5. Validate the combined candidate against current untouched state. A move must
   remove the old owner and insert the new owner together. Detect duplicate IDs,
   cycles, delete-versus-reference and incompatible prefab changes. If any scope
   blocks, record a BLOCKED result with current versions and reasons. Change no
   published rows. Unrelated HEAD movement alone cannot cause a conflict.
6. For a nonempty delta allocate one Level revision and increment each changed
   generation exactly once. Never wrap counters. Keep deletion tombstones and
   advance again on recreation. Atomically persist versions, indexes, commit,
   HEAD, receipt and publication outbox. Invalidate stale summary coverage in
   this transaction. Return committed versions after durability. An all-no-op
   submission returns UNCHANGED without a new revision.
7. A crash before metadata commit leaves at most staged objects. A crash after
   commit permits receipt recovery and event replay. Garbage collection must trace
   retained history, shelves, active uploads and readers before reclaiming objects.
   Start with retained published history and no automatic shelf deletion. Back up
   a consistent database snapshot plus its reachable objects and test restoration.

## 5. Conflicts can wait

At revision 100, A, B and C have generations 12, 8 and 4. Ana submits A and B.
Revision 101 contains A13 and B9. Ben's frozen change contains B8 and C4.
If B diverged, return B9 and leave C4 untouched. Ben can close the editor, reopen
the conflict offline, and work on D. He can explicitly split C into another change
only if it is independent of B. Never split the two sides of a move or seam.

Persist base, ours, theirs, affected IDs, property paths, reason, incoming revision
and resolution status. Pin the three payloads locally when available. If disconnected
mid-fetch, preserve the references and mark comparison incomplete. A shelf plus
the incoming snapshot can reconstruct the comparison. Revalidate against fresh HEAD
when resuming. Keep prior decisions visible if a fourth version arrives.

| Choice | Effect |
|---|---|
| Defer or shelve | Keep all variants, continue unrelated work and do not hold a lock implicitly. |
| Take theirs | Adopt the incoming base and remove the selected local delta after confirmation. |
| Keep mine | Reapply selected values against the reviewed incoming version under a new attempt ID. No lock bypass or unconditional overwrite. |
| Manual | Show base, local and incoming records side by side, including old and new spatial owners. Validate the composed result. |
| Automatic | Compare stable IDs and typed fields. Equal results coalesce. A field changed on one side takes that side. Validate the full result before resubmission. |

Start conservatively with page conflict reporting. Later merge independent fields
such as light colour and intensity. Treat local transform plus parent as coupled,
and overlapping terrain chunks, delete/edit, incompatible reference changes and
divergent moves as manual conflicts. Conflicting versions are never a cook target.

## 6. Interest, reservation and exclusive blocking

| State | Requires server while editing | Blocks another submit | Asset events |
|---|---|---|---|
| Ordinary local work | No | No | Only if subscribed |
| Page hint | No | No | Yes while connected, with catch-up on return |
| Advisory reservation | No | No, display owner and reason | Independent |
| Exclusive reservation | No | Yes for covered scopes while valid | Independent |

Hints can coexist with any reservation. A viewer can hint someone else's locked
page. A lock neither subscribes nor prevents other clients reading, working,
committing locally or shelving. Asset publication is independent of page locks.

Offer reserve selection, explicit pages and bounded rectangles expanded to exact
scopes, including empty pages. Display owner, reason, mode and server expiry.
Acquire a requested set atomically in deterministic key order. Advisory reservations
can coexist and confer no veto. At most one exclusive holder per scope. Authenticate
both user and workspace. Only that holder can submit with its current fence during
the lease. If any touched scope is blocked, return the whole change as pending.

Use server time and bounded renewable leases. Persist monotonically increasing
fences across release, expiry, takeover and restart. Renew and release compare
holder and token atomically. Reject a stale supplied token even when no lease remains.
After expiry, explicitly retry as an ordinary unlocked submission with fresh checks
or reacquire. An expired holder cannot release a successor's lease. Allow audited
administrator revocation. A failed renewal warns locally and never discards edits.
Disconnect ends a hint stream, while a reservation survives until release or expiry.

## 7. Asset updates for hinted pages

**Example.** An artist hints page B at revision 100, without checkout or a lock.
B references oak mesh G at asset version v7. Another tool publishes v8. The service
sends an event for G identifying B even if B is unloaded or HEAD no longer references
G. The artist sees a prompt. A preview client watching the same B refreshes the mesh.
A pinned review client ignores it. B's generation, the Level revision, undo histories
and authored Merkle digests all remain unchanged.

### How the server finds recipients

1. Build the dependency set from validated page state at publication. Retain the
   association by immutable page version. Index at least all directly listed
   GUIDs, including unresolved ones. Include transitive material, texture and
   prefab dependencies where the project graph supplies them. Track incomplete
   closure explicitly. Rebuild derived edges when dependencies change, even if
   the Level does not. A missing direct index must be rebuilt from the requested
   version or fail the subscription visibly. Never silently omit a direct reference.
2. Watch registers a bounded set of (snapshot, scope) pairs and optional extra
   asset GUIDs for unsaved local additions. Validate read access and scope all
   lookups to the project. Build a reverse index from asset GUID to interested
   streams and matching hints. A hint requires no payload fetch by the client.
   Subscriptions stay on their requested versions until replaced. To follow HEAD,
   open a new stream for the new snapshot before dropping the old one.
3. Consume settled, committed project registry changes through a service adapter.
   Use a durable registry feed or a persisted watermark with reconciliation.
   A raw file write, failed import or speculative editor preview is insufficient.
   Requery on watcher overflow. The editor's [AssetUpdates](../editor/src/editor_asset_updates.h)
   is a useful local invalidation model but cannot serve disconnected clients.
   Do not assume its version field is a monotonic sequence or that a local ring
   can serve as the service outbox.
4. Persist the observed transition and event cursor together before fan-out.
   Send one asset update per stream per transition with current availability,
   old and new opaque versions and all matching hinted scopes. An extra GUID
   can match without a page. Report retirement and missing assets explicitly.
   Coalesce duplicate observations of the same transition. A later return to
   the original version is a new transition. Avoid one message per instance.
5. On cancellation remove interest and release transient resources. Persist the
   desired hints and cursor on the client for reconnect. A hint gives no write
   privileges, reserves no storage indefinitely and cannot change page generations.

### Race-free subscribe and reconnect

For a fresh subscription, capture an asset index snapshot and stream watermark W
consistently. Send one baseline AssetState per distinct dependency, then ready(W),
then changes strictly after W. Buffer or replay concurrent updates. Clients compare
the baseline with their actual bindings. Discard incomplete baselines on disconnect.
An update committed between snapshot fetch and hint registration is therefore visible.
A baseline may include missing assets. An unknown state requires a refresh.

Resume with an opaque cursor bound to project, principal, interest set and feed epoch.
Replay at least once in stream order, then follow live events. Persist the cursor
only after recording a pending action or an explicit ignore decision locally.
Deduplicate by cursor, including across restart. A changed interest set, expired
cursor, registry gap, dependency graph invalidation or slow reader beyond bounded
buffers yields Reset and stream close. Reopen without a cursor and compare a new
baseline. Never infer no changes from a gap. On access loss close the stream and
require authorization again. Offline recovery promises current-state reconciliation,
not delivery of every intermediate version after retention expires.

### Policy belongs to each client

| Policy | On receipt |
|---|---|
| Notify (suggested default) | Queue a grouped notice with asset, affected pages, old/new versions and actions to review, refresh or dismiss. Keep the current binding. |
| Auto-update | Fetch and validate the exact new dependency set off-thread. Swap compatible preview bindings together at a safe editor boundary. Preserve local transforms, overrides, undo and dirty state. |
| Ignore | Record the cursor without a prompt, fetch or binding change. Manual refresh and future policy changes compare actual bindings with the registry. |

Suggested precedence is explicit asset override, workspace asset-kind rule, then
client default. For incompatible choices on a shared binding use the most
conservative applicable behavior and show the conflict if refresh was requested.
Never silently update a pinned dependency, replace a locally edited asset, break
an override or apply missing/retired content. Fall back to review for unsafe
auto-updates. Keep the last good binding on failure. Discard stale asynchronous
loads when a newer event wins. Updating an authored pin is an ordinary local edit.
Ignore suppresses refresh, never dependency validation at cook or submit.

## 8. Optional sparse Merkle coverage

Begin with exact generation queries. Add immutable summaries for profitable,
fully known aligned regions. Store a forest of covered quadtree nodes. There is
no requirement to materialize a world root or enumerate empty space. Use signed
page coordinates, floor-aligned quadrants and checked boundary arithmetic.
At each level combine four children in fixed (low X low Z, high X low Z,
low X high Z, high X high Z) order. Include format, depth, region and type tags.
A known empty subtree has a defined digest. Missing coverage has none.

| State | Permitted inference |
|---|---|
| Covered, digest only on client | Equal digest for same format, Level and bounds permits skipping payload transfer. |
| Known empty at snapshot | No live authored rows. Deletion generations still require ledger reads. |
| Unindexed on server | Enumerate the region via the exact ledger at that snapshot. |
| Unfetched on client | No statement about occupancy. |

For a summary scan, return disjoint covered regions and explicit unindexed
remainders for the requested rectangles. Exact keys and globals always return
versions. Retry mismatched subtrees at finer granularity or request exact rows.
Set allow_summaries=false to enumerate all occupied and deleted keys directly.
Never mix summary revisions. An asynchronous builder publishes only for the
revision it read. On mutation invalidate affected ancestors or reuse only proven
unchanged nodes. On corruption fall back to the ledger. Absence and tombstones
may share empty content, so matching digests cannot authorize a write, advance
a generation guard or establish revision equality. Asset changes use section 7
even with identical page content.

## 9. Wire conventions and errors

The companion schema is a review surface. Generate descriptors independently of
the engine build with `python -m grpc_tools.protoc -I docs --descriptor_set_out=world.pb docs/world_repository.proto`.
Do not commit generated bindings. Reserve retired field numbers. Validate presence
of every required message and oneof, reject unspecified modes, malformed GUIDs,
unknown mutation variants, cross-Level keys and unsupported epochs. Use authenticated
principal identity for author and ownership. Never trust a client-supplied owner.
Bind local IPC to the intended OS user and enforce project permissions on reads,
object fetches, shelves, hints and writes. Limit stream queues, snapshot spans
and upload quotas per principal.

* Prepare returns READY or blockers. Submit returns PUBLISHED, UNCHANGED or
  BLOCKED. Lookup returns the stored Submit outcome or UNKNOWN_ATTEMPT.
  A blocked attempt is terminal for that ID. A changed proposal or renewed
  reservation requires a new ID. Retry a transport failure with the identical ID.
* Reserve returns the granted set or an atomic failure with blocking owners.
  Renew returns refreshed leases. Release returns the released set. ListLeases
  uses the scan geometry against current server state only. It never time-travels.
* Invalid arguments, denied access, unavailable historical bases, corrupt objects,
  resource exhaustion and transient service failure are distinct RPC errors.
  A stale snapshot never becomes an implicit request for latest. Reset is the
  in-stream signal for an invalid event continuation.
* Stage and Fetch address authorized repository payloads. Asset bytes and their
  versions resolve through the project asset service. An event is an invalidation,
  never a command to execute or an unsolicited payload download.

The [UDP asset transfer prototype](asset_udp.md) exercises the separate asset
byte path on loopback. It grants no ledger or publication rights.

## 10. Delivery and acceptance gates

1. Build the headless local workspace and ledger first. Demonstrate two independent
   workspaces, restart, exact sparse reads and publication without a Merkle index.
2. Add the IPC adapter, shelf recovery, deferred comparison UI and optional leases.
   Exercise the same cases embedded and with two independent processes.
3. Integrate the project registry feed and hint stream. Verify different policies
   against the same snapshot with no reservations. Require recovery after gaps.
4. Add partial summaries and semantic merges separately. Compare against exhaustive
   ledger reads and manual candidate validation before enabling optimizations.
5. Gate editor cutover on migration parity, failure injection, pinned cook reproduction,
   and Windows/Linux conformance. Measure workspace open time, exact versus summary
   bytes, changed scopes per commit, event fan-out and slow-reader memory.

These are acceptance targets. The local tool manual lists the exercised subset.

| Test | Required observation |
|---|---|
| R1/R2 disconnected startup | With no external VCS installed and daemon stopped, reopen cached data, edit, save, undo and commit locally. Cold pages remain unavailable. |
| R2 pinned reads | Publish between two fetch chunks. Both chunks resolve to the original snapshot. A cancelled scan cannot imply deletion. |
| R3 negative boundary | Move a root from cell -1 to 0 with children. Interrupt before and after commit. Observe exactly one owner and either both old or both new generations. |
| R3 concurrent retry | Drop the reply after durable publication. Retry twice. Observe one revision and identical receipts. Reject reused ID with different content. |
| R3 history | Create, edit, restore original bytes, delete and recreate. Generations 1 through 5, equal live digests where appropriate, tombstone at 4. |
| R4 deferral | Run the A/B/C example, restart with unsaved successor edits, shelve, submit D and reopen B. All variants survive. Race a new change against Keep mine. |
| R5 blocking | Two unlocked clients can publish disjoint changes. Race exclusive acquire with submit, expire and reacquire. Old token cannot write or release. Advisory never blocks. |
| R6 partial coverage | Cover one quadrant, leave another unindexed, change a page there. Compare exact and accelerated results. Repeat with zero coverage and a stale builder. |
| R7 hint only | Hint B100 with no lease or page bytes. Remove G from B101, then publish G v8. B100 subscribers still receive the event. Uninterested clients receive none. |
| R7 policies | Three subscribers get identical updates. One notice, one safe preview refresh, one silent cursor advance. No page commit, lock or undo entry. |
| R7 recovery | Update during baseline, disconnect before cursor persistence, duplicate delivery, then overflow. Reconcile without losing the latest state or applying twice. |
| R7 safety | Retire G, fail a reload, finish an older asynchronous load late and change a dirty override. Preserve the last good preview and local work. |
| Cross-cutting | Deny foreign Level object reads, revoke subscription access, restore a backup and verify reachable versions and identities before accepting writes. |
