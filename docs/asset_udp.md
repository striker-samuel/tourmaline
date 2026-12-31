# UDP asset transfers for a shared editor world

This is a loopback reference implementation for a future editor server.
It starts no service by default. The [world ledger](world_repository.md)
owns page generations and leases. The [asset repository](asset_repository_manual.md)
owns source revisions, immutable product versions and permissions. This
transport moves one authorized byte sequence between a host and an editor.
It knows no filesystem paths and cannot edit a world or publish a product.

## Try it

From the repository root in an isolated Python 3.12 environment, run

```sh
python -m pip install grpcio-tools==1.86.1
python -m grpc_tools.protoc -I docs --python_out=. docs/asset_udp.proto
python -m unittest discover -s tools/tests -p "test_asset_udp.py" -v
```

The generated asset_udp_pb2.py is disposable. Remove it after testing.
Only the optional reference and tests require these dependencies.
The integration test uses real UDP sockets, a temporary SharedArchive and a
second publication between granting and downloading the first version.

## Control plane and trust

The test host calls StagingServer.allow_upload(sha256_bytes, size) or
allow_download(immutable_bytes). It hands the resulting Grant to the client
in process. Bind a dedicated IPv4 datagram socket to 127.0.0.1 and port 0,
run server.serve(socket, stop_event) on a worker, and call
transfer(bound_port, grant, source_bytes) or transfer(bound_port, grant).
A download returns verified bytes. An upload returns None on final ACK.
The host can read server.staged(grant) after verification. None means no
verified upload is available. Empty bytes are a valid asset.

Each grant gets an independent random 16-byte ID and 32-byte secret. The host
pins the direction, raw SHA-256 digest and byte length for the grant lifetime.
One server allows eight active grants, each up to 8 MiB, including completed
grants held for retries. Deadlines use server monotonic time, default to 60
seconds and cannot exceed 300 seconds. Traffic never extends a deadline.
Revoke on disconnect or cancellation. A restart loses all slots.

UDP carries plaintext. The MAC authenticates possession of a grant. It cannot
identify a user, hide bytes, prevent replay within a grant or validate a
network return address. Keep the prototype on trusted loopback. Never send
the key over UDP, log it or reuse the shared repository bearer token.

## Wire contract

One [Datagram](asset_udp.proto) per packet, at most 1200 bytes including the
Protobuf envelope. A 1024-byte payload leaves room for framing and the MAC.
Authenticate HMAC-SHA256 over the concatenation of the ASCII domain, a single
zero byte, the fixed-width transfer ID and the original Frame bytes. Domains
are `tourmaline/assets/v1/request` and `tourmaline/assets/v1/reply`.
Verify before decoding Frame. Re-encoding a parsed message can change its bytes.

| Client frame | Server response | Effect |
| --- | --- | --- |
| PUT(i, bytes) | ACK(i) | Append the next exact chunk once. Verify the entire digest before the final ACK. |
| Duplicate identical PUT | ACK(i) | Recover a lost reply without appending again. |
| Final PUT with wrong digest | CORRUPT(i) | Discard staging and fail the grant. Start again with a fresh grant. |
| GET(i) | DATA(i, bytes) | Return a slice of the pinned immutable version. |

Indices start at zero. Use max(1, ceil(size / 1024)) chunks. Every chunk
except the last is full. For zero bytes set the oneof bytes field to empty
at index zero. Ignore unknown IDs, invalid MACs, malformed frames, wrong
directions, conflicting retries and future PUTs. GET can be repeated in any
order. The client checks the index, response kind and length, then verifies
the entire download before returning it.

One request is outstanding per client transfer. Retry the identical request
with waits of 50, 100, 200, 400 and 800 ms, then raise TimeoutError. A lost
final ACK can leave a verified upload on the host. A timeout alone cannot
establish failure or success of publication. No packet triggers publication.
Stop-and-wait simplifies recovery and bounds buffering, but at 20 ms RTT
a single transfer would achieve at most about 50 KiB/s before loss.

## Proposed work before connecting multiple editors

