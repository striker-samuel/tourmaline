# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
import struct
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import texture_tileset as ts


def mock_texture():
    # 2 x 2 RGBA8 and one tail texel. DFD decoding is tested with libktx in C++.
    return (ts.KTX + struct.pack("<11I", 37, 1, 2, 2, 0, 0, 1, 2, 0, 128, 4)
            + bytes(24) + ts.LEVEL.pack(136, 16, 16) + ts.LEVEL.pack(132, 4, 4)
            + struct.pack("<I", 4) + bytes(range(20)))


class TilesetTests(unittest.TestCase):
    def test_exact_dedup_and_atomic_failure(self):
        with tempfile.TemporaryDirectory() as d:
            output = Path(d) / "test.tileset"
            a, b = [Path(d) / name for name in ("a.ktx2", "b.ktx2")]
            a.write_bytes(mock_texture())
            b.write_bytes(mock_texture())
            self.assertEqual(ts.pack([b, a], output), (2, 1))
            old = output.read_bytes()
            offset = ts.HEADER.unpack_from(old)[-1]
            n, levels, size, pos, crc = ts.ENTRY.unpack_from(old, offset)
            self.assertEqual(pos % 16, 0)
            self.assertEqual(old[pos:pos+size], mock_texture())
            self.assertEqual(ts.ENTRY.unpack_from(old, offset + ts.ENTRY.size + n + 4*levels)[3], pos)
            ts.pack([a, b], output)
            self.assertEqual(old, output.read_bytes())
            b.write_bytes(mock_texture()[:-1])
            for inputs in ([a, b], [a, a], []):
                with self.assertRaises(ValueError):
                    ts.pack(inputs, output)
                self.assertEqual(old, output.read_bytes())

    def test_bad_layout(self):
        for offset, value in [(0, 0), (12, 0), (20, 0), (28, 1), (32, 1), (36, 6),
                              (40, 4), (44, 3), (48, 80), (80, 120), (96, 7), (104, 135)]:
            data = bytearray(mock_texture())
            struct.pack_into("<I", data, offset, value)
            with self.subTest(offset=offset), self.assertRaises(ValueError):
                ts.describe(data)


if __name__ == "__main__":
    unittest.main()
