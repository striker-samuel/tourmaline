# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""End-to-end tests with the real WorldPages CLI and no cooked files."""
import json
from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import unittest

from test_world_pages_cli import identity

TOOLS = sys.argv[1:3] if __name__ == "__main__" else []
if TOOLS:
    del sys.argv[1:3]


@unittest.skipUnless(len(TOOLS) == 2, "run via CTest with project_sql and WorldPages")
class ProjectSqlTests(unittest.TestCase):
    def ops(self, *requests):
        result = subprocess.run([TOOLS[1], self.ws, self.ledger], text=True, capture_output=True,
                                input="".join(json.dumps(r) + "\n" for r in requests), timeout=15)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def query(self, *args, sql, code=0):
        result = subprocess.run([TOOLS[0], *args, "--sql", sql], capture_output=True, timeout=15)
        self.assertEqual(result.returncode, code, result.stderr)
        if code:
            self.assertEqual(result.stdout, b"")
            self.assertTrue(result.stderr)
        return [json.loads(row) for row in result.stdout.splitlines()]

    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.ws = self.root / "private.leveldb"
        self.ledger = self.root / "published.db"
        self.cell = dict(x=-1, z=0)
        node = dict(id=identity(5), asset=identity(7), name="Birch", position=[-1, 2, 0])
        self.ops(dict(op="init", project=identity(1), level=identity(2), workspace=identity(3),
                      world=2**63 + 8), dict(op="create-ledger"),
                 dict(op="sync", at=0, pages=[self.cell]),
                 dict(op="edit", edits=[dict(scope=self.cell, nodes=[node])]),
                 dict(op="commit", attempt=identity(4), pages=[self.cell], description="Plant"),
                 dict(op="submit", attempt=identity(4)),
                 dict(op="edit", edits=[dict(scope=self.cell, nodes=[dict(node, name="Oak")])]))
        self.inputs = ["--workspace", self.ws, "--ledger", self.ledger]

    def test_compare_disconnected_edits(self):
        before = [p.read_bytes() for p in (self.ws, self.ledger)]
        self.assertEqual(self.query(*self.inputs, sql="""
            SELECT source,x,name,dirty,snapshot FROM pages JOIN nodes USING(source,x,z)
            ORDER BY source"""), [
                dict(source="ledger", x=-1, name="Birch", dirty=0, snapshot=1),
                dict(source="workspace", x=-1, name="Oak", dirty=1, snapshot=1)])
        self.assertEqual(self.query("--workspace", self.ws, sql="SELECT world FROM sources"),
                         [{"world": str(2**63 + 8)}])
        self.assertEqual(before, [p.read_bytes() for p in (self.ws, self.ledger)])

    def test_bounded_scan(self):
        def scan(*region, code=0):
            return self.query(*self.inputs, "--region", *map(str, region),
                              sql="SELECT count(*) AS n FROM nodes", code=code)
        self.assertEqual(scan(-1, 0, -1, 0), [{"n": 2}])
        self.assertEqual(scan(0, 0, 2, 2), [{"n": 0}])
        scan(1, 0, -1, 0, code=64)
        scan(-1, 0, 1, code=64)

    def test_pinned_revision_and_removal(self):
        self.ops(dict(op="edit", edits=[dict(scope=self.cell, remove=True)]),
                 dict(op="commit", attempt=identity(6), pages=[self.cell], description="Clear"),
                 dict(op="submit", attempt=identity(6)))
        def pages(*args):
            return self.query("--ledger", self.ledger, *args,
                              sql="SELECT generation,node_count FROM pages")
        self.assertEqual(pages("--at", "0"), [])
        self.assertEqual(pages("--at", "1"), [dict(generation=1, node_count=1)])
        self.assertEqual(pages(), [dict(generation=2, node_count=0)])

    def test_catalog_and_cache(self):
        marker = self.root / "project.tourproj"
        marker.write_text("guid=" + identity(1))
        directory = self.root / ".tourmaline"
        directory.mkdir()
        with sqlite3.connect(directory / "assets.db") as db:
            db.execute("CREATE TABLE assets(guid,path,kind,size,mtime)")
            db.execute("CREATE TABLE content_ids(guid,id,symbol,kind,path,active)")
            db.execute("INSERT INTO assets VALUES(?, 'tree.tour','scene',99,1)", (identity(7),))
            db.execute("INSERT INTO content_ids VALUES(?,42,'Tree','scene','tree.tour',1)",
                       (identity(7),))
            db.execute("INSERT INTO content_ids VALUES(?,43,'Old','scene','old.tour',0)",
                       (identity(8),))
        db.close()
        project = ["--project", self.root]
        self.assertEqual(self.query(*project, sql="SELECT id FROM content_ids WHERE active=0"),
                         [{"id": 43}])
        self.assertFalse((directory / "cache.db").exists())
        with sqlite3.connect(directory / "cache.db") as db:
            db.execute("CREATE TABLE artifacts(uuid,klass,uri,hash,pak,offset,size,created)")
            db.execute("INSERT INTO artifacts VALUES(?,'mesh','tree','abc','x',1,27,0)",
                       (identity(7),))
        db.close()
        self.assertEqual(self.query(*project, "--workspace", self.ws, sql="""
            SELECT n.name,c.symbol,a.path,b.size FROM nodes n JOIN assets a ON n.asset=a.guid
            JOIN content_ids c USING(guid) JOIN artifacts b ON b.uuid=n.asset"""),
            [dict(name="Oak", symbol="Tree", path="tree.tour", size=27)])
        marker.write_text("guid=" + identity(10))
        self.query(*project, *self.inputs, sql="SELECT 1", code=1)

    def test_reject_private_tables_and_invalid_sources(self):
        for sql in ("SELECT * FROM access", "SELECT * FROM clients", "SELECT * FROM receipts",
                    "SELECT * FROM sqlite_schema", "UPDATE pages SET dirty=0", "SELECT 1; SELECT 2"):
            self.query(*self.inputs, sql=sql, code=1)
        self.query("--ledger", self.ws, sql="SELECT 1", code=1)
        self.query("--workspace", self.ledger, sql="SELECT 1", code=1)
        self.query(*self.inputs, "--at", "2", sql="SELECT 1", code=1)
        self.query("--workspace", self.ws, "--at", "0", sql="SELECT 1", code=64)
        missing = self.root / "missing.db"
        self.query("--ledger", missing, sql="SELECT 1", code=1)
        self.assertFalse(missing.exists())


if __name__ == "__main__":
    unittest.main()
