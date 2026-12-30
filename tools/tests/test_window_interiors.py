# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT

import argparse
from pathlib import Path
import struct
import sys
import tempfile
import unittest
from unittest.mock import patch

try:
    import numpy as np
    from PIL import Image
except ImportError as exc:
    raise unittest.SkipTest("Window baking requires NumPy and Pillow") from exc

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import window_interiors as windows


class WindowTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.output = self.root / "atlas.png"

    def cube(self, name, value, size=4):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        pixels = np.zeros((6, size, size, 4), dtype="<f4")
        pixels[:, :, :, 0] = value
        pixels[:, :, :, 1] = np.arange(6)[:, None, None] / 5
        pixels[:, 0, 0, 2] = 1
        header = bytearray(112)
        header[:12] = b"\xabKTX 20\xbb\r\n\x1a\n"
        struct.pack_into("<9I", header, 12, 109, 4, size, size, 0, 0, 6, 1, 0)
        struct.pack_into("<3Q", header, 80, 112, pixels.nbytes, pixels.nbytes)
        path.write_bytes(header + pixels.tobytes())
        return path

    def test_face_order_orientation_pair_order_and_shared_exposure(self):
        cubes = [self.cube(str(i), x) for i, x in enumerate([1, 0, .5, .25])]
        windows.pack([cubes[:2], cubes[2:]], self.output, 1)
        with Image.open(self.output) as atlas:
            self.assertEqual(atlas.size, (24, 16))
            self.assertEqual([atlas.getpixel((0, y))[0] for y in range(0, 16, 4)],
                             [255, 0, 188, 137])
            self.assertEqual([atlas.getpixel((x, 0))[1] for x in range(0, 24, 4)],
                             [0, 124, 170, 203, 231, 255])
            self.assertEqual(atlas.getpixel((20, 12))[2], 255)
            self.assertEqual(atlas.getpixel((23, 15))[2], 0)

    def test_failed_bake_preserves_previous_atlas(self):
        day = self.cube("day", 1)
        broken = self.cube("broken", 1)
        broken.write_bytes(broken.read_bytes()[:-1])
        self.output.write_bytes(b"previous")
        for bad in [broken, self.cube("nan", np.nan), self.cube("wrong", 1, 8),
                    self.cube("odd", 1, 7)]:
            with self.assertRaises(ValueError):
                windows.pack([(day, bad)], self.output, 1)
            self.assertEqual(self.output.read_bytes(), b"previous")

    def test_capture_invocations(self):
        args = argparse.Namespace(room=[[1, 2, 3], [4, 5, 6]], size=4, baker="CubemapBaker",
                                  content_dir="content", geometry="rooms.geometry")
        with patch.object(windows.subprocess, "run") as run:
            pairs = windows.capture(args, self.root)
        self.assertEqual(len(run.call_args_list), 4)
        for i, call in enumerate(run.call_args_list):
            cmd = call.args[0]
            self.assertTrue(call.kwargs["check"])
            self.assertEqual(cmd[cmd.index("--sun-intensity") + 1], ["10000", "0"][i % 2])
            self.assertEqual(cmd[cmd.index("--position") + 1], ["1,2,3", "4,5,6"][i // 2])
            self.assertEqual(pairs[i // 2][i % 2],
                             self.root / "gi/cubemaps" / (cmd[cmd.index("--name") + 1] + ".ktx2"))