1. **Authorize exact operations.** Add a private, authenticated control channel.
   Map each grant to a server-side principal, editor session, project, world,
   source ID, revision, representation, variant and operation. Check repository
   permissions before issuance and again at commit. A display name, TCP short
   tag, watch interest or page lease is insufficient. Revoke on permission loss.
2. **Apply committed changes in the editor.** The shared archive now accepts
   an operation ID and expected product version on publication. HTTP clients
   send `X-Operation-ID` and `X-Expected-Head` (0 for a new product). Identical
   retries by the same principal return the committed receipt even if the
   head moved. A stale version or reused ID with different inputs returns
   HTTP 409. Clients without these headers retain the append operation.
   `GET /v2/publications?after=0&limit=128` returns the durable cursor and
   visible committed versions with their digests. Save the returned cursor
   after processing the batch. Verify the manifest before swapping preview
   bindings. Preserve local transforms, undo and dirty state. Resolve page
   conflicts through the ledger independently.
3. **Gate remote use.** Compare against existing HTTP transfers and QUIC under
   loss and realistic RTT before adopting custom UDP. Require confidentiality,
   address validation, replay protection, rate limits, per-user quotas and
   congestion control. Stream large objects into bounded temporary storage
   with cancellation and cleanup. Keep HTTP available when UDP is blocked.

## Local read authorization

For a project with an existing user registry, pass `serve --registry USERS.json`.
This replaces shared-token authentication on the host. A client supplies
its user token through `TOURMALINE_CHECKOUT_TOKEN`. Use a separate registry
for local testing. Grant `product.checkout.PROJECT.read` with the lowercase
32-hex project GUID in place of PROJECT, plus `product.read` on every
source UUID in the pinned manifest. The manifest is all-or-nothing.
The host checks access before serving it and before each download.
Open grants are checked every quarter second and close with their control
connection. Already downloaded files stay in the local cache.

This is still a loopback-only experiment. The grant authorizes reading
the immutable stream. The workspace and the ledger separately authorize
page edits. Serving a manifest never grants publication rights.

## Join a world and start editing

The optional **editor_checkout** CLI runs the same-user checkout sequence.
The host supplies a snapshot manifest and a private random secret of at
least 32 characters in TOURMALINE_CHECKOUT_TOKEN to both processes.
Use an isolated test project. The small TCP control channel is plaintext
and shares one trust domain. Every holder can read every listed stream.
Do not expose it on a network or use it for mixed-permission projects.

