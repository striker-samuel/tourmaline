# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Asset-free checks for granite groups in the snowy conifer belt."""
from pathlib import Path
import struct
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import island_snowstones as snow
except ModuleNotFoundError as e:
    if e.name not in {"cv2", "numpy", "scipy"}:
        raise
    snow = None


@unittest.skipIf(snow is None, "Island placement requires NumPy, OpenCV and SciPy")
class SnowstonesTests(unittest.TestCase):
    def setUp(self):
        z = (np.arange(32)+.5)*(40000./32)-20000.
        self.height = np.tile((1650.+.26*z)[:, None], (1, 32))
        self.cover = np.full((32, 32), 64, "u1")
        self.route = dict(origin=[0., 0., 0.], spacing=25., lateral=[0., 0.], length=100.)

    def place(self, points=((100., -50.),), **kwargs):
        seeds = np.arange(len(points), dtype="u4"), np.asarray(points, float)
        with patch.object(snow, "_seeds", return_value=seeds):
            return list(snow.snowstones(self.height, self.cover, self.route, 1650., 0., 29., **kwargs))

    def test_new_route_shifts_shoulders_only(self):
        keys, grid = snow._seeds(dict(self.route, length=0.), 25)
        for offset in (-700., 950.):
            route = dict(self.route, lateral=[offset, offset])
            all_keys, sites = snow._seeds(route, 25)
            np.testing.assert_array_equal(all_keys[:len(keys)], keys)
            np.testing.assert_array_equal(sites[:len(grid)], grid)
            lanes = sites[len(grid):, 0]-offset
            self.assertLess(lanes.min(), -42.)
            self.assertGreater(lanes.max(), 42.)
            self.assertTrue(np.all(np.abs(lanes) > 42.))

    def test_group_budget_and_deterministic_bed_contacts(self):
        terrain = self.height.copy()
        points = [(100.+20.*i, -50.) for i in range(snow.MAX_GROUPS+12)]
        rows = self.place(points)
        self.assertEqual(self.place(points), rows)
        np.testing.assert_array_equal(self.height, terrain)
        self.assertLessEqual(len(rows), 4*snow.MAX_GROUPS)
        anchors = {x for _, x, _, _, _, size, _ in rows if size > 1.2}
        self.assertEqual(len(anchors), snow.MAX_GROUPS)
        self.assertGreater(len(rows), len(anchors))
        for kind, x, y, z, _, size, stretch in rows:
            self.assertEqual(kind, "frostchip")
            self.assertIn(round(x/20.)*20., anchors)
            self.assertAlmostEqual(y, 1650.+.26*z)
            self.assertTrue(.78 <= size <= 1.8)
            # The cooker skips stones below 39 cm before burial.
            self.assertGreater(size*stretch*.559, .39)

    def test_cutouts_apply_to_the_chips_as_well_as_the_parent(self):
        # The same seeded fragment that survives on open ground extends
        # back into the 42 m reserve when the anchor is near the course.
        rows = self.place()
        self.assertGreater(len(rows), 1)
        edge = self.place([(43.8, -50.)])
        self.assertTrue(edge)
        self.assertLess(len(edge), len(rows))
        for _, x, _, _, _, size, _ in edge:
            self.assertGreater(x, 42.+size)
        self.assertFalse(self.place([(41., -50.)]))

        class Road:
            def query(self, q, radius):
                return (np.abs(q[:, 0]-94.),)

        self.assertEqual(self.place(roads=Road()), [rows[0]])

    def test_narrow_river_and_flooded_terrain(self):
        # This stream passes through the anchor only. Its loss must also
        # remove all nearby fragments, even on a dry coarse water map.
        levels = np.zeros_like(self.cover, dtype="<u2")
        self.assertTrue(self.place(levels=levels))
        ribbon = b"TRV1"+struct.pack("<Iff8f", 2, 0., 0.,
                                     100., 1640., -60., .5, 100., 1640., -40., .5)
        self.assertFalse(self.place(levels=levels, ribbons=ribbon))
        levels.fill(30000)
        self.assertFalse(self.place(levels=levels))

    def test_habitat(self):
        self.assertFalse(self.place([(100., -1200.), (100., 3400.)]))
        for cover in (0, 220):
            self.cover.fill(cover)
            self.assertFalse(self.place())
        self.cover.fill(64)
        self.height.fill(1650.)
        self.assertFalse(self.place())
