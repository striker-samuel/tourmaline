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
import threading

from tools import asset_udp as udp


class AssetCache:
    """One private SQLite file per client, with project-local deduplication."""

    def __init__(self, path):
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

    def inventory(self, project):
        return self.db.execute("""
            SELECT uid, version, name, digest FROM streams
            WHERE project=? ORDER BY uid, version, name
        """, (project,)).fetchall()

    def ensure(self, project, stream, download):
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
            self.db.execute("INSERT OR IGNORE INTO streams VALUES(?,?,?,?,?)", (*key, digest))
            actual = self.db.execute("""
                SELECT digest FROM streams WHERE project=? AND uid=? AND version=? AND name=?
            """, key).fetchone()
            if actual != (digest,):
                raise ValueError("immutable stream binding changed")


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
            with host.files[request["digest"]].open("rb") as source:
                data = source.read(udp.MAX_ASSET + 1)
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


def serve(path, port, token, *, registry=None):
    if registry is None and len(token) < 32:
        raise ValueError("private checkout token required")
    manifest = json.loads(path.read_text(encoding="utf-8"))
    files = {}
    for stream in manifest["streams"]:
        source = path.parent / stream.pop("file")
        with source.open("rb") as f:
            data = f.read(udp.MAX_ASSET + 1)
        if len(data) > udp.MAX_ASSET:
            raise ValueError("split large streams into smaller named parts")
        digest = hashlib.sha256(data).hexdigest()
        stream["sha256"] = digest
        files[digest] = source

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


def checkout(manifest, cache, download, call, pages):
    identity = call("status")["identity"]["level"]
    if identity != manifest["level"] or call("head") != manifest["at"]:
        raise ValueError("wrong workspace or stale world manifest")
    if not pages or any(page not in manifest["pages"] for page in pages):
        raise ValueError("select pages in this world")
    assets = {}
    for stream in manifest["streams"]:
        uid, version = stream["uid"], stream["version"]
        if assets.setdefault(uid, version) != version:
            raise ValueError("ambiguous asset version")
        cache.ensure(identity["project"], stream, lambda: download(stream["sha256"]))

    call("sync", at=manifest["at"], pages=manifest["pages"])
    for scope in manifest["pages"]:
        page = call("read", scope=scope)
        if page["dirty"] or "incoming" in page:
            raise ValueError("resolve pending workspace changes before checkout")
        if any(node["asset"] and node["asset"] not in assets for node in page["working"]):
            raise ValueError("missing asset in manifest")

    result = call("reserve", attempt=secrets.token_hex(16), reason="Editor checkout",
                  pages=pages, ttl=120, exclusive=True)
    if not result["granted"]:
        raise RuntimeError("exclusive page reservation denied")
    fences = [dict(scope=item["scope"], fence=item["fence"]) for item in result["leases"]]
    try:
        if call("head") != manifest["at"]:
            raise ValueError("world changed during checkout")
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    host = commands.add_parser("serve")
    host.add_argument("manifest", type=Path)
    host.add_argument("--port", type=int, default=8766)
    host.add_argument("--registry", type=Path, help="Local asset permission registry")
    client = commands.add_parser("join")
    client.add_argument("--server", type=int, required=True)
    client.add_argument("--world-pages", default="WorldPages")
    client.add_argument("--workspace", required=True)
    client.add_argument("--cache", required=True)
    client.add_argument("--hold", action="store_true",
                        help="Renew the checkout until interrupted, then release it")
    client.add_argument("--lock", nargs=2, type=int, action="append", required=True)
    args = parser.parse_args()
    token = os.environ.get("TOURMALINE_CHECKOUT_TOKEN", "")
    if args.command == "serve" and args.registry:
        from tools.asset_permissions import PermissionRegistry
        serve(args.manifest, args.port, "", registry=PermissionRegistry(args.registry))
        return
    if len(token) < 32:
        parser.error("set TOURMALINE_CHECKOUT_TOKEN to a private random secret")
    if args.command == "serve":
        serve(args.manifest, args.port, token)
    else:
        manifest = request(args.server, token)
        call = world_pages(args.world_pages, args.workspace, manifest["pipe"])
        with closing(AssetCache(args.cache)) as cache:
            receipt = checkout(manifest, cache, lambda sha: request(args.server, token, sha),
                               call, [dict(x=x, z=z) for x, z in args.lock])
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
