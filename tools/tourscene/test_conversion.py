# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

"""Run with python tools/tourscene/test_conversion.py path/to/tourscene."""

from pathlib import Path
import sqlite3
import subprocess
import sys
import tempfile
import unittest

TOOL = Path(sys.argv.pop(1)).resolve()
ROOT = Path(__file__).resolve().parents[2]


class Conversion(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.directory = Path(temp.name)
        self.db = self.directory / "level.scene"
        self.out = self.directory / "copy.tour"

    def convert(self, source, target, success=True):
        result = subprocess.run([TOOL, source, target], capture_output=True)
        self.assertEqual(result.returncode, 0 if success else 1, result.stderr)

    def test_examples(self):
        for folder in ("benchmarks", "samples", "templates", "releases", "tests/fixtures"):
            for path in (ROOT / folder).rglob("*.tour"):
                with self.subTest(path=path):
                    self.convert(path, self.db)
                    self.convert(self.db, self.out)
                    self.assertEqual(path.read_bytes(), self.out.read_bytes())
                    self.db.unlink()
                    self.out.unlink()

    def test_edit_and_version(self):
        source = self.directory / "in.tour"
        source.write_bytes(b'// header\r\n\n\tfutureVerb -v "a;b"; // keep')
        self.convert(source, self.db)
        self.convert(source, self.db, False)
        db = sqlite3.connect(self.db)
        self.addCleanup(db.close)
        with db:
            self.assertEqual(db.execute("PRAGMA integrity_check").fetchone(), ("ok",))
            changed = db.execute("UPDATE records SET line = 'newVerb -n 1;' "
                                 "WHERE verb = 'futureVerb'")
            self.assertEqual(changed.rowcount, 1)
            self.assertEqual(db.execute("SELECT position FROM records WHERE verb = 'newVerb'")
                             .fetchone(), (3,))
        self.convert(self.db, self.out)
        self.assertEqual(self.out.read_bytes(), b'// header\r\n\nnewVerb -n 1;')
        self.convert(self.db, source, False)
        self.out.unlink()
        with db:
            db.execute("PRAGMA user_version=999")
        self.convert(self.db, self.out, False)
        self.assertFalse(self.out.exists())

    def test_malformed(self):
        self.db.write_bytes(b"not a database")
        self.convert(self.db, self.out, False)
        self.assertFalse(self.out.exists())
        self.out.write_bytes(b"binary\x00data")
        self.db.unlink()
        self.convert(self.out, self.db, False)
        self.assertFalse(self.db.exists())


if __name__ == "__main__":
    unittest.main()
