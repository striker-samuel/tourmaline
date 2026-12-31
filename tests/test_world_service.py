# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Same-user service with independent CLI processes. Run via CTest."""
import concurrent.futures
import contextlib
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import time
import uuid


def guid(n):
    return f"{n:032x}"


def run(exe, base):
    base = Path(base)
    repo = base / "publish.db"
    name = "test_" + uuid.uuid4().hex
    project, level = guid(1), guid(2)
    a, b = {"x": -1, "z": 0}, {"x": 0, "z": 0}
    registry = base / ".tourmaline"
    registry.mkdir()
    (base / "project.tourproj").write_text(f"version=2\nguid={project}\n")
    registry_path = registry / "assets.db"

    @contextlib.contextmanager
    def registry_writer():
        with contextlib.closing(sqlite3.connect(registry_path)) as db, db:
            yield db

    with registry_writer() as db:
        db.executescript("""
          CREATE TABLE assets(guid,path,kind,size,mtime);
          CREATE TABLE content_ids(guid,path,kind,active,id);
        """)
        db.execute("INSERT INTO assets VALUES(?,?,?,?,?)", (guid(7), "fir", "scene", 200, 1))
        db.execute("INSERT INTO content_ids VALUES(?,?,?,1,4097)", (guid(7), "fir", "scene"))

    @contextlib.contextmanager
    def service(*options):
        cmd = [exe, "--serve", name, repo, "--registry", base, *options]
        with subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as server:
            try:
                assert server.stdout.readline().strip() == "ready", server.stderr.read()
                yield
            finally:
                server.terminate()
                server.wait(10)

    def call(user, *ops, mode="remote", error=""):
        cmd = [exe, base / f"{user}.leveldb"]
        if mode == "remote":
            cmd.extend(["--pipe", name])
        elif mode == "local":
            cmd.append(repo)
        p = subprocess.run(cmd, input="".join(json.dumps(op) + "\n" for op in ops),
                           text=True, capture_output=True, timeout=30)
        rows = [json.loads(s) for s in p.stdout.splitlines()]
        assert p.returncode == int(bool(error)), (cmd, p.stdout[-500:], p.stderr)
        assert len(rows) == len(ops), rows
        if error:
            assert error.lower() in rows[-1]["error"].lower(), rows
            return
        return [r["result"] for r in rows]

    def init(n):
        return dict(op="init", project=project, level=level, workspace=guid(n), world=2**63 + 4)

    def node(n, xpos=-1):
        return dict(id=guid(n), name="Birch", position=[xpos, 2, 0], asset=guid(7))

    def reserve(attempt, pages, ttl=90, exclusive=True):
        return dict(op="reserve", reason="Adjust trunks", pages=pages, ttl=ttl,
                    exclusive=exclusive, attempt=guid(attempt))

    def freeze(attempt, **kw):
        return dict(op="commit", pages=[a], description="Western grove", attempt=guid(attempt), **kw)

    def edit(nodes):
        return dict(op="edit", edits=[dict(scope=a, nodes=nodes)])

    def op(name, attempt):
        return dict(op=name, attempt=guid(attempt))

    def token(lease):
        return dict(scope=lease["scope"], fence=lease["fence"])

    def grant(n, attempt, pages, **kw):
        return call(n, reserve(attempt, pages, **kw))[0]

    enroll = {"op": "authorize"}
    head = {"op": "head"}
    sync = dict(op="sync", pages=[a, b], at=0)
    leases = dict(op="leases", min=a, max=b)
    call(10, init(10), dict(op="create-ledger"), enroll, mode="local")
    for n in (11, 12, 13):
        call(n, init(n), enroll, mode="local")
    call(14, init(14), mode="offline")
    call(10, head, error="unavailable")
    with service():
        call(14, head, error="denied")
        call(10, enroll, error="administration")
        call(10, dict(op="deauthorize"), mode="local")
        call(10, head, error="denied")
        call(10, enroll, mode="local")
        assert call(10, head, sync, op("lookup", 30)) == [0, True, {"status": "unknown_attempt"}]
        call(11, sync)
        assert grant(12, 1, [a], exclusive=False)["granted"]
        held = grant(10, 2, [a])
        assert held["granted"] and held == grant(10, 2, [a])
        fence = token(held["leases"][0])
        assert not grant(11, 3, [b, a])["granted"]
        assert len(call(10, leases)[0]) == 2
        call(11, dict(op="release", fences=[fence]), error="foreign")
        renewed = call(10, dict(op="renew", ttl=60, fences=[fence]))[0]
        assert token(renewed[0]) == fence
        call(11, edit([node(801)]), freeze(31), mode="offline")
        assert call(11, op("submit", 31))[0]["status"] == "blocked"
        frozen = call(11, op("frozen", 31))[0]
        assert call(11, op("shelve", 31), op("read-shelf", 31)) == [True, frozen]
        call(10, op("read-shelf", 31), error="unavailable")
        share = dict(op="share-shelf", attempt=guid(31), recipient=guid(13))
        read_shelf = dict(op="read-shelf", owner=guid(11), attempt=guid(31))
        apply_shelf = dict(read_shelf, op="apply-shelf", rangeBytes=1024)
        call(13, dict(apply_shelf, rangeBytes=0), error="budget")
        call(13, dict(apply_shelf, rangeBytes=33554433), error="budget")
        call(13, read_shelf, error="unavailable")
        call(10, dict(share, owner=guid(11)), error="originating")
        call(10, share, error="unavailable")
        call(11, share)
        call(12, read_shelf, error="unavailable")
        assert call(13, read_shelf) == [frozen]
        granted = dict(owner=guid(11), attempt=guid(31), recipient=guid(13))
        private = dict(granted, recipient="")
        ls = dict(op="shelves")
        assert call(13, ls) == [[granted]]
        assert call(12, ls) == [[]]
        assert call(11, ls, dict(ls, after=private), dict(ls, after=granted)) == [
            [private, granted], [granted], []]
        call(12, dict(ls, after=granted), error="cursor")
        # A multi-buffer payload forces partial reads and writes in the transport.
        grove = [node(i) for i in range(900, 4000)]
        call(10, edit(grove), freeze(30, fences=[fence]), mode="offline")
        prepare, receipt = call(10, op("prepare", 30), op("submit", 30))
        assert prepare["status"] == "ready" and receipt["status"] == "published"
        assert call(10, head) == [1]
        export = dict(op="export-map", at=1, projectRoot=str(base), directory=str(base / "cooked"))
        pin = call(10, export)[0]
        assert pin["placements"] == len(grove) and pin["scenes"] == 1
        assert pin == call(11, export, mode="local")[0]
        assert (base / "cooked" / pin["file"]).is_file()
        batch = call(10, dict(op="batch", pages=[b, a], at=1))[0]
        assert [len(row["nodes"]) for row in batch] == [0, len(grove)]
        call(10, dict(op="batch", pages=[a, a], at=1), error="duplicate")
        manifest = dict(op="manifest", pages=[b, a], at=1)
        plan, = call(10, manifest)
        assert [plan] == call(10, manifest, mode="local")
        assert [r["version"] for r in plan["entries"]] == [r["version"] for r in batch]
        size = plan["entries"][1]["bytes"]
        assert size > 200000 and not plan["entries"][0]["bytes"]
        assert plan["ranges"] == [dict(first=0, count=2, bytes=size)]
        assert call(10, dict(manifest, rangeBytes=size)) == [plan]
        call(10, dict(manifest, rangeBytes=size-1), error="budget")
        call(10, dict(manifest, op="sync", rangeBytes=0), error="budget")
        call(10, dict(manifest, pages=[b, b]), error="duplicate")
        call(10, dict(manifest, at=2), error="snapshot")
        query = dict(op="coverage", min=a, max=b, at=1)
        assert call(11, query) == [dict(at=1, covered=[], unindexed=[dict(min=a, max=b)])]
        build = dict(op="index-region", min=a, max=a, at=1)
        call(11, build, error="local ledger")
        summary, = call(10, build, mode="local")
        cover = dict(at=1, covered=[summary], unindexed=[dict(min=b, max=b)])
        assert call(11, query) == [cover] == call(10, query, mode="local")
        assert call(11, op("lookup", 30)) == [{"status": "unknown_attempt"}]
        call(10, dict(op="release", fences=[fence]))
        policies = {11: "notify", 12: "refresh", 13: "ignore"}
        hints = [dict(scope=a, snapshot=1)]
        watch = dict(op="watch", hints=hints)

        def poll(n):
            return call(n, dict(op="poll", hints=hints, policy=policies[n]))[0]

        for n in policies:
            baseline = poll(n)
            assert baseline["baseline"] and baseline["events"][0]["state"]["availability"] == "available"
        cursor = call(10, watch)[0]["cursor"]
        assert call(10, dict(watch, cursor="wrong"))[0]["reset"]
        call(10, dict(op="edit", edits=[dict(scope=a, remove=True)]),
             freeze(32), op("submit", 32))
        assert call(10, head) == [2]
        assert grant(10, 4, [b])["granted"]
    call(10, head, error="unavailable")
    assert call(10, dict(op="read", scope=a), mode="offline")[0]["working"] == []
    with registry_writer() as db:
        db.execute("UPDATE assets SET mtime=2")
    with service():
        assert call(10, op("lookup", 30), op("submit", 30)) == [receipt, receipt]
        # An authorized client can reproduce the earlier published map after
        # deletion and restart, independent of pending private workspace edits.
        assert call(11, dict(export, expectedDigest=pin["digest"])) == [pin]
        assert call(10, dict(export, at=2))[0]["placements"] == 0
        call(10, dict(export, at=2, expectedDigest=pin["digest"]), error="digest")
        assert call(11, op("read-shelf", 31)) == [frozen]
        assert call(13, read_shelf, apply_shelf) == [frozen, True]
        call(13, apply_shelf, error="local or incoming")
        assert call(13, dict(op="read", scope=a), mode="offline")[0]["working"][0]["id"] == guid(801)
        assert call(13, dict(op="undo"), mode="offline") == [True]
        call(11, dict(share, op="unshare-shelf"))
        call(13, read_shelf, error="unavailable")
        assert call(13, head, ls) == [2, []]
        assert len(call(10, leases)[0]) == 2
        assert call(10, dict(op="fetch", scope=a, at=1))[0]["nodes"][0]["id"] == guid(900)
        assert call(10, dict(op="fetch", scope=a, at=2))[0]["nodes"] == []
        assert call(10, dict(op="scan", min=a, max=b, at=2))[0][0]["generation"] == 2
        assert call(11, query) == [cover]
        compare = dict(query, op="compare-content", max=a, **{"from": 1})
        assert call(11, compare) == [dict(matched=1, scanned=0, changed=[])]
        diff, = call(11, dict(compare, at=2))
        assert diff["matched"] == 0 and diff["scanned"] == 2 and diff["changed"][0]["generation"] == 2
        assert call(11, dict(query, at=2)) == [dict(at=2, covered=[], unindexed=[dict(min=a, max=b)])]
        assert len(call(10, dict(op="history", after=0, at=2))[0]) == 2
        event = call(10, dict(watch, cursor=cursor))[0]["events"][0]
        assert event["affected"] == hints and event["previous"] != event["state"]["version"]
        assert not call(10, dict(op="watch", hints=[dict(scope=a, snapshot=2)]))[0]["events"]
        for n in policies:
            assert poll(n)["events"] == [event]
            assert not poll(n)["events"]
            notices = call(n, dict(op="notices"), mode="offline")[0]
            if n == 13:
                assert not notices
            else:
                assert len(notices) == 1 and notices[0]["policy"] == policies[n]
                call(n, dict(op="dismiss", id=notices[0]["id"]), mode="offline")
        with registry_writer() as db:
            db.execute("DELETE FROM assets")
            db.execute("UPDATE content_ids SET active=0")
        assert poll(11)["events"][0]["state"]["availability"] == "retired"
        call(10, export, error="No active project Scene ID")
        assert call(10, head) == [2]
        # Active access is checked again on every call, including resume.
        call(10, dict(op="deauthorize"), mode="local")
        call(10, dict(watch, cursor=cursor), error="denied")
        call(10, enroll, mode="local")
        old = token(next(l for l in call(11, leases)[0] if l["scope"] == b))
        call(10, dict(op="revoke", reason="Maintenance", **old), mode="local")
        with concurrent.futures.ThreadPoolExecutor(2) as pool:
            race = list(pool.map(lambda user: grant(user, 42, [b], ttl=1), (10, 11)))
        assert sum(g["granted"] for g in race) == 1
        winner = next(g for g in race if g["granted"])
        first = token(winner["leases"][0])
        assert first["fence"] > old["fence"]
        time.sleep(1.05)
        new = grant(12, 99, [b])
        assert new["granted"] and new["leases"][0]["fence"] > first["fence"]
        call(10 if race[0]["granted"] else 11, dict(op="release", fences=[first]), error="stale")
        assert call(11, head) == [2]
        archive = base / "checkpoint.db"
        saved = subprocess.run([exe, "--backup-ledger", repo, archive], text=True,
                               capture_output=True, check=True, timeout=30)
        assert json.loads(saved.stdout)["backup"]
        assert call(10, head) == [2]
    print("IPC restart, stale owner, exclusive race, shelf, receipt and three subscription policies passed.")
    # Switch only the test service to a fresh destination. Old authorization,
    # lease tokens and cursors have no effect on the restored timeline.
    repo = base / "restored.db"
    restored = subprocess.run([exe, "--restore-ledger", archive, repo, base / "11.leveldb"],
                              text=True, capture_output=True, check=True, timeout=30)
    assert json.loads(restored.stdout)["digest"] == json.loads(saved.stdout)["digest"]
    with service():
        call(11, head, error="denied")
        call(10, enroll, mode="local")
        call(11, enroll, mode="local")
        call(12, head, error="denied")
        assert call(11, head, leases, op("read-shelf", 31)) == [2, [], frozen]
        assert call(10, op("lookup", 30)) == [receipt]
        assert call(10, dict(watch, cursor=cursor))[0]["reset"]
        assert grant(11, 130, [b])["leases"][0]["fence"] > new["leases"][0]["fence"]
    print("Restored service required enrollment and preserved receipts and private shelves.")

    # Separate workspaces share a page. Each commit is frozen before either
    # publishes. The second submit must preserve the other user's placement.
    with service("--wal"):
        with contextlib.closing(sqlite3.connect(repo)) as db:
            assert db.execute("PRAGMA journal_mode").fetchone()[0] == "wal"
        for user in (20, 21):
            call(user, init(user), enroll, mode="local")
            call(user, dict(sync, at=2))
            assert grant(user, 1, [a], exclusive=False)["granted"]
            call(user, edit([node(user, -user)]), freeze(2, light=True))
        assert call(20, op("submit", 2))[0]["revision"] == 3
        assert call(21, op("submit", 2))[0]["revision"] == 4
        both = call(21, dict(op="read", scope=a))[0]["working"]
        assert {n["id"] for n in both} == {guid(20), guid(21)}
        call(20, dict(sync, at=4))
        call(21, edit([node(21, -21)]),
             dict(freeze(3, light=True), description="Remove roadside tree"))
        call(20, edit([node(20, -25), node(21, -21)]),
             dict(freeze(3, light=True), description="Move tree behind gate"), op("submit", 3))
        clash, = call(21, op("submit", 3))
        assert clash["status"] == "blocked" and clash["shelf"] == guid(3)
        assert clash["issues"][0]["reason"].startswith("Delete versus edit")
        backup = base / "light.db"
        subprocess.run([exe, "--backup-ledger", repo, backup], text=True,
                       capture_output=True, check=True, timeout=30)
    # The submitting workspace can recover both sides from the backup alone.
    repo = base / "light-restored.db"
    subprocess.run([exe, "--restore-ledger", backup, repo, base / "21.leveldb"],
                   text=True, capture_output=True, check=True, timeout=30)
    with service():
        call(21, enroll, mode="local")
        brief, retry = call(21, dict(op("conflict-brief", 3), scope=a), op("submit", 3))
        assert retry == clash and brief["goal"] == "Remove roadside tree"
        assert [row["goal"] for row in brief["goals"]] == ["Move tree behind gate"]
        assert len(brief["submitted"]) == 1 and len(brief["published"]["nodes"]) == 2
    print("Light mode merged additions and preserved the conflict through backup and restore.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        run(sys.argv[1], Path(directory))
