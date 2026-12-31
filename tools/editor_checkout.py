# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Same-user world checkout. See docs/asset_udp.md for enrollment and usage."""
import argparse
from contextlib import closing
import hashlib
import hmac
import json
import os
from pathlib import Path
import secrets
import select
import time
import uuid
import socket
import socketserver
import sqlite3
import subprocess
import sys
import threading
import tempfile

if __name__ == "__main__" and not __package__:
    # The editor runs this installed script by absolute path from its build directory.
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))

from tools import asset_udp as udp

MAX_STREAM = 512 * 1024**2
EMPTY_DIGEST = hashlib.sha256(b"").hexdigest()


class AssetCache:
    """One private SQLite file per client, with project-local deduplication."""

    def __init__(self, path, *, budget=None):
        if budget is not None and budget <= 0:
            raise ValueError("checkout cache budget must be positive")
        self.budget = budget
        self.db = sqlite3.connect(path)
        self.db.executescript("""
            PRAGMA foreign_keys = ON;
            CREATE TABLE IF NOT EXISTS blobs(
                project TEXT, digest TEXT, data BLOB NOT NULL,
                PRIMARY KEY(project, digest));
            CREATE TABLE IF NOT EXISTS streams(
                project TEXT, uid TEXT, version TEXT, name TEXT, digest TEXT NOT NULL,
                PRIMARY KEY(project, uid, version, name),
                FOREIGN KEY(project, digest) REFERENCES blobs(project, digest));
            CREATE TABLE IF NOT EXISTS checkout_streams(
                project TEXT, workspace TEXT, at_revision INTEGER, uid TEXT, name TEXT,
                version TEXT, digest TEXT NOT NULL,
                PRIMARY KEY(project,workspace,at_revision,uid,name),
                FOREIGN KEY(project,uid,version,name) REFERENCES streams(project,uid,version,name));
            CREATE TABLE IF NOT EXISTS checkout_heads(
                project TEXT, workspace TEXT, at_revision INTEGER NOT NULL,
                PRIMARY KEY(project,workspace));
            INSERT OR IGNORE INTO checkout_heads
            SELECT project,workspace,max(at_revision) FROM checkout_streams
            GROUP BY project,workspace;
        """)

    def close(self):
        self.db.close()

    def read(self, project, uid, version, name):
        row = self.db.execute("""
            SELECT digest, data FROM streams JOIN blobs USING(project, digest)
            WHERE project=? AND uid=? AND version=? AND name=?
        """, (project, uid, version, name)).fetchone()
        if row and hashlib.sha256(row[1]).hexdigest() == row[0]:
            return row[1]
        return None

    def pin_checkout(self, project, workspace, revision, streams):
        # The editor may only pick the exact version reviewed at this snapshot.
        # Never use the most recently downloaded stream as an implicit update.
        with self.db:
            # Include empty snapshots. A prior cache may already have bindings
            # from before explicit heads, which the schema bootstrap imports.
            self.db.execute("""
                INSERT INTO checkout_heads VALUES(?,?,?)
                ON CONFLICT(project,workspace) DO UPDATE SET at_revision=excluded.at_revision
                WHERE checkout_heads.at_revision<=excluded.at_revision
            """, (project, workspace, revision))
            if self.db.execute("SELECT changes()").fetchone()[0] != 1:
                raise ValueError("checkout older than cached revision")
            for stream in streams:
                key = (project, workspace, revision, stream["uid"], stream["name"])
                value = (stream["version"], stream["sha256"])
                # A concurrent checkout can evict a just-downloaded range
                # between ensure() and pinning. Never issue a receipt for it.
                present = self.db.execute("""
                    SELECT length(data) FROM blobs WHERE project=? AND digest=?
                """, (project, value[1])).fetchone()
                if not present or (not present[0] and value[1] != EMPTY_DIGEST):
                    raise ValueError("cached stream missing before pin")
                self.db.execute("INSERT OR IGNORE INTO checkout_streams VALUES(?,?,?,?,?,?,?)",
                                (*key, *value))
                found = self.db.execute("""
                    SELECT version,digest FROM checkout_streams
                    WHERE project=? AND workspace=? AND at_revision=? AND uid=? AND name=?
                """, key).fetchone()
                if found != value:
                    raise ValueError("checkout changed at the same revision")
            self._trim()

    def _trim(self, keep=frozenset()):
        """Run in the binding transaction. Preserve identity even after eviction."""
        if self.budget is None:
            return
        (used,) = self.db.execute("SELECT coalesce(sum(length(data)),0) FROM blobs").fetchone()
        if used <= self.budget:
            return
        protected = set(keep)
        protected.update(self.db.execute("""
            SELECT DISTINCT project,digest FROM checkout_streams
            JOIN checkout_heads USING(project,workspace,at_revision)
        """))
        # Oldest inserts first. Leave an empty payload behind so the immutable
        # key and its original digest still reject a conflicting publication.
        candidates = self.db.execute("""
            SELECT project,digest,length(data) FROM blobs WHERE length(data)>0 ORDER BY rowid
        """).fetchall()
        for project, digest, size in candidates:
            if (project, digest) in protected:
                continue
            self.db.execute("UPDATE blobs SET data=X'' WHERE project=? AND digest=?",
                            (project, digest))
            used -= size
            if used <= self.budget:
                return
        raise ValueError("checkout cache budget cannot hold pinned and incoming streams")

    def inventory(self, project):
        return self.db.execute("""
            SELECT uid, version, name, digest FROM streams JOIN blobs USING(project,digest)
            WHERE project=? AND (length(data)>0 OR digest=?) ORDER BY uid, version, name
        """, (project, EMPTY_DIGEST)).fetchall()

    def ensure_chunks(self, project, stream, download, *, keep=frozenset()):
        # A stream is one cache entry, even if it takes multiple grants.
        # Spool outside SQLite so the network never blocks a cache writer.
        key = (project, stream["uid"], stream["version"], stream["name"])
        if not all(isinstance(item, str) and item for item in key):
            raise ValueError("invalid stream key")
        size, chunks, digest = stream["size"], stream["chunks"], stream["sha256"]
        if not (udp.MAX_ASSET < size <= MAX_STREAM and
                len(chunks) == (size + udp.MAX_ASSET - 1) // udp.MAX_ASSET):
            raise ValueError("invalid stream size or chunk count")
        if self.budget is not None and size > self.budget:
            raise ValueError("stream exceeds checkout cache budget")
        row = self.db.execute("SELECT rowid FROM blobs WHERE project=? AND digest=?",
                              (project, digest)).fetchone()
        valid = False
        if row:
            with self.db.blobopen("blobs", "data", row[0], readonly=True) as blob:
                valid = len(blob) == size and _digest_stream(blob) == digest
        with tempfile.TemporaryFile() as staging:
            if not valid:
                for sha in chunks:
                    data = download(sha)
                    if (len(data) != min(udp.MAX_ASSET, size - staging.tell()) or
                            hashlib.sha256(data).hexdigest() != sha):
                        raise ValueError("corrupt checkout chunk")
                    staging.write(data)
                staging.seek(0)
                if _digest_stream(staging) != digest:
                    raise ValueError("manifest digest mismatch")
                staging.seek(0)
            with self.db:
                if not valid:
                    self.db.execute("""
                        INSERT INTO blobs VALUES(?,?,zeroblob(?)) ON CONFLICT(project,digest)
                        DO UPDATE SET data=excluded.data
                    """, (project, digest, size))
                    rowid = self.db.execute(
                        "SELECT rowid FROM blobs WHERE project=? AND digest=?",
                        (project, digest)).fetchone()[0]
                    with self.db.blobopen("blobs", "data", rowid) as blob:
                        while block := staging.read(udp.MAX_ASSET):
                            blob.write(block)
                self._bind(key, digest, keep)

    def ensure(self, project, stream, download, *, keep=frozenset()):
        key = (project, stream["uid"], stream["version"], stream["name"])
        if not all(isinstance(item, str) and item for item in key):
            raise ValueError("expected nonempty project, UID, version and stream name")
        digest = stream["sha256"]
        row = self.db.execute("SELECT data FROM blobs WHERE project=? AND digest=?",
                              (project, digest)).fetchone()
        if not row or hashlib.sha256(row[0]).hexdigest() != digest:
            data = download()
            if hashlib.sha256(data).hexdigest() != digest:
                raise ValueError("manifest digest mismatch")
        else:
            data = row[0]
        with self.db:
            self.db.execute("""
                INSERT INTO blobs VALUES(?,?,?) ON CONFLICT(project,digest)
                DO UPDATE SET data=excluded.data WHERE data != excluded.data
            """, (project, digest, data))
            self._bind(key, digest, keep)

    def _bind(self, key, digest, keep):
        self.db.execute("INSERT OR IGNORE INTO streams VALUES(?,?,?,?,?)", (*key, digest))
        actual = self.db.execute("""
            SELECT digest FROM streams WHERE project=? AND uid=? AND version=? AND name=?
        """, key).fetchone()
        if actual != (digest,):
            raise ValueError("immutable stream binding changed")
        if self.budget is not None:
            identity = (key[0], digest)
            self._trim(keep if identity in keep else keep | {identity})


def _digest_stream(source):
    digest = hashlib.sha256()
    while block := source.read(udp.MAX_ASSET):
        digest.update(block)
    return digest.hexdigest()


def _send(file, message):
    file.write(json.dumps(message).encode() + b"\n")
    file.flush()


def _receive(file):
    line = file.readline(1 << 20)
    if not line.endswith(b"\n"):
        raise ValueError("missing or oversized control message")
    return json.loads(line)


class _Host(socketserver.ThreadingTCPServer):
    # Bound even unauthenticated control connections.
    def __init__(self, address, handler):
        super().__init__(address, handler)
        self.slots = threading.BoundedSemaphore(16)

    def process_request(self, request, client_address):
        if not self.slots.acquire(blocking=False):
            self.shutdown_request(request)
            return
        try:
            super().process_request(request, client_address)
        except Exception:
            self.slots.release()
            raise

    def process_request_thread(self, request, client_address):
        try:
            super().process_request_thread(request, client_address)
        finally:
            self.slots.release()


def _principal(host, token):
    if host.registry is None:
        return "local" if hmac.compare_digest(host.token, token.encode()) else None
    data = host.registry.load()
    user = host.registry.identity(token, snapshot=data)
    if not user:
        return None
    # The client needs the entire immutable world. Do not leak restricted
    # stream names or grant access by a digest shared across two sources.
    permission = "product.checkout." + host.project + ".read"
    if not host.registry.allows(user, permission, snapshot=data):
        return None
    if not all(host.registry.allows(user, "product.read", uid, snapshot=data)
               for uid in host.sources):
        return None
    return user


class _Control(socketserver.StreamRequestHandler):
    timeout = 65

    def handle(self):
        host = self.server
        try:
            request = _receive(self.rfile)
            if not isinstance(request, dict) or not isinstance(request.get("token"), str):
                return
            principal = _principal(host, request["token"])
            if not principal:
                return
            if "digest" not in request:
                _send(self.wfile, host.manifest)
                return
            # Only serve streams explicitly listed by the host.
            path, offset, size = host.files[request["digest"]]
            with path.open("rb") as source:
                source.seek(offset)
                data = source.read(size)
            if hashlib.sha256(data).hexdigest() != request["digest"]:
                return
            grant = host.staging.allow_download(data)
            try:
                _send(self.wfile, dict(port=host.port, key=grant.key.hex(),
                                       id=grant.transfer_id.hex(), size=grant.size))
                # This connection owns exactly one immutable, read-only grant.
                # Stop on disconnect, expiry, token rotation or ACL change.
                deadline = time.monotonic() + 60
                while time.monotonic() < deadline:
                    if select.select([self.connection], [], [], 0.25)[0]:
                        break
                    if host.registry and _principal(host, request["token"]) != principal:
                        break
            finally:
                host.staging.revoke(grant)
        except (KeyError, ValueError, BufferError, OSError, TypeError):
            return


def pin_manifest(spec, archive, call):
    """Resolve the selected ledger snapshot and its declared product dependencies."""
    level, pages, at = spec["level"], spec["pages"], spec["at"]
    if not pages or len(pages) > 1024:
        raise ValueError("expected 1 to 1024 pages")
    if call("status")["identity"]["level"] != level or call("head") != at:
        raise ValueError("wrong workspace or stale revision")
    records = call("batch", pages=pages, at=at)
    if [r["version"]["scope"] for r in records] != pages:
        raise ValueError("incomplete page snapshot")
    pending = {node["asset"] for row in records for node in row["nodes"] if node["asset"]}
    pins, visited, streams = spec["products"], set(), []
    # Read a single consistent catalog without opening a writable archive or
    # walking the source tree. Exact publication IDs survive newer publishes.
    uri = (archive / "history.sqlite3").resolve().as_uri() + "?mode=ro"
    with closing(sqlite3.connect(uri, uri=True)) as db:
        db.execute("BEGIN")
        while pending:
            uid = pending.pop()
            if uid in visited:
                continue
            visited.add(uid)
            pin = pins.get(uid)
            if not pin or not pin.get("streams"):
                raise ValueError("missing product dependency " + uid)
            pending.update(pin.get("requires", []))
            revision = None
            for name, publish_id in pin["streams"].items():
                row = db.execute("""
                    SELECT p.source_asset_id, v.source_revision, v.artifact_sha256, v.size
                    FROM published_versions v JOIN published_products p USING(product_id)
                    WHERE v.publish_id=?
                """, (publish_id,)).fetchone()
                if not row or uuid.UUID(row[0]).hex != uid:
                    raise ValueError("publication does not belong to " + uid)
                if revision is not None and revision != row[1]:
                    raise ValueError("mixed source revisions for " + uid)
                revision = row[1]
                sha, size = row[2:]
                if len(sha) != 64 or bytes.fromhex(sha).hex() != sha or not name:
                    raise ValueError("invalid publication stream")
                blob = archive / "blobs" / sha[:2] / sha
                if blob.stat().st_size != size:
                    raise ValueError("archive size mismatch")
                streams.append(dict(uid=uid, name=name, file=str(blob.resolve()),
                                    version=str(revision), sha256=sha, publish=publish_id))
    # Two distinct publishes of the same source revision are different
    # immutable bundles. Pin the entire stream set in each cache key.
    streams.sort(key=lambda s: (s["uid"], s["name"]))
    bundles = {}
    for stream in streams:
        bundles.setdefault(stream["uid"], []).append([stream["name"], stream["publish"]])
    versions = {uid: hashlib.sha256(json.dumps(rows).encode()).hexdigest()
                for uid, rows in bundles.items()}
    for stream in streams:
        stream["version"] += "-" + versions[stream["uid"]]
    if call("head") != at:
        raise ValueError("world changed during manifest generation")
    return dict(level=level, at=at, pages=pages, pipe=spec["pipe"], streams=streams)


def bind_files(manifest, base):
    """Bind immutable byte ranges. Only their digests leave the host."""
    files, keys = {}, set()
    for stream in manifest["streams"]:
        key = (stream["uid"], stream["version"], stream["name"])
        if key in keys:
            raise ValueError("duplicate stream")
        keys.add(key)
        source = base / stream.pop("file")
        digest = hashlib.sha256()
        chunks = []
        with source.open("rb") as f:
            while True:
                offset = f.tell()
                data = f.read(udp.MAX_ASSET)
                if not data and chunks:
                    break
                if f.tell() > MAX_STREAM:
                    raise ValueError("checkout stream exceeds 512 MiB")
                sha = hashlib.sha256(data).hexdigest()
                digest.update(data)
                files[sha] = (source, offset, len(data))
                chunks.append(sha)
                if len(data) < udp.MAX_ASSET:
                    break
        if stream.setdefault("sha256", digest.hexdigest()) != digest.hexdigest():
            raise ValueError("published stream digest mismatch")
        if "chunks" in stream:
            raise ValueError("chunk digests are computed by the host")
        if len(chunks) > 1:
            stream.update(chunks=chunks, size=offset + len(data))
    if len(json.dumps(manifest).encode()) >= 1 << 20:
        raise ValueError("checkout manifest exceeds control message limit")
    return files


def serve(path, port, token, *, registry=None):
    if registry is None and len(token) < 32:
        raise ValueError("private checkout token required")
    manifest = json.loads(path.read_text(encoding="utf-8"))
    files = bind_files(manifest, path.parent)

    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as sock, \
            _Host(("127.0.0.1", port), _Control) as host:
        sock.bind(("127.0.0.1", 0))
        host.manifest, host.files, host.token = manifest, files, token.encode()
        host.registry = registry
        if registry:
            host.project = uuid.UUID(manifest["level"]["project"]).hex
            host.sources = {str(uuid.UUID(s["uid"])) for s in manifest["streams"]}
        host.port = sock.getsockname()[1]
        host.staging = udp.StagingServer()
        stop = threading.Event()
        worker = threading.Thread(target=host.staging.serve, args=(sock, stop))
        worker.start()
        try:
            print("ready", host.server_address[1], flush=True)
            host.serve_forever()
        finally:
            stop.set()
            worker.join()


def request(port, token, digest=None):
    with socket.create_connection(("127.0.0.1", port), timeout=5) as conn, \
            conn.makefile("rwb") as file:
        _send(file, {"token": token, "digest": digest} if digest is not None else {"token": token})
        reply = _receive(file)
        if digest is None:
            return reply
        grant = udp.Grant(bytes.fromhex(reply["id"]), bytes.fromhex(reply["key"]),
                          bytes.fromhex(digest), reply["size"], False)
        return udp.transfer(reply["port"], grant)


def world_pages(executable, workspace, pipe):
    def call(op, **fields):
        result = subprocess.run([executable, workspace, "--pipe", pipe],
                                input=json.dumps(dict(op=op, **fields)) + "\n",
                                text=True, capture_output=True, timeout=120)
        if result.returncode:
            raise RuntimeError(result.stdout or result.stderr)
        return json.loads(result.stdout)["result"]
    return call


def checkout(manifest, cache, download, call, pages, *, recheck=None, light=False):
    workspace = call("status")["identity"]
    identity = workspace["level"]
    if identity != manifest["level"] or call("head") != manifest["at"]:
        raise ValueError("wrong workspace or stale world manifest")
    if not pages or any(page not in manifest["pages"] for page in pages):
        raise ValueError("select pages in this world")
    assets = {}
    keep = {(identity["project"], s["sha256"]) for s in manifest["streams"]}
    for stream in manifest["streams"]:
        uid, version = stream["uid"], stream["version"]
        if assets.setdefault(uid, version) != version:
            raise ValueError("ambiguous asset version")
        if "chunks" in stream:
            cache.ensure_chunks(identity["project"], stream, download, keep=keep)
        else:
            cache.ensure(identity["project"], stream, lambda: download(stream["sha256"]),
                         keep=keep)

    if recheck:
        recheck()
    call("sync", at=manifest["at"], pages=manifest["pages"])
    for scope in manifest["pages"]:
        page = call("read", scope=scope)
        if page["dirty"] or "incoming" in page:
            raise ValueError("resolve pending workspace changes before checkout")
        if any(node["asset"] and node["asset"] not in assets for node in page["working"]):
            raise ValueError("missing asset in manifest")

    result = call("reserve", attempt=secrets.token_hex(16),
                  reason="Light checkout" if light else "Editor checkout",
                  pages=pages, ttl=120, exclusive=not light)
    if not result["granted"]:
        raise RuntimeError("light page reservation denied" if light else
                           "exclusive page reservation denied")
    fences = [dict(scope=item["scope"], fence=item["fence"]) for item in result["leases"]]
    try:
        if recheck:
            recheck()
        # A light checkout pins the reviewed revision. An independent
        # publisher can advance HEAD during transfer without invalidating it.
        if not light and call("head") != manifest["at"]:
            raise ValueError("world changed during checkout")
        if workspace.get("id"):
            cache.pin_checkout(identity["project"], workspace["id"], manifest["at"],
                               manifest["streams"])
    except Exception:
        call("release", fences=fences)
        raise
    return dict(at=manifest["at"], leases=result["leases"], fences=fences, assets=assets)


class CheckoutSession:
    """Maintain exactly the leases granted by checkout. Never silently reacquire."""

    def __init__(self, receipt, call, authorize):
        self.fences = receipt["fences"]
        self.call = call
        self.authorize = authorize
        self.closed = False

    def renew(self):
        if self.closed:
            raise RuntimeError("checkout ended")
        try:
            self.authorize()
            leases = self.call("renew", fences=self.fences, ttl=120)
            actual = [dict(scope=item["scope"], fence=item["fence"]) for item in leases]
            if len(actual) != len(self.fences) or any(f not in actual for f in self.fences):
                raise RuntimeError("checkout fences changed")
        except Exception:
            self.close()
            raise

    def close(self):
        if not self.closed:
            self.closed = True
            self.call("release", fences=self.fences)

    def hold(self, stop):
        try:
            while not stop.wait(40):
                self.renew()
        finally:
            self.close()


def _cache_budget(args):
    mib = getattr(args, "cache_mib", None)
    if mib is None:
        mib = os.environ.get("TOURMALINE_CHECKOUT_CACHE_MIB")
    return None if mib is None else int(mib) * 1024**2


def join_editor(args, token):
    """The editor supplies an enrolled workspace and the revision on display."""
    port = int(os.environ.get("TOURMALINE_CHECKOUT_PORT", "0"))
    exe = Path(os.environ.get("WORLD_PAGES_EXE", ""))
    if not exe.is_absolute() or not exe.is_file() or not 1 <= port <= 65535:
        raise ValueError("configure WORLD_PAGES_EXE and TOURMALINE_CHECKOUT_PORT")
    workspace = args.workspace
    if (not workspace.is_absolute() or workspace.suffix != ".leveldb" or
            not workspace.is_file() or workspace.resolve(strict=True) != workspace):
        raise ValueError("invalid checkout workspace")
    cache_path = Path(str(workspace) + ".sqlite")
    for suffix in ("", "-wal", "-shm", "-journal"):
        file = Path(str(cache_path) + suffix)
        if file.is_symlink() or (file.exists() and (
                not file.is_file() or file.resolve() != file or file.stat().st_nlink != 1)):
            raise ValueError("invalid checkout cache")
    manifest = request(port, token)
    if manifest.get("pipe") != args.service or manifest.get("at") != args.at:
        raise ValueError("checkout service or revision changed")
    call = world_pages(exe, workspace, args.service)
    if call("status")["identity"]["id"] != args.id:
        raise ValueError("workspace changed")

    def recheck():
        if request(port, token) != manifest:
            raise RuntimeError("checkout permission or revision changed")

    x, z = args.light_lock or args.lock
    page = dict(x=x, z=z)
    with closing(AssetCache(cache_path, budget=_cache_budget(args))) as cache:
        return checkout(manifest, cache, lambda sha: request(port, token, sha), call,
                        [page], recheck=recheck, light=bool(args.light_lock))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    editor = commands.add_parser("editor", help="Join from an enrolled Level pages workspace")
    editor.add_argument("--workspace", type=Path, required=True)
    editor.add_argument("--id", required=True)
    editor.add_argument("--service", required=True)
    editor.add_argument("--at", type=int, required=True)
    edit_pages = editor.add_mutually_exclusive_group(required=True)
    edit_pages.add_argument("--lock", nargs=2, type=int)
    edit_pages.add_argument("--light-lock", nargs=2, type=int)
    pin = commands.add_parser("pin", help="Resolve a ledger snapshot against published products")
    pin.add_argument("spec", type=Path)
    pin.add_argument("--archive", required=True, type=Path)
    pin.add_argument("--world-pages", default="WorldPages")
    pin.add_argument("--workspace", required=True)
    pin.add_argument("--out", required=True, type=Path)
    host = commands.add_parser("serve")
    host.add_argument("manifest", type=Path)
    host.add_argument("--port", type=int, default=8766)
    host.add_argument("--registry", type=Path, help="Local asset permission registry")
    client = commands.add_parser("join")
    client.add_argument("--server", type=int, required=True)
    client.add_argument("--world-pages", default="WorldPages")
    client.add_argument("--workspace", required=True)
    client.add_argument("--cache", required=True)
    client.add_argument("--cache-mib", type=int,
                        help="Bound stored payloads, keeping the latest revision per workspace")
    client.add_argument("--hold", action="store_true",
                        help="Renew the checkout until interrupted, then release it")
    pages = client.add_mutually_exclusive_group(required=True)
    pages.add_argument("--lock", nargs=2, type=int, action="append")
    pages.add_argument("--light-lock", nargs=2, type=int, action="append",
                       help="Announce intent without excluding other publishers")
    args = parser.parse_args()
    if args.command == "pin":
        spec = json.loads(args.spec.read_text(encoding="utf-8"))
        call = world_pages(args.world_pages, args.workspace, spec["pipe"])
        manifest = pin_manifest(spec, args.archive, call)
        with args.out.open("x", encoding="utf-8") as output:
            json.dump(manifest, output, indent=2)
        return
    token = os.environ.get("TOURMALINE_CHECKOUT_TOKEN", "")
    if args.command == "serve" and args.registry:
        from tools.asset_permissions import PermissionRegistry
        serve(args.manifest, args.port, "", registry=PermissionRegistry(args.registry))
        return
    if len(token) < 32:
        parser.error("set TOURMALINE_CHECKOUT_TOKEN to a private random secret")
    if args.command == "editor":
        join_editor(args, token)
        return
    if args.command == "serve":
        serve(args.manifest, args.port, token)
    else:
        manifest = request(args.server, token)
        call = world_pages(args.world_pages, args.workspace, manifest["pipe"])
        with closing(AssetCache(args.cache, budget=_cache_budget(args))) as cache:
            receipt = checkout(manifest, cache, lambda sha: request(args.server, token, sha),
                               call, [dict(x=x, z=z) for x, z in args.light_lock or args.lock],
                               light=bool(args.light_lock))
        print(json.dumps(receipt), flush=True)
        if args.hold:
            def authorize():
                if request(args.server, token) != manifest:
                    raise RuntimeError("checkout manifest changed")
            try:
                CheckoutSession(receipt, call, authorize).hold(threading.Event())
            except KeyboardInterrupt:
                pass


if __name__ == "__main__":
    main()
