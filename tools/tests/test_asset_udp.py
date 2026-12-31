# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
import concurrent.futures
import dataclasses
import hashlib
import io
from pathlib import Path
import socket
import tempfile
import threading
import unittest
from unittest.mock import patch

try:
    from tools import asset_udp as udp
except ModuleNotFoundError as error:
    if error.name not in ("google", "google.protobuf", "asset_udp_pb2"):
        raise
    raise unittest.SkipTest("Generate optional Protobuf bindings per docs/asset_udp.md")

from tools.shared_asset_repository import SharedArchive


def digest(data):
    return hashlib.sha256(data).digest()


class AssetTransferTests(unittest.TestCase):
    def setUp(self):
        self.server = udp.StagingServer()

    def listen(self):
        sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        self.addCleanup(sock.close)
        sock.bind(("127.0.0.1", 0))
        stop = threading.Event()
        thread = threading.Thread(target=self.server.serve, args=(sock, stop))
        thread.start()
        self.addCleanup(thread.join)
        self.addCleanup(stop.set)
        return sock.getsockname()[1]

    def test_editor_upload_explicit_publish_and_pinned_download(self):
        port = self.listen()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            source = root / "source"
            source.mkdir()
            (source / "hero.ma").write_bytes(b"source")
            store = SharedArchive(source, root / "archive", root / "cache", settle=0)
            store.scan()
            asset = store.sources()[0]["asset_id"]
            data = bytes(range(256)) * 16 + b"tail"
            grant = self.server.allow_upload(digest(data), len(data))
            udp.transfer(port, grant, data)
            self.assertFalse(store.products())
            staged = self.server.staged(grant)
            product = store.publish(asset, 1, "mesh", "", "hero.bin",
                                    io.BytesIO(staged), len(staged))
            blob = store.blob(store.archive, product["artifact_sha256"])
            reader = self.server.allow_download(blob.read_bytes())
            store.publish(asset, 1, "mesh", "", "hero.bin", io.BytesIO(b"new"), 3)
            self.assertEqual(udp.transfer(port, reader), data)

    def test_concurrent_editors_and_boundaries(self):
        port = self.listen()

        def roundtrip(data):
            writer = self.server.allow_upload(digest(data), len(data))
            udp.transfer(port, writer, data)
            reader = self.server.allow_download(self.server.staged(writer))
            return udp.transfer(port, reader)

        assets = [b"", b"x" * 1024, b"y" * 1025, b"z" * 2048]
        with concurrent.futures.ThreadPoolExecutor(4) as pool:
            self.assertEqual(list(pool.map(roundtrip, assets)), assets)

    def test_lost_final_ack_and_data(self):
        original = self.server.handle
        dropped = set()

        def lose_once(raw):
            reply = original(raw)
            key = udp.Datagram.FromString(raw).transfer_id
            if key not in dropped:
                dropped.add(key)
                return None
            return reply

        self.server.handle = lose_once
        port = self.listen()
        writer = self.server.allow_upload(digest(b"a"), 1)
        udp.transfer(port, writer, b"a")
        reader = self.server.allow_download(self.server.staged(writer))
        self.assertEqual(udp.transfer(port, reader), b"a")
        self.assertEqual(len(dropped), 2)

    def test_reorder_duplicates_and_bad_digest(self):
        grant = self.server.allow_upload(digest(b"a" * 1025), 1025)

        def put(index, data):
            raw = udp._encode(grant, udp.REQUEST, udp.Frame(index=index, put=data))
            self.assertLessEqual(len(raw), udp.MAX_PACKET)
            return self.server.handle(raw)

        self.assertIsNone(put(1, b"a"))
        self.assertIsNone(put(0, b"a"))
        reply = put(0, b"a" * 1024)
        self.assertIsNotNone(reply)
        self.assertEqual(put(0, b"a" * 1024), reply)
        self.assertIsNone(put(0, b"b" * 1024))
        self.assertIsNone(self.server.staged(grant))
        bad = put(1, b"b")
        self.assertTrue(udp._verify(grant, udp.REPLY, udp._parse(bad)).corrupt)
        self.assertEqual(put(1, b"a"), bad)
        self.assertIsNone(self.server.staged(grant))

    def test_invalid_packets_and_revocation(self):
        grant = self.server.allow_download(b"abc")
        get = udp.Frame(get=True)
        valid = udp._encode(grant, udp.REQUEST, get)
        other = self.server.allow_download(b"other")
        forged = dataclasses.replace(grant, key=other.key)
        for raw in (b"\xff", valid + bytes(1200), udp._encode(forged, udp.REQUEST, get),
                    udp._encode(grant, udp.REPLY, get),
                    udp._encode(grant, udp.REQUEST, udp.Frame(index=1, get=True)),
                    udp._encode(grant, udp.REQUEST, udp.Frame(put=b"abc"))):
            self.assertIsNone(self.server.handle(raw))
        self.assertTrue(self.server.handle(valid))
        self.server.revoke(grant)
        self.assertIsNone(self.server.handle(valid))

    def test_download_digest_and_retry_limit(self):
        port = self.listen()
        grant = self.server.allow_download(b"abc")
        with self.assertRaises(ValueError):
            udp.transfer(port, dataclasses.replace(grant, digest=digest(b"def")))
        self.server.revoke(grant)
        with self.assertRaises(TimeoutError):
            udp.transfer(port, grant)

    def test_expiry_and_limits(self):
        with self.assertRaises(ValueError):
            self.server.allow_upload(bytes(32), udp.MAX_ASSET + 1)
        with patch.object(udp.time, "monotonic", return_value=1) as clock:
            for _ in range(udp.MAX_ACTIVE):
                grant = self.server.allow_download(b"", ttl=1)
            with self.assertRaises(BufferError):
                self.server.allow_download(b"")
            clock.return_value = 2
            raw = udp._encode(grant, udp.REQUEST, udp.Frame(get=True))
            self.assertIsNone(self.server.handle(raw))
            self.server.allow_download(b"")


