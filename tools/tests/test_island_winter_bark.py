# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Asset-free checks for the scanned root treatment."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    from island_winter_bark import finish_flare
except ModuleNotFoundError as e:
    if e.name not in {"numpy", "cv2"}:
        raise
    finish_flare = None


@unittest.skipIf(finish_flare is None, "Island materials require NumPy and OpenCV")
class WinterBarkTests(unittest.TestCase):
    def setUp(self):
        n = self.n = 128
        # Two copies of one cylindrical chart on either side of an empty gutter.
        angle = np.linspace(-np.pi, np.pi, 60)[None, :]
        y = np.linspace(3.1, -.25, n)[:, None]
        chart = np.stack(np.broadcast_arrays(np.sin(angle), y, np.cos(angle)), axis=-1)
        self.xyz = np.zeros((n, n, 3), "f")
        self.xyz[:, 2:62] = self.xyz[:, 66:126] = chart
        self.maps = [np.zeros((2*n, 4*n, 4), "u1") for _ in range(3)]
        color, normal, surface = self.maps
        normal[:] = [255, 128, 128, 255]
        surface[:] = [0, 226, 235, 0]
        color[:] = [10, 87, 79, 255]
        color[:n, :n//2, :3] = 100
        color[:n, :n//2:7, :3] = 35

    def test_sheltered_moss_and_grooves_share_the_scan_uvs(self):
        n = self.n
        finish_flare(self.maps, self.xyz)
        color, normal, surface = (m[n:, :n] for m in self.maps)
        exposed = (self.xyz[:, :, 1] < 1.) & (self.xyz[:, :, 1] > 0.)
        b, g, r = color[exposed, :3].astype(float).T
        self.assertLess((g-b).mean(), 35.)
        self.assertGreater((r-b).mean(), 12.)
        self.assertGreater((g > r).mean(), .01)
        ao = surface[exposed, 2]
        self.assertLess(ao.min(), 200)
        self.assertLess(g[ao < 200].mean(), g[ao == 235].mean())
        self.assertGreater(surface[exposed, 1].std(), 1.)
        self.assertGreater(normal[exposed, 2].std(), 5.)
        v = normal[exposed, :3].astype(float)/127.5-1.
        np.testing.assert_allclose(np.linalg.norm(v, axis=1), 1., atol=.008)
        for m in (color, normal, surface):
            np.testing.assert_array_equal(m[:, 2:62], m[:, 66:126])
        np.testing.assert_array_equal(color[:, 2], color[:, 61])

    def test_preserve_birch_crowns_channels_and_upper_join(self):
        n = self.n
        alternate = [m.copy() for m in self.maps]
        alternate[0][:n, n//2:n] = [255, 11, 67, 255]
        original = [m.copy() for m in self.maps]
        finish_flare(self.maps, self.xyz)
        finish_flare(alternate, self.xyz)
        protected = (self.xyz[:, :, 1] >= 2.85) | ~np.any(self.xyz, axis=2)
        for before, after, other in zip(original, self.maps, alternate):
            np.testing.assert_array_equal(before[:n], after[:n])
            np.testing.assert_array_equal(before[:, n:], after[:, n:])
            np.testing.assert_array_equal(before[:, :, 3], after[:, :, 3])
            np.testing.assert_array_equal(before[n:, :n][protected], after[n:, :n][protected])
            np.testing.assert_array_equal(after[n:, :n], other[n:, :n])
        np.testing.assert_array_equal(original[2][:, :, 0], self.maps[2][:, :, 0])

    def test_empty_scan_and_missing_maps(self):
        saved = [m.copy() for m in self.maps]
        finish_flare(self.maps, np.zeros_like(self.xyz))
        for before, after in zip(saved, self.maps):
            np.testing.assert_array_equal(before, after)
        with self.assertRaises(ValueError):
            finish_flare(self.maps[:2], self.xyz)


if __name__ == "__main__":
    unittest.main()
