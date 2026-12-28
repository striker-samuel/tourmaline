# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Two independent command line workspaces, with no editor or network."""
import hashlib
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile


def identity(i):
    return f"{i:032x}"


def run(exe, base):
    base = Path(base)
    repo = base / "shared.db"
    cells = [{"x": -1, "z": 0}, {"x": 0, "z": 0}]
    name = "Larch \u00e9"

    def send(user, *ops, offline=False, expect_error=False):
        cmd = [exe, base / f"{user}.leveldb"]
        if not offline:
            cmd.append(repo)
        p = subprocess.run(cmd, input="".join(json.dumps(op) + "\n" for op in ops),
                           text=True, capture_output=True, timeout=30)
        rows = [json.loads(s) for s in p.stdout.splitlines()]
        assert p.returncode == int(expect_error), (cmd, p.stdout, p.stderr)
        assert len(rows) == len(ops) and rows[-1]["ok"] != expect_error, rows
        return rows if expect_error else [r["result"] for r in rows]

    def init(user):
        return dict(op="init", project=identity(1), level=identity(2),
                    workspace=identity(user), world=2**63 + 8)

    def sync(at):
        return dict(op="sync", at=at, pages=cells)

    def change(label):
        obj = dict(id=identity(5), asset=identity(7), name=label, position=[-0.01, 1, 0])
        return dict(op="edit", edits=[dict(scope=cells[0], nodes=[obj])])

    def freeze(i):
        return dict(op="commit", description="Edit western page", attempt=identity(i), pages=[cells[0]])

    def submit(i):
        return dict(op="submit", attempt=identity(i))

    send(10, init(10), dict(op="create-ledger"), sync(0))
    send(11, init(11), sync(0))
    send(10, change(name), offline=True)
    position = dict(op="set-position", scope=cells[0], node=identity(5), position=[0, 7, .125])
    assert send(10, position, dict(op="linked-pages", scope=cells[1]), offline=True) == [cells[1], cells]
    assert send(10, dict(op="undo"), offline=True) == [True]
    send(10, freeze(4), offline=True)
    send(11, change("Ben"), dict(op="undo"), offline=True)
    send(11, dict(op="redo"), freeze(5), offline=True)
    result = send(10, dict(op="head"), dict(op="prepare", attempt=identity(4)), submit(4))
    assert result[0] == 0 and result[1]["status"] == "ready" and result[2]["status"] == "published"
    assert result[2] == send(10, submit(4))[0]
    with sqlite3.connect(repo) as db:
        raw = db.execute("SELECT payload FROM objects").fetchone()[0]
        assert hashlib.sha256(raw.encode("ascii")).hexdigest() == result[2]["versions"][0]["digest"]
    db.close()
    # Independently pin the square format, signed coordinates and child order.
    query = dict(min=dict(x=-2, z=0), max=dict(x=-1, z=1), at=1)
    summary, = send(10, dict(op="index-region", **query))
    prefix = f"tourmaline/pages/1/{identity(1)}/{identity(2)}/{2**63 + 8}/"

    def digest(body):
        return hashlib.sha256((prefix + body).encode("ascii")).hexdigest()

    page = result[2]["versions"][0]["digest"]
    children = [digest("-2/0/0/empty"), digest("-1/0/0/page/" + page),
                digest("-2/1/0/empty"), digest("-1/1/0/empty")]
    assert summary["digest"] == digest("-2/0/1/quad/" + "/".join(children))
    assert send(11, dict(op="coverage", **query)) == [dict(at=1, covered=[summary], unindexed=[])]
    # Lose the incoming page after the server retained the terminal
    # response. Restart both processes and continue at that exact snapshot.
    with sqlite3.connect(repo) as db:
        db.execute("UPDATE objects SET payload='damaged' WHERE digest=?", (page,))
    db.close()
    send(11, submit(5), expect_error=True)
    state = dict(op="comparison", attempt=identity(5))
    one = dict(op="conflict", attempt=identity(5), scope=cells[0])
    before, = send(11, state, offline=True)
    assert before["incomplete"] and before["pages"] == 1 and before["bytes"] > 0
    send(11, one, offline=True, expect_error=True)
    send(11, dict(op="resolve", choice="incoming", attempt=identity(5)),
         offline=True, expect_error=True)
    send(11, change("Successor"), offline=True)
    # A restored ledger predating the blocked attempt has no receipt. The
    # retry must perform a lookup only, never issue a new publication.
    with sqlite3.connect(repo) as db:
        lost = db.execute("SELECT * FROM receipts WHERE workspace=?", (identity(11),)).fetchone()
        db.execute("DELETE FROM receipts WHERE workspace=?", (identity(11),))
    db.close()
    failed, = send(11, submit(5), expect_error=True)
    assert "receipt" in failed["error"]
    with sqlite3.connect(repo) as db:
        assert db.execute("SELECT count(*) FROM receipts WHERE workspace=?", (identity(11),)).fetchone() == (0,)
        db.execute("INSERT INTO receipts VALUES(?,?,?,?)", lost)
        db.execute("UPDATE objects SET payload=? WHERE digest=?", (raw, page))
    db.close()
    assert send(11, submit(5))[0]["status"] == "blocked"
    after, single = send(11, state, one, offline=True)
    assert not after["incomplete"] and after["bytes"] > before["bytes"]
    send(11, dict(one, scope=cells[1]), offline=True, expect_error=True)
    review = send(11, dict(op="conflicts", attempt=identity(5)), offline=True)[0][0]
    assert single == review and single["working"][0]["name"] == "Ben"
    send(11, dict(op="resolve", choice="incoming", attempt=identity(5)),
         offline=True, expect_error=True)
    assert send(11, dict(op="undo"), offline=True) == [True]
    assert review["incoming"]["nodes"][0]["name"] == name
    rejected, = send(11, dict(op="review-merge", attempt=identity(5)), offline=True)
    assert not rejected["ready"] and rejected["node"] == identity(5) and not rejected["edits"]
    send(11, dict(op="resolve", choice="merge", attempt=identity(5)), offline=True, expect_error=True)
    send(11, dict(op="resolve", choice="local", attempt=identity(5)), freeze(6), offline=True)
    assert send(11, submit(6))[0]["revision"] == 2
    old, new = send(10, *[dict(op="fetch", scope=cells[0], at=i) for i in [1, 2]])
    assert old["nodes"][0]["name"] == name and new["nodes"][0]["name"] == "Ben"
    send(10, dict(op="read", scope={"x": 4, "z": 7}), expect_error=True)
    send(10, dict(op="sync", at=-1, pages=cells), expect_error=True)
    send(10, dict(op="edit", edits=[dict(scope=cells[0], nodes=[])]), expect_error=True)
    send(10, dict(op="edit", edits=[dict(scope=cells[0], remove=False)]), expect_error=True)
    send(10, dict(op="sync", at=2, pages=[{"x": 2**64-1, "z": 1}]), expect_error=True)
    assert send(10, dict(op="history", after=0, at=2))[0][1]["workspace"] == identity(11)
    assert send(10, dict(op="head")) == [2]
    send(10, sync(2))
    send(10, change("Spruce"), freeze(7), offline=True)
    send(11, dict(position, position=[-3, 5, 0]), freeze(8), offline=True)
    assert send(10, submit(7))[0]["revision"] == 3
    assert send(11, submit(8))[0]["status"] == "blocked"
    plan, = send(11, dict(op="review-merge", attempt=identity(8)), offline=True)
    tree = plan["edits"][0]["nodes"][0]
    assert plan["ready"] and tree["name"] == "Spruce" and tree["position"] == [-3, 5, 0]
    send(11, dict(op="resolve", choice="merge", attempt=identity(8)), offline=True)
    assert send(11, dict(op="undo"), dict(op="redo"), offline=True) == [True, True]
    assert send(11, dict(op="head")) == [3]
    send(11, freeze(9), offline=True)
    assert send(11, submit(9))[0]["revision"] == 4
    assert send(10, dict(op="fetch", scope=cells[0], at=4))[0]["nodes"] == [tree]
    print("Independent offline edits, conflict review, merge, history and SHA-256 verified.")

    # A backup sees the committed WAL, not the next writer's partial edit.
    def maintain(op, *paths, reject=False):
        result = subprocess.run([exe, "--" + op + "-ledger", *paths],
                                capture_output=True, text=True, timeout=30)
        assert result.returncode == int(reject), (op, result.stdout, result.stderr)
        if not reject:
            return json.loads(result.stdout)
        assert not result.stdout

    archive = base / "checkpoint.db"
    restored = base / "restored.db"
    send(10, dict(op="authorize"))
    send(11, dict(op="authorize"), dict(op="shelve", attempt=identity(9)),
         dict(op="share-shelf", attempt=identity(9), recipient=identity(10)))
    watch = dict(op="watch", extra=[identity(7)])
    request = dict(op="reserve", reason="recovery", attempt=identity(61), pages=cells,
                   exclusive=True, ttl=60)
    old, active = send(11, watch, request)
    assert active["granted"]
    db = sqlite3.connect(repo)
    try:
        assert db.execute("PRAGMA journal_mode=WAL").fetchone()[0] == "wal"
        db.execute("PRAGMA wal_autocheckpoint=0")
        db.execute("UPDATE commits SET description='Last published edit' WHERE revision=4")
        db.commit()
        db.execute("DELETE FROM owners")
        report = maintain("verify", repo)
        saved = maintain("backup", repo, archive)
        assert saved == dict(report, backup=True)
        assert saved["revision"] == saved["versions"] == 4 and saved["nodes"] == 1
        assert saved["receipts"] == 6 and saved["shelves"] == 1
    finally:
        db.rollback()
        db.close()

    assert maintain("verify", archive) == saved
    maintain("verify", base / "10.leveldb", reject=True)
    maintain("backup", repo, archive, reject=True)
    maintain("backup", archive, restored, reject=True)
    maintain("restore", repo, restored, reject=True)
    assert not restored.exists()
    # Protect a different WorldId even when both GUIDs are identical.
    send(12, dict(init(12), world=99), offline=True)
    maintain("restore", archive, restored, base / "12.leveldb", reject=True)
    assert not restored.exists()
    # A backup is deliberately not a writable ledger. Verify each failure
    # before allowing even one restored file to appear.
    live = repo
    repo = archive
    send(10, dict(op="head"), expect_error=True)
    assert maintain("verify", archive) == saved
    for sql in [
            "UPDATE objects SET payload='bad' WHERE digest=(SELECT digest FROM versions WHERE revision=1)",
            "DELETE FROM owners",
            "DELETE FROM dependencies",
            "UPDATE versions SET generation=55 WHERE revision=2",
            "DELETE FROM receipts WHERE workspace=(SELECT workspace FROM commits WHERE revision=3) "
            "AND attempt=(SELECT attempt FROM commits WHERE revision=3)",
            "UPDATE commits SET description='wrong' WHERE revision=2",
            "UPDATE shelves SET payload='bad'",
            "UPDATE object_sizes SET bytes=0",
            "UPDATE identity SET value=replace(value,'"+identity(1)+"','"+identity(3)+"')"]:
        broken = base / "broken.db"
        broken.write_bytes(archive.read_bytes())
        with sqlite3.connect(broken) as db:
            db.execute(sql)
            assert db.execute("SELECT changes()").fetchone()[0] > 0
        db.close()
        maintain("verify", broken, reject=True)
        maintain("restore", broken, restored, reject=True)
        assert not restored.exists()
        assert not list(base.glob(".worldpages-*.tmp*"))

    assert maintain("restore", archive, restored, base / "11.leveldb") == report
    assert maintain("verify", restored) == report
    maintain("restore", archive, restored, reject=True)
    repo = restored
    after, leases, private, tip = send(
        11, dict(watch, cursor=old["cursor"]), dict(op="leases", min=cells[0], max=cells[1]),
        dict(op="read-shelf", attempt=identity(9)), dict(op="history", after=3, at=4))
    assert after["reset"] and leases == [] and private["workspace"] == identity(11)
    assert tip[0]["description"] == "Last published edit"
    assert send(10, dict(op="shelves")) == [[]]
    with sqlite3.connect(repo) as db:
        assert db.execute("SELECT count(*) FROM clients").fetchone()[0] == 0
    db.close()
    assert send(11, submit(9))[0]["revision"] == 4
    token, = send(11, dict(request, attempt=identity(62)))
    assert token["granted"] and token["leases"][0]["fence"] > active["leases"][-1]["fence"]
    stale = dict(scope=cells[0], fence=active["leases"][0]["fence"])
    send(11, dict(op="release", fences=[stale]), expect_error=True)
    send(11, dict(op="release", fences=[
        dict(scope=x["scope"], fence=x["fence"]) for x in token["leases"]]))
    # Move the root across a page boundary. Replaying a removal and a
    # fresh placement in one revision must accept the same stable ID.
    send(11, sync(4), position, dict(freeze(10), pages=cells))
    assert send(11, submit(10))[0]["revision"] == 5
    later = maintain("verify", repo)
    assert later["versions"] == 6 and later["nodes"] == 1
    assert maintain("verify", archive) == saved and maintain("verify", live) == report
    print("Verified backup, isolated restore, WAL, corruption rejection and a subsequent page move.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as directory:
        run(sys.argv[1], directory)