class EditorCheckoutTests(unittest.TestCase):
    def setUp(self):
        from tools import editor_checkout
        self.client = editor_checkout
        root = tempfile.TemporaryDirectory()
        self.addCleanup(root.cleanup)
        self.root = Path(root.name)
        self.cache = editor_checkout.AssetCache(self.root / "editor.db")
        self.addCleanup(self.cache.close)
        self.page = {"x": -1, "z": 0}
        self.level = dict(project="1" * 32, level="2" * 32, world=7)
        self.uid = "3" * 32
        self.manifest = dict(pipe="grove", level=self.level, at=1, pages=[self.page],
                             streams=[dict(uid=self.uid, version="v1", name=name, file=name)
                                      for name in ("mesh", "texture")])

    def test_cache_survives_reopen_and_rejects_rebinding(self):
        item = dict(self.manifest["streams"][0], sha256=digest(b"mesh").hex())
        self.cache.ensure("a", item, lambda: b"mesh")
        self.cache.ensure("a", dict(item, version="v2"), self.fail)
        self.assertEqual(self.cache.db.execute("SELECT COUNT(*) FROM blobs").fetchone()[0], 1)
        other = dict(item, sha256=digest(b"other").hex())
        with self.assertRaises(ValueError):
            self.cache.ensure("a", other, lambda: b"other")
        self.cache.ensure("b", other, lambda: b"other")
        self.cache.close()
        cache = self.client.AssetCache(self.root / "editor.db")
        self.addCleanup(cache.close)
        self.assertEqual(len(cache.inventory("a")), 2)
        self.assertEqual(cache.read("a", self.uid, "v1", "mesh"), b"mesh")
        self.assertEqual(cache.read("b", self.uid, "v1", "mesh"), b"other")
        with cache.db:
            cache.db.execute("UPDATE blobs SET data=X'00' WHERE project='a'")
        self.assertIsNone(cache.read("a", self.uid, "v1", "mesh"))
        cache.ensure("a", item, lambda: b"mesh")
        self.assertEqual(cache.read("a", self.uid, "v1", "mesh"), b"mesh")

    def test_quota_reclaims_old_bytes_but_retains_bindings(self):
        path = self.root / "limited.db"
        cache = self.client.AssetCache(path, budget=8)
        self.addCleanup(cache.close)

        def item(version, data):
            return dict(uid=self.uid, version=version, name="mesh", sha256=digest(data).hex())

        first, second, empty = item("a", b"aaaa"), item("b", b"bbbb"), item("0", b"")
        cache.ensure("p", empty, bytes)
        cache.ensure("p", first, lambda: b"aaaa")
        cache.ensure("p", dict(first, version="alias"), self.fail)
        cache.pin_checkout("p", "west", 1, [first])
        cache.pin_checkout("p", "east", 1, [first])
        cache.ensure("p", second, lambda: b"bbbb")
        cache.pin_checkout("p", "west", 2, [second])
        third = item("c", b"cccc")
        with self.assertRaisesRegex(ValueError, "budget"):
            cache.ensure("p", third, lambda: b"cccc")
        self.assertIsNone(cache.read("p", self.uid, "c", "mesh"))
        self.assertEqual(cache.read("p", self.uid, "alias", "mesh"), b"aaaa")
        cache.pin_checkout("p", "east", 2, [])
        cache.ensure("p", third, lambda: b"cccc")
        self.assertIsNone(cache.read("p", self.uid, "a", "mesh"))
        self.assertEqual({row[1] for row in cache.inventory("p")}, {"0", "b", "c"})
        self.assertEqual(cache.read("p", self.uid, "0", "mesh"), b"")
        other = self.client.AssetCache(path, budget=8)
        self.addCleanup(other.close)
        with self.assertRaisesRegex(ValueError, "immutable"):
            other.ensure("p", item("a", b"dddd"), lambda: b"dddd")
        with self.assertRaisesRegex(ValueError, "older"):
            other.pin_checkout("p", "west", 1, [first])
        with self.assertRaisesRegex(ValueError, "missing"):
            other.pin_checkout("p", "east", 3, [first])
        other.ensure("p", first, lambda: b"aaaa")
        self.assertEqual(cache.read("p", self.uid, "alias", "mesh"), b"aaaa")
        self.assertEqual(cache.read("p", self.uid, "b", "mesh"), b"bbbb")
        self.assertEqual(cache.db.execute("SELECT sum(length(data)) FROM blobs").fetchone(), (8,))

    def test_migrated_cache_honors_pins_and_repairs_evicted_chunks(self):
        path = self.root / "prior.db"
        data = b"12345678"
        big = dict(uid=self.uid, version="v1", name="large", size=8,
                   chunks=[digest(data[:4]).hex(), digest(data[4:]).hex()],
                   sha256=digest(data).hex())
        other = dict(uid=self.uid, version="v2", name="mesh", sha256=digest(b"mesh").hex())
        parts = dict(zip(big["chunks"], [data[:4], data[4:]]))
        with patch.object(udp, "MAX_ASSET", 4):
            prior = self.client.AssetCache(path)
            try:
                prior.ensure_chunks("p", big, parts.__getitem__)
                prior.pin_checkout("p", "west", 1, [big])
                prior.db.execute("DROP TABLE checkout_heads")
            finally:
                prior.close()
            cache = self.client.AssetCache(path, budget=8)
            self.addCleanup(cache.close)
            with self.assertRaisesRegex(ValueError, "budget"):
                cache.ensure("p", other, lambda: b"mesh")
            cache.pin_checkout("p", "west", 2, [])
            cache.ensure("p", other, lambda: b"mesh")
            self.assertIsNone(cache.read("p", self.uid, "v1", "large"))
            cache.ensure_chunks("p", big, parts.__getitem__)
            self.assertEqual(cache.read("p", self.uid, "v1", "large"), data)
            self.assertIsNone(cache.read("p", self.uid, "v2", "mesh"))

    def test_quota_protects_incoming_set_before_sync(self):
        from unittest.mock import Mock
        cache = self.client.AssetCache(self.root / "small.db", budget=5)
        self.addCleanup(cache.close)
        streams = [dict(uid=self.uid, version="v1", name=key, sha256=digest(key.encode()).hex())
                   for key in ("mesh", "skin")]
        rpc = Mock(side_effect=[dict(identity=dict(level=self.level)), 1])
        files = {stream["sha256"]: stream["name"].encode() for stream in streams}
        with self.assertRaisesRegex(ValueError, "budget"):
            self.client.checkout(dict(self.manifest, streams=streams), cache, files.__getitem__,
                                 rpc, [self.page])
        self.assertEqual(rpc.call_count, 2)
        self.assertEqual(cache.read(self.level["project"], self.uid, "v1", "mesh"), b"mesh")
        with patch.object(udp, "MAX_ASSET", 4):
            stream = dict(streams[0], chunks=["first", "last"], size=6)
            with self.assertRaisesRegex(ValueError, "exceeds"):
                cache.ensure_chunks("q", stream, self.fail)
        with self.assertRaisesRegex(ValueError, "positive"):
            self.client.AssetCache(self.root / "bad.db", budget=0)

    def publications(self):
        from tools.shared_asset_repository import SharedArchive
        root = self.root / "source"
        root.mkdir()
        (root / "tree.ma").write_bytes(b"input mesh")
        (root / "leaves.tga").write_bytes(b"input texture")
        archive = self.root / "archive"
        store = SharedArchive(root, archive, self.root / "staging", settle=0)
        store.scan()
        pins = {}
        for item in store.sources():
            source_id = item["asset_id"]
            content = item["current_path"].encode()
            result = store.publish(source_id, 1, "mesh", "", "product.blob",
                                   io.BytesIO(content), len(content))
            pins[source_id.replace("-", "")] = dict(streams=dict(main=result["publish_id"]))
        mesh, texture = sorted(pins)
        pins[mesh]["requires"] = [texture]
        pins[texture]["requires"] = [mesh]
        return mesh, pins, archive

    def test_registry_closure_is_pinned_before_serving(self):
        from unittest.mock import Mock
        uid, pins, archive = self.publications()
        spec = dict(level=self.level, pipe="test", pages=[self.page], at=5, products=pins)
        status = dict(identity=dict(level=self.level))
        records = [dict(version=dict(scope=self.page), nodes=[dict(asset=uid)])]
        def pin(end=5):
            call = Mock(side_effect=[status, 5, records, end])
            result = self.client.pin_manifest(spec, archive, call)
            self.assertEqual(call.call_args_list[2].kwargs, dict(pages=[self.page], at=5))
            return result
        with self.assertRaisesRegex(ValueError, "changed"):
            pin(6)
        dep = pins[uid]["requires"][0]
        other = pins.pop(dep)
        with self.assertRaisesRegex(ValueError, "missing product"):
            pin()
        pins[dep] = pins[uid]
        with self.assertRaisesRegex(ValueError, "does not belong"):
            pin()
        pins[dep] = other
        manifest = pin()
        self.assertEqual([row["uid"] for row in manifest["streams"]], sorted(pins))
        self.assertEqual(manifest, pin())
        first = Path(manifest["streams"][0]["file"])
        first.write_bytes(b"corrupt")
        with self.assertRaisesRegex(ValueError, "published stream digest"):
            self.client.bind_files(manifest, self.root)

    def test_many_grants_one_stream_without_partial_cache_writes(self):
        for size in (19, 20):
            with self.subTest(size=size), patch.object(udp, "MAX_ASSET", 5):
                data = bytes(range(size))
                (self.root / "big").write_bytes(data)
                stream = dict(uid=self.uid, version=str(size), name="large", file="big")
                files = self.client.bind_files(dict(streams=[stream]), self.root)
                def download(sha):
                    path, offset, length = files[sha]
                    return path.read_bytes()[offset:offset + length]
                self.assertEqual(len(files), 4)
                self.assertNotIn("file", stream)
                with self.assertRaisesRegex(ValueError, "corrupt checkout"):
                    self.cache.ensure_chunks("a", stream, lambda _: b"bad")
                self.assertIsNone(self.cache.read("a", self.uid, str(size), "large"))
                with self.assertRaisesRegex(ValueError, "digest mismatch"):
                    self.cache.ensure_chunks("a", dict(stream, sha256="0" * 64), download)
                self.cache.ensure_chunks("a", stream, download)
                self.cache.ensure_chunks("a", stream, self.fail)
                self.assertEqual(self.cache.read("a", self.uid, str(size), "large"), data)

    def test_control_and_udp_checkout(self):
        import json
        import os
        import subprocess
        import sys

        path = self.root / "world.json"
        path.write_text(json.dumps(self.manifest), encoding="utf-8")
        payloads = {"mesh": b"mesh" * 500, "texture": b"t" * udp.MAX_ASSET + b"tail"}
        for name, data in payloads.items():
            (self.root / name).write_bytes(data)
        token = "a" * 32
        with subprocess.Popen([sys.executable, "-m", "tools.editor_checkout", "serve",
                               path, "--port", "0"], cwd=Path(__file__).resolve().parents[2],
                              stdout=subprocess.PIPE, text=True,
                              env=dict(os.environ, TOURMALINE_CHECKOUT_TOKEN=token)) as host:
            try:
                port = int(host.stdout.readline().split()[1])
                with self.assertRaises(ValueError):
                    self.client.request(port, "bad")
                manifest = self.client.request(port, token)
                self.assertNotIn("file", manifest["streams"][0])
                calls = []

                def call(op, **fields):
                    calls.append(op)
                    if op == "status":
                        return dict(identity=dict(level=self.level))
                    if op == "head":
                        return 1
                    if op == "read":
                        return dict(dirty=False, working=[dict(asset=self.uid)])
                    if op == "reserve":
                        self.assertTrue(fields["exclusive"])
                        self.assertEqual(fields["pages"], [self.page])
                        return dict(granted=True, leases=[dict(scope=self.page, fence=17)])

                receipt = self.client.checkout(manifest, self.cache,
                                               lambda sha: self.client.request(port, token, sha),
                                               call, [self.page])
                self.assertEqual(receipt["fences"], [dict(scope=self.page, fence=17)])
                self.assertEqual(calls, ["status", "head", "sync", "read", "reserve", "head"])
                for name, data in payloads.items():
                    self.assertEqual(self.cache.read("1" * 32, self.uid, "v1", name), data)
            finally:
                host.terminate()
                host.wait(10)

    def test_registry_controls_manifest_and_each_grant(self):
        import json
        import subprocess
        import sys
        import uuid
        from tools.asset_permissions import PermissionRegistry
        path = self.root / "world.json"
        path.write_text(json.dumps(self.manifest), encoding="utf-8")
        for name in ("mesh", "texture"):
            (self.root / name).write_bytes(name.encode() * 500)
        users = self.root / "users.json"
        PermissionRegistry.initialize(users)
        registry = PermissionRegistry(users)
        permission = "product.checkout." + self.level["project"] + ".read"
        token = registry.user_set("editor", [], ["product.read"])
        with subprocess.Popen([sys.executable, "-m", "tools.editor_checkout", "serve",
                               path, "--port", "0", "--registry", users],
                              cwd=Path(__file__).resolve().parents[2],
                              stdout=subprocess.PIPE, text=True) as host:
            try:
                port = int(host.stdout.readline().split()[1])
                with self.assertRaises(ValueError):
                    self.client.request(port, token)
                registry.user_set("editor", [], [permission, "product.read"])
                digest = self.client.request(port, token)["streams"][0]["sha256"]
                self.assertEqual(self.client.request(port, token, digest), b"mesh" * 500)
                uid = str(uuid.UUID(self.uid))
                registry.asset_set(uid, "users", "editor", [])
                for sha in (None, digest):
                    with self.assertRaises(ValueError):
                        self.client.request(port, token, sha)
                registry.asset_clear(uid)
                registry.rotate_token("editor")
                with self.assertRaises(ValueError):
                    self.client.request(port, token, digest)
            finally:
                host.terminate()
                host.wait(10)

    def test_hold_releases_on_authority_loss(self):
        from unittest.mock import Mock, call
        fences = [dict(scope=self.page, fence=17)]
        rpc = Mock(return_value=fences)
        check = Mock(side_effect=[None, PermissionError("lost checkout")])
        session = self.client.CheckoutSession(dict(fences=fences), rpc, check)
        stop = Mock()
        stop.wait.side_effect = [False, False, True]
        with self.assertRaises(PermissionError):
            session.hold(stop)
        self.assertEqual(rpc.call_args_list, [call("renew", fences=fences, ttl=120),
                                              call("release", fences=fences)])
        with self.assertRaises(RuntimeError):
            session.renew()

    def test_denial_and_revision_race(self):
        from unittest.mock import Mock, call
        manifest = dict(self.manifest, streams=[])
        initial = [dict(identity=dict(level=self.level)), 1, True, dict(dirty=False, working=[])]
        denied = Mock(side_effect=initial + [dict(granted=False)])
        with self.assertRaisesRegex(RuntimeError, "denied"):
            self.client.checkout(manifest, self.cache, self.fail, denied, [self.page])
        fences = [dict(scope=self.page, fence=9)]
        race = Mock(side_effect=initial + [dict(granted=True, leases=fences), 2, True])
        with self.assertRaisesRegex(ValueError, "changed"):
            self.client.checkout(manifest, self.cache, self.fail, race, [self.page])
        self.assertEqual(race.call_args_list[-1], call("release", fences=fences))

        light = Mock(side_effect=initial + [dict(granted=True, leases=fences)])
        result = self.client.checkout(manifest, self.cache, self.fail, light, [self.page],
                                      light=True)
        self.assertEqual(result["at"], 1)
        self.assertEqual(light.call_args_list[-1].args[0], "reserve")
        self.assertFalse(light.call_args_list[-1].kwargs["exclusive"])

    def test_checkout_rechecks_authorization_even_with_cached_bytes(self):
        from unittest.mock import Mock, call
        first = dict(self.manifest, streams=[])
        initial = [dict(identity=dict(level=self.level)), 1]
        failed = Mock(side_effect=initial)
        with self.assertRaises(PermissionError):
            self.client.checkout(first, self.cache, self.fail, failed, [self.page],
                                 recheck=Mock(side_effect=PermissionError("access revoked")))
        self.assertEqual(failed.call_args_list, [call("status"), call("head")])
        fences = [dict(scope=self.page, fence=17)]
        rpc = Mock(side_effect=initial + [True, dict(dirty=False, working=[]),
                                         dict(granted=True, leases=fences), True])
        with self.assertRaises(PermissionError):
            self.client.checkout(first, self.cache, self.fail, rpc, [self.page],
                                 recheck=Mock(side_effect=[None, PermissionError("revoked")]))
        self.assertEqual(rpc.call_args_list[-1], call("release", fences=fences))

    def test_native_two_workspaces(self):
        import json
        import os
        import secrets
        import subprocess

        exe = os.environ.get("WORLD_PAGES_EXE")
        if not exe:
            self.skipTest("set WORLD_PAGES_EXE to the service-enabled WorldPages binary")
        ledger = self.root / "ledger.db"
        pipe = "udp_" + secrets.token_hex(8)
        files = [self.root / f"{n}.leveldb" for n in (1, 2)]
        for index, path in enumerate(files):
            ops = [dict(op="init", **self.level, workspace=secrets.token_hex(16))]
            if index == 0:
                ops.append(dict(op="create-ledger"))
            ops.append(dict(op="authorize"))
            subprocess.run([exe, path, ledger], text=True, check=True, timeout=15,
                           input="".join(json.dumps(op) + "\n" for op in ops))
        with subprocess.Popen([exe, "--serve", pipe, ledger, "--wal"], text=True,
                              stdout=subprocess.PIPE) as server:
            try:
                self.assertEqual(server.stdout.readline().strip(), "ready")
                first, second = [self.client.world_pages(exe, path, pipe) for path in files]
                manifest = dict(self.manifest, at=0, streams=[], pipe=pipe)
                receipt = self.client.checkout(manifest, self.cache, self.fail, first, [self.page])
                with self.assertRaisesRegex(RuntimeError, "denied"):
                    self.client.checkout(manifest, self.cache, self.fail, second, [self.page])
                session = self.client.CheckoutSession(receipt, first, lambda: None)
                session.renew()
                uid, pins, archive = self.publications()
                node = dict(id=secrets.token_hex(16), name="Oak", asset=uid, position=[-0.25, 0, 0])
                first("edit", edits=[dict(scope=self.page, nodes=[node])])
                attempt = secrets.token_hex(16)
                first("commit", attempt=attempt, description="Place oak",
                      pages=[self.page], fences=receipt["fences"])
                first("submit", attempt=attempt)
                session.close()
                manifest = self.client.pin_manifest(
                    dict(manifest, at=1, products=pins), archive, first)
                # Exercise the actual editor entry point from outside the source tree.
                import sys
                path = self.root / "host.json"
                path.write_text(json.dumps(manifest), encoding="utf-8")
                script = Path(self.client.__file__).resolve()
                env = dict(os.environ, TOURMALINE_CHECKOUT_TOKEN=secrets.token_hex(32),
                           WORLD_PAGES_EXE=str(Path(exe).resolve()))
                with subprocess.Popen([sys.executable, script, "serve", path, "--port", "0"],
                                      stdout=subprocess.PIPE, text=True, cwd=self.root, env=env) as host:
                    try:
                        env["TOURMALINE_CHECKOUT_PORT"] = host.stdout.readline().split()[1]
                        command = [sys.executable, script, "editor", "--workspace", files[1].resolve(),
                                   "--id", second("status")["identity"]["id"], "--service", pipe,
                                   "--lock", "-1", "0", "--at"]
                        stale = subprocess.run(command + ["0"], text=True, capture_output=True,
                                               cwd=self.root, env=env, timeout=20)
                        self.assertNotEqual(stale.returncode, 0)
                        self.assertIn("revision changed", stale.stderr)
                        self.assertFalse(Path(str(files[1]) + ".sqlite").exists())
                        subprocess.run(command + ["1"], check=True, cwd=self.root, env=env, timeout=20)
                    finally:
                        host.terminate()
                        host.wait(10)
                from contextlib import closing
                with closing(self.client.AssetCache(str(files[1]) + ".sqlite")) as cache:
                    self.assertEqual(len(cache.inventory(self.level["project"])), 2)
                    checked = second("checkout-streams", scope=self.page, asset=uid)
                    self.assertEqual([row["name"] for row in checked], ["main"])
                    self.assertEqual(checked[0]["sha256"], manifest["streams"][0]["sha256"])
                    with cache.db:
                        cache.db.execute("UPDATE blobs SET data=X'00'")
                    with self.assertRaisesRegex(RuntimeError, "digest mismatch"):
                        second("checkout-streams", scope=self.page, asset=uid)
                    # Simulate an incomplete copy made outside the cache API.
                    cache.db.execute("PRAGMA foreign_keys=OFF")
                    with cache.db:
                        cache.db.execute("DELETE FROM streams")
                    cache.db.execute("PRAGMA foreign_keys=ON")
                    with self.assertRaisesRegex(RuntimeError, "Incomplete checkout"):
                        second("checkout-streams", scope=self.page, asset=uid)
                self.assertEqual(second("read", scope=self.page)["working"][0]["name"], "Oak")
                current = second("leases", min=self.page, max=self.page)
                second("release", fences=[dict(scope=self.page, fence=current[0]["fence"])])
                # Both clients may announce the same intent and publish without
                # renewing or attaching their advisory fences.
                streams = {s["sha256"]: Path(s["file"]) for s in manifest["streams"]}
                for rpc in (first, second):
                    result = self.client.checkout(manifest, self.cache,
                                                  lambda sha: streams[sha].read_bytes(), rpc,
                                                  [self.page], light=True)
                    self.assertFalse(result["leases"][0]["exclusive"])

                def commit(rpc, label, **fields):
                    old = rpc("read", scope=self.page)["working"][0]
                    rpc("edit", edits=[dict(scope=self.page, nodes=[dict(old, **fields)])])
                    key = secrets.token_hex(16)
                    frozen = rpc("commit", attempt=key, light=True, description=label,
                                 pages=[self.page])
                    self.assertTrue(frozen["light"])
                    return key

                def publish(rpc, attempt):
                    return rpc("submit", attempt=attempt)

                move = commit(first, "Clear trail", position=[-5, 0, 0])
                rename = commit(second, "Mark specimen", name="Oak 2")
                self.assertEqual(publish(first, move)["revision"], 2)
                self.assertEqual(second("prepare", attempt=rename)["status"], "ready")
                self.assertEqual(publish(second, rename)["revision"], 3)
                page = second("read", scope=self.page)
                self.assertFalse(page["dirty"])
                self.assertEqual(page["working"][0]["position"][0], -5)
                first("sync", at=3, pages=[self.page])
                west = commit(first, "Shade west bank", position=[-7, 0, 0])
                east = commit(second, "Shade east bank", position=[-3, 0, 0])
                self.assertEqual(publish(first, west)["revision"], 4)
                publish(first, commit(first, "Update name", name="Oak 3"))
                blocked = publish(second, east)
                self.assertEqual((blocked["status"], blocked["shelf"]), ("blocked", east))
                self.assertEqual(publish(second, east), blocked)
                # Change HEAD before a reviewer fetches the conflict.
                publish(first, commit(first, "Later edit", position=[-11, 0, 0]))
                owner = second("status")["identity"]["id"]
                viewer = first("status")["identity"]["id"]
                args = dict(owner=owner, attempt=east, scope=self.page)
                with self.assertRaises(RuntimeError):
                    first("conflict-brief", **args)
                second("share-shelf", attempt=east, recipient=viewer)
                brief = first("conflict-brief", **args)
                self.assertEqual(brief["goal"], "Shade east bank")
                self.assertEqual(brief["author"]["goal"], "Update name")
                self.assertEqual([row["goal"] for row in brief["goals"]],
                                 ["Shade west bank", "Update name"])
                self.assertEqual(brief["receipt"]["revision"], 5)
                self.assertEqual(brief["snapshot"], 3)
                with self.assertRaises(RuntimeError):
                    first("conflict-brief", **args, through=6)
                self.assertEqual(first("history", after=0, at=5, scope=dict(x=1, z=2)), [])
                self.assertEqual(brief["base"]["nodes"][0]["position"][0], -5)
                self.assertEqual(brief["submitted"][0]["position"][0], -3)
                self.assertEqual(brief["published"]["nodes"][0]["position"][0], -7)
                second("unshare-shelf", attempt=east, recipient=viewer)
                with self.assertRaises(RuntimeError):
                    first("conflict-brief", **args)
            finally:
                server.terminate()
                server.wait(10)
