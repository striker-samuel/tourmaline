# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Dry grass belongs in the upper sand pockets, clear of stone and water."""
import json
from pathlib import Path
import struct
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import island_dune_tufts as tufts
except ModuleNotFoundError as e:
    if e.name not in {"cv2", "numpy", "scipy"}:
        raise
    tufts = None


class Shelf:
    beds = [True]

    def cells(self, pitch, padding):
        width = int(np.ceil(padding/pitch))
        return np.mgrid[-width:width+1, -64:65].reshape(2, -1).T

    def height_at(self, p):
        return np.where(p[:, 0] >= 0., 72., -np.inf)


@unittest.skipIf(tufts is None, "Island placement requires NumPy, OpenCV and SciPy")
class DuneTuftsTests(unittest.TestCase):
    def setUp(self):
        x = (np.arange(32)+.5)*(40000./32)-20000.
        self.height = np.tile(54.+.45*x, (32, 1))
        self.density = np.zeros_like(self.height, "u1")
        self.sand = np.full_like(self.height, 235, "u1")
        self.route = dict(origin=[0., 0., 0.], spacing=25., lateral=[-900., -900.], length=100.)

    def place(self, **kwargs):
        return list(tufts.dune_tufts(Shelf(), self.height, self.sand, self.density, self.route, 0., 29.,
                                     **kwargs))

    def test_patch_budget_wind_alignment_and_ground(self):
        terrain = self.height.copy()
        rows = self.place()
        self.assertTrue(rows)
        self.assertEqual(len(json.loads(json.dumps(rows))), len(rows))
        self.assertLessEqual(len(rows), 720)
        self.assertEqual(self.place(), rows)
        np.testing.assert_array_equal(self.height, terrain)
        for kind, x, y, z, yaw, size, stretch in rows:
            self.assertEqual(kind, "dunetuft")
            self.assertAlmostEqual(y, 54.+.45*x)
            self.assertGreater(y, 40.+1.4*size)
            self.assertLess(x+1.4*size, 0.)
            self.assertGreater(.94*np.cos(yaw)+.34*np.sin(yaw), .77)
            self.assertTrue(.70 <= size <= 1.42)
            self.assertTrue(1.05 <= stretch <= 1.36)

    def test_no_tree_cover_wet_sand_or_lower_beach(self):
        self.density.fill(128)
        self.assertFalse(self.place())
        self.density.fill(0)
        self.sand.fill(82)
        self.assertFalse(self.place())
        self.sand.fill(255)
        self.assertFalse(self.place(levels=np.full_like(self.height, 7900, dtype="<u2")))
        self.height -= 18.
        self.assertFalse(self.place())

    def test_obstacles_apply_to_final_tuft_footprints(self):
        rows = self.place()
        _, rx, ry, rz, *_ = rows[0]
        rock = ("beachblock", rx, ry, rz, 0., 4., 1.)
        clear = self.place(occupied=iter([rock]))
        self.assertTrue(clear)
        for _, x, _, z, _, size, _ in clear:
            self.assertGreater(np.hypot(x-rx, z-rz), 1.4*size+.68*4.)

    def test_roads_streams_and_descent(self):
        class Road:
            def query(self, q, margin):
                return (np.abs(q[:, 1]-150.)-2.,)

        self.route.update(lateral=[0., 0.], length=50.)
        ribbon = b"TRV1"+struct.pack("<Iff8f", 2, 0., 0.,
                                     -9., 56., -230., 6., -9., 56., 230., 6.)
        rows = self.place(roads=Road(), ribbons=ribbon)
        self.assertTrue(rows)
        for _, x, _, z, _, size, _ in rows:
            self.assertGreater(abs(x+9.), 3.)
            self.assertGreater(abs(z-150.), 6.+1.4*size)
            self.assertGreater(tufts.route_clearance(x, z, self.route), 135.+1.4*size)
