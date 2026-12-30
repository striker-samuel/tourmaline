# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Run via CTest or python tests/test_pak_sql.py /path/to/pak_sql."""
import json
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

from test_pak_browser import browser, pak_bytes

EXE = Path(sys.argv.pop(1)).resolve() if __name__ == "__main__" and len(sys.argv) > 1 else None


def edit_field(data, position, value):
    """Change one TOC field, retaining a valid directory checksum."""
    data = bytearray(data)
    start, = struct.unpack_from("<Q", data, 12)
    struct.pack_into("<I", data, start + position, value)
    struct.pack_into("<I", data, len(data) - 8, zlib.crc32(data[start:-24]))
    return bytes(data)


@unittest.skipUnless(EXE, "pass the pak_sql executable or run through CTest")
class PakSqlTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        root = Path(tmp.name)
        self.a = root / "level.pak"
        self.b = root / "other" / "level.pak"
        self.b.parent.mkdir()
        self.empty = root / "empty.pak"
        self.empty.write_bytes(pak_bytes([]))
        self.path = 'textures/雪"\n'
        self.a.write_bytes(pak_bytes([(41, self.path, b"123"), (145, "notes", b"")]))
        self.b.write_bytes(pak_bytes([(41, self.path, b"abc"), (81, "map", b"x")]))

    def run_cli(self, *args, code=0):
        result = subprocess.run([EXE, *args], capture_output=True, timeout=10)
        self.assertEqual(result.returncode, code, result.stderr)
        if code:
            self.assertTrue(result.stderr)
            self.assertEqual(result.stdout, b"")
        return [json.loads(row) for row in result.stdout.splitlines()]

    def test_examples_and_provider_identity(self):
        def query(sql):
            return self.run_cli(self.a, self.empty, self.b, "--sql", sql)

        self.assertEqual(query("SELECT package, count(*) AS n FROM pak_entries "
                               "GROUP BY package ORDER BY min(package_id)"),
                         [{"package": str(path), "n": 2} for path in (self.a, self.b)])
        self.assertEqual(query("SELECT package_id, provider, size AS stored_bytes FROM pak_entries "
                               "WHERE kind='Texture' ORDER BY size DESC, package_id, slot LIMIT 20"),
                         [{"package_id": i, "provider": "level.pak", "stored_bytes": 3} for i in (1, 3)])
        self.assertEqual(query("SELECT kind, path, count(DISTINCT package_id) AS packages "
                               "FROM pak_entries GROUP BY kind, path HAVING count(DISTINCT package_id)>1"),
                         [{"kind": "Texture", "path": self.path, "packages": 2}])
        self.assertEqual(query("WITH a AS (SELECT * FROM pak_entries WHERE package_id=1) "
                               "SELECT a.slot, b.slot AS other FROM a JOIN pak_entries b "
                               "ON a.path=b.path AND a.package_id<b.package_id; -- tail"),
                         [{"slot": 0, "other": 0}])
        self.assertEqual(query("SELECT * FROM pak_entries WHERE size<0"), [])
        self.assertEqual(self.run_cli(self.empty, "--sql", "SELECT * FROM pak_entries"), [])

    def test_wire_kinds_and_empty_rows(self):
        entries = [(k, str(k), b"") for k in browser.KINDS if k]
        self.a.write_bytes(pak_bytes(entries))
        rows = self.run_cli(self.a, "--sql", "SELECT kind,size FROM pak_entries ORDER BY slot")
        self.assertEqual(rows, [{"kind": browser.KINDS[k], "size": 0} for k, _, _ in entries])

    def test_stored_values(self):
        path = "textures/雪"
        data = struct.pack("<Q", 3) + b"\x30abc"  # LZ4 literal-only block
        wire = edit_field(pak_bytes([(41, path, data)]), 12, 1)
        self.a.write_bytes(edit_field(wire, 32, 7))
        self.assertGreater(browser.fnv1a64(path), 2**63)
        self.assertEqual(self.run_cli(self.a, "--sql", "SELECT * FROM pak_entries"), [{
            "package_id": 1, "package": str(self.a), "provider": self.a.name, "slot": 7,
            "kind": "Texture", "path": path, "path_hash": f"{browser.fnv1a64(path):016x}",
            "flags": 1, "offset": 32, "size": len(data), "crc32": zlib.crc32(data),
        }])

    def test_validation_boundary(self):
        original = self.b.read_bytes()
        for bad in (original[:-1], edit_field(original, 32, 1)):
            self.b.write_bytes(bad)
            self.run_cli(self.a, self.b, "--sql", "SELECT * FROM pak_entries", code=1)
        damaged = bytearray(original)
        damaged[32] ^= 1
        self.b.write_bytes(damaged)
        self.assertTrue(browser.parse_pak("damaged", bytes(damaged)).verify_all())
        self.assertEqual(self.run_cli(self.b, "--sql", "SELECT count(*) AS n FROM pak_entries"),
                         [{"n": 2}])
        self.assertEqual(self.b.read_bytes(), damaged)

    def test_query_boundary(self):
        before = self.a.read_bytes()
        self.run_cli(self.a, code=64)
        self.run_cli(self.a, "--sql", "SELECT 1", "--sql", "SELECT 2", code=64)
        self.run_cli(self.a, self.a, "--sql", "SELECT 1", code=1)
        for sql in ("UPDATE pak_entries SET size=1", "DELETE FROM pak_entries", "BEGIN",
                    "PRAGMA user_version", "SELECT * FROM pragma_database_list",
                    "ATTACH ':memory:' AS other", "SELECT load_extension('x')",
                    "SELECT * FROM sqlite_schema", "SELECT 1; SELECT 2", "SELECT 1; garbage",
                    "SELECT 1 AS x, 2 AS x", "EXPLAIN SELECT 1", "SELECT ?", "-- comment"):
            with self.subTest(sql=sql):
                self.run_cli(self.a, "--sql", sql, code=1)
        self.assertEqual(self.run_cli(self.a, "--sql", "SELECT ';' AS s, NULL AS n, 2.5 AS f; /* ; */"),
                         [{"s": ";", "n": None, "f": 2.5}])
        self.assertEqual(self.a.read_bytes(), before)


if __name__ == "__main__":
    unittest.main()