1. Build the [WorldPages service](world_pages_cli.md#same-user-service).
   Initialize and authorize a separate workspace for each editor. Start
   `WorldPages --serve grove history.db`. Keep that process running.
2. Pin the current revision, project, Level, WorldId, all desired pages
   (up to 1024) and all their dependencies in a host-side world.json.
   Paths are relative to that file. The host computes hashes and sends
   only the stream descriptors. Use a new version when any bytes change.

```json
{
  "pipe": "grove",
  "level": {"project":"11111111111111111111111111111111",
            "level":"22222222222222222222222222222222","world":7},
  "at": 1,
  "pages": [{"x":-1,"z":0},{"x":0,"z":0}],
  "streams": [
    {"uid":"33333333333333333333333333333333","version":"v1","name":"mesh","file":"oak.mesh"},
    {"uid":"33333333333333333333333333333333","version":"v1","name":"texture/0","file":"oak.tex"}
  ]
}
```

Alternatively, generate the host manifest directly from the ledger and
SharedArchive. On the host, create a spec with the same pipe, level, at
and pages fields as above. Replace streams with the following products
table. Use actual source UUIDs in compact lowercase form as keys and exact
publication IDs as values. Declare any additional dependencies in requires.

```json
{
  "products": {
    "33333333333333333333333333333333": {
      "streams": {"mesh": "44444444-4444-4444-8444-444444444444"},
      "requires": ["55555555555555555555555555555555"]
    },
    "55555555555555555555555555555555": {
      "streams": {"albedo": "66666666-6666-4666-8666-666666666666"}
    }
  }
}
```

```sh
python -m tools.editor_checkout pin world-spec.json --workspace host.leveldb --archive history --out world.json
```

Pin uses a read-only registry transaction and one batch of pages at the
requested head. It follows declared dependencies from the asset IDs actually
used on those pages. Cycles are allowed. Missing publications, references to
another asset, mixed source revisions within an asset, and head changes fail.
A republished product changes the bundle version even at the same source
revision. Pin writes a new host-only file containing absolute archive paths.
Serve verifies each published digest before opening a listener. Clients see
only stream metadata and hashes. The tool does not infer dependencies from
arbitrary asset formats.

3. After generating the Python bindings, start the host and then join
   from a second shell using its own workspace and cache.

```sh
python -m tools.editor_checkout serve world.json --port 8766
python -m tools.editor_checkout join --server 8766 --workspace west.leveldb --cache west.sqlite --lock -1 0
```

Repeat --lock for additional pages. Join checks the workspace identity and
head, fills the cache, syncs the listed pages at the pinned revision and
checks direct asset references. Dirty or pending pages prevent reservation.
It requests one exclusive group, checks head again and releases the group
on a revision race. A denied checkout can leave downloaded pages and cache
entries. Only a successful receipt supplies the fences for editing.

4. Continue in `WorldPages west.leveldb --pipe grove` using the JSON Lines
   [editing and reservation commands](world_pages_cli.md). Use the exact
   returned fences for renew, commit and release. Renew before the 120 second
   expiry. By default Join exits with the receipt. Pass `join --hold` to
   print the receipt and renew that exact group in the foreground every
   40 seconds. Ctrl+C releases the group. A lost permission, changed manifest
   or failed renewal stops the session and attempts release. An unreachable
   ledger can leave leases active until their expiry. Submit explicitly and
   release when finished. Local edits remain possible after expiry, while
   publication with a stale fence fails. Refresh the host manifest after a
   publication.

### Check out a page from the editor

Use the service-enabled build and a local checkout host. Configure
these variables in the process that launches the editor.

| Variable | Value |
| --- | --- |
| `TOURMALINE_CHECKOUT_SCRIPT` | Absolute path to the trusted installation of `tools/editor_checkout.py`. This enables the action. |
| `TOURMALINE_PYTHON` | Python interpreter with the Protobuf dependency and generated `asset_udp_pb2` importable. |
| `WORLD_PAGES_EXE` | Absolute path to the service-enabled WorldPages executable. |
| `TOURMALINE_CHECKOUT_PORT` | Local checkout server port. |
| `TOURMALINE_CHECKOUT_TOKEN` | Private checkout credential. Keep this out of scene files, arguments and logs. |

Open **Workspace > Level pages** and choose an enrolled workspace.
In **Reservations**, connect to the service named in the host manifest.
In **Workspace**, enter the page coordinates and choose **Check out with assets**.
The editor starts the installed transfer tool on a worker. It verifies
the service, workspace identity and revision, downloads missing assets,
syncs the manifest pages and requests a 120-second exclusive reservation
for the entered coordinates. The editor rereads the workspace and checks the
reservation before reporting success. The initial transfer checks the host
again before sync and after reservation, including for a warm cache.
Auto-renew is a separate ledger operation. It does not refresh downloaded
assets or reauthorize downloads. Review **Reservations** if a transfer is
interrupted. Checkout never publishes the workspace.

### Inspect a checkout in the editor

For a project with an existing workspace under `.tourmaline/workspaces`,
place the private cache beside the workspace with the suffix `.sqlite`.
For example, run this from the project directory with the tools on PYTHONPATH.

```sh
python -m tools.editor_checkout join --server 8766 --workspace .tourmaline/workspaces/west.leveldb --cache .tourmaline/workspaces/west.leveldb.sqlite --lock -1 0
```

For shared editing use `--light-lock -1 0` in place of `--lock -1 0`.
In the editor, turn on **Light mode** under **Level pages → Workspace**
and choose **Light checkout with assets**. The client starts at the
requested HEAD and retains the pinned snapshot if the ledger advances
during transfer. Permission and asset checks still apply. The advisory
fence supports renewal and release. Omit it from [light submissions](world_pages_cli.md#light-mode).

Open **Workspace → Level pages**, select the workspace, page and placement,
then choose **Asset updates → Check cached streams**. The editor checks
the selected asset at the exact local page revision, with a combined 32 MiB
read budget. Larger streams are listed as unverified. Small glTF JSON
documents also show mesh and node counts. Automatic polling never reads
payloads. This inspection leaves the live scene and project files unchanged.

On **Reservations**, connect to the same local service. Select an owned
reservation, set its duration and click **Auto-renew**. Keep the panel open
on that page. It renews the same fence every third of the requested duration.
Use one renewal owner per reservation. Use **Stop auto-renew** to let the
lease expire, or **Release** to relinquish it. On loss, the panel goes
offline and keeps local edits and undo history. Reconnect and review the
current page before submitting. Other pages in a multi-page checkout need
their own renewal or the CLI group holder.

The private SQLite cache holds the project GUID, asset UID, opaque version,
stream name, SHA-256 and complete mesh, texture or other bytes. Use
`AssetCache.inventory(project)` and `read(project, uid, version, name)`
offline. A cache miss or corrupt payload returns None. Rejoining repairs
corrupt bytes, reuses verified data by digest within a project and refuses
to rebind an immutable key. The host splits streams up to 512 MiB into
independent grants of at most 8 MiB. Python 3.11 or newer is required for
multi-grant caching. A client verifies each range, stages it in a temporary
file and checks the complete digest before writing the stream to SQLite.
Allow disk space for the staged bytes and the SQLite transaction. Larger
streams need separate producer outputs.

### Limit local downloads

Use `join --cache-mib 4096` for a 4 GiB payload budget or set
`TOURMALINE_CHECKOUT_CACHE_MIB=4096` for the editor and CLI. The explicit
CLI value takes precedence. Set this on every client that writes the cache.
The default has no quota. This controls the sum of unique stored payload
bytes across the cache. SQLite can reuse freed pages without shrinking the
file. Allow extra space for metadata, the journal and temporary staging.

The cache keeps each workspace's most recent checkout and the incoming
manifest. Set a budget large enough for both during an update. Unpinned
payloads are evicted in insertion order. Their version and digest bindings
remain immutable. A future join fetches missing data again. A real empty
asset remains available. When no eligible payload can free enough space,
the write rolls back and the checkout fails. A failed checkout may leave
verified downloads in the cache. Keep cache files private
and separate per OS user. Native page state and credentials stay in the
existing workspace database. The cache contains no keys or lease authority.

Set WORLD_PAGES_EXE to a service-enabled binary before running the tests to
exercise two real workspaces contending for a page, then editing, publishing,
releasing and syncing it. Without that binary the native test skips.

### Local transport comparison

A Windows test on Python 3.12.3 fetched a 12 MiB synthetic binary asset in
twelve sequential 1 MiB ranges on loopback. Each run opened a new connection
for HTTPS (HTTP/1.1 with TLS) or QUIC (aioquic 1.10.0, one stream per range
with address validation). UDP used this tool's own local grants and 1 KiB
stop-and-wait chunks. Each client checked SHA-256 over the assembled bytes.
This measures the particular implementations including handshakes and
per-range work. It excludes publishing, asset registry checks and SQLite.

| Client | First, ms | Repeat median, ms | With retries, first, ms | With retries, median, ms |
| --- | ---: | ---: | ---: | ---: |
| UDP staging | 1130 | 1140 | 1429 | 1412 |
| HTTPS ranges | 40 | 37 | 106 | 108 |
| Python QUIC | 8609 | 8647 | 10026 | 9996 |

Each median uses three further runs in rotating order. The retry case drops
the first complete reply for ranges four and ten at the application layer
and reissues both. A repeating delay of 2, 8, 5 and 1 ms per reply added
62 to 67 ms of measured waiting per run. These figures support testing
HTTPS ranges first for large assets. They cannot establish transport
behavior under IP packet loss or predict native QUIC performance. Remote
access remains out of scope for this loopback service.
