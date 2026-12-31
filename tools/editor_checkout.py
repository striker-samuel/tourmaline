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


class _Control(socketserver.StreamRequestHandler):
    timeout = 65

    def handle(self):
        host = self.server
        try:
            request = _receive(self.rfile)
            if not isinstance(request, dict) or not isinstance(request.get("token"), str):
                return
            if not hmac.compare_digest(host.token, request["token"].encode()):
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
                self.rfile.read(1)  # Closing the control connection revokes the grant.
            finally:
                host.staging.revoke(grant)
        except (KeyError, ValueError, BufferError, OSError, TypeError):
            return


def serve(path, port, token):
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


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    host = commands.add_parser("serve")
    host.add_argument("manifest", type=Path)
    host.add_argument("--port", type=int, default=8766)
    client = commands.add_parser("join")
    client.add_argument("--server", type=int, required=True)
    client.add_argument("--world-pages", default="WorldPages")
    client.add_argument("--workspace", required=True)
    client.add_argument("--cache", required=True)
    client.add_argument("--lock", nargs=2, type=int, action="append", required=True)
    args = parser.parse_args()
    token = os.environ.get("TOURMALINE_CHECKOUT_TOKEN", "")
    if len(token) < 32:
        parser.error("set TOURMALINE_CHECKOUT_TOKEN to a private random secret")
    if args.command == "serve":
        serve(args.manifest, args.port, token)
    else:
        manifest = request(args.server, token)
        call = world_pages(args.world_pages, args.workspace, manifest["pipe"])
        with closing(AssetCache(args.cache)) as cache:
            print(json.dumps(checkout(manifest, cache,
                                      lambda sha: request(args.server, token, sha), call,
                                      [dict(x=x, z=z) for x, z in args.lock])))


if __name__ == "__main__":
    main()
