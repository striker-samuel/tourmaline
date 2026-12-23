# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Headless end-to-end checks for the engine cutout cooker."""
import csv
import io
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

try:
    from PIL import Image
except ImportError:
    Image = None


ROOT = Path(__file__).resolve().parents[2]
TOOL = Path(os.environ.get("TOURMALINE_CUTOUT_EXE",
            ROOT / "out/build/x64-Release" / ("CutoutMips.exe" if os.name == "nt" else "CutoutMips")))


@unittest.skipUnless(TOOL.is_file() and Image, "Build CutoutMips and install Pillow")
class CutoutMipTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.src = Path(work.name) / "Masks.png"
        self.dst = self.src.with_suffix(".ktx2")
        img = Image.new("RGBA", (256, 64), (0, 0, 0, 0))
        img.paste((50, 180, 90, 255), (64, 0, 128, 64))
        for x in range(129, 192, 3):
            img.paste((25, 115, 10, 255), (x, 0, x+1, 64))
        for x in range(192, 256, 5):
            img.paste((99, 145, 24, 255), (x, 0, x+2, 64))
        img.save(self.src)

    def invoke(self, *args, ok=True):
        result = subprocess.run([TOOL, self.src, self.dst, "--grid", "4x1",
                                 "--samples", "1024", *args],
                                text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode == 0, ok, result.stderr)
        return list(csv.DictReader(io.StringIO(result.stdout)))

    def test_histogram_and_cell_boundaries(self):
        rows = self.invoke("--min-cell", "8")
        self.assertEqual(len(rows), 12)
        self.assertEqual({int(r["width"]) for r in rows}, {32, 16, 8})
        gains = []
        for r in rows:
            before, after, target = map(float, (r["before"], r["after"], r["target"]))
            if int(r["column"]) < 2:
                self.assertEqual((before, after, target), (int(r["column"]),)*3)
            else:
                gains.append(abs(before-target) - abs(after-target))
        self.assertGreater(max(gains), .2)
        self.assertGreaterEqual(min(gains), -1e-5)
        blob = self.dst.read_bytes()
        self.assertEqual(blob[:12], b"\xabKTX 20\xbb\r\n\x1a\n")
        # RGBA8_SRGB and the full 256..1 chain including uncorrected tail.
        self.assertEqual(struct.unpack_from("<8I", blob, 12), (43, 1, 256, 64, 0, 0, 1, 9))
        self.invoke("--force", "--min-cell", "8")
        self.assertEqual(blob, self.dst.read_bytes())
        self.assertFalse(self.invoke("--min-cell", "0", "--force"))
        self.assertNotEqual(blob, self.dst.read_bytes())
        self.assertEqual(len(self.invoke("--min-cell", "1", "--force")), 24)

    def test_linear_mask_uses_the_largest_fitting_mip(self):
        rows = self.invoke("--alpha-mask", "70", "--min-cell", "8")
        self.assertEqual({int(r["level"]) for r in rows}, {0, 1})
        self.assertEqual({int(r["width"]) for r in rows}, {8, 16})
        self.assertEqual(struct.unpack_from("<8I", self.dst.read_bytes(), 12),
                         (9, 1, 64, 16, 0, 0, 1, 7))
        self.invoke("--alpha-mask", "512", "--force")
        self.assertEqual(struct.unpack_from("<8I", self.dst.read_bytes(), 12),
                         (9, 1, 256, 64, 0, 0, 1, 9))
        saved = self.dst.read_bytes()
        for args in (("0",), ("2",), ("256", "--format", "bc7")):
            self.invoke("--force", "--alpha-mask", *args, ok=False)
            self.assertEqual(saved, self.dst.read_bytes())

    def test_bad_arguments_preserve_existing_output(self):
        for flag, value in (("--cutoff", "nan"), ("--cutoff", "1"), ("--grid", "3x1"),
                            ("--grid", "0x0"), ("--samples", "8193"), ("--min-cell", "-1"),
                            ("--format", "bc1")):
            with self.subTest(flag=flag, value=value):
                self.invoke(flag, value, ok=False)
                self.assertFalse(self.dst.exists())
        self.dst.write_bytes(b"artist")
        self.invoke(ok=False)
        self.assertEqual(self.dst.read_bytes(), b"artist")
        Image.new("RGB", (4, 4)).save(self.src)
        self.invoke("--force", ok=False)
        self.assertEqual(self.dst.read_bytes(), b"artist")
