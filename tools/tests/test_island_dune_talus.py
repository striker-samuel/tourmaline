# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Asset-free windward dune and coast exclusion checks."""
from pathlib import Path
import struct
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import island_dune_talus as talus
except ModuleNotFoundError as e:
    if e.name not in {"cv2", "numpy", "scipy"}:
        raise
    talus = None


class Scarp:
    """A single straight rock face on the synthetic test slope."""
    beds = [True]

    def __init__(self, lift=8., side=1):
        self.lift = lift
        self.side = side

    def cells(self, pitch, padding):
        m = int(np.ceil(padding/pitch))
        return np.mgrid[-m:m+1, -72:73].reshape(2, -1).T

    def height_at(self, p):
        x = p[:, 0]
        return np.where(self.side*x >= 0., 48.+.29*x+self.lift, -np.inf)


@unittest.skipIf(talus is None, "Island placement requires NumPy, OpenCV and SciPy")
class DuneTalusTests(unittest.TestCase):
    def setUp(self):
        x = (np.arange(32)+.5)*(40000./32)-20000.
        self.height = np.tile(48.+.29*x, (32, 1))
        self.density = np.zeros_like(self.height, "u1")
        self.sand = np.full_like(self.height, 235, "u1")
        self.route = dict(origin=[0., 0., 0.], spacing=25., lateral=[-900., -900.], length=100.)

    def place(self, cliff=None, **options):
        return list(talus.dune_talus(cliff or Scarp(), self.height, self.sand, self.density,
                                     self.route, 0., 29., **options))

    def test_scale_budget_and_stable_bed_contacts(self):
        terrain = self.height.copy()
        rows = self.place()
        self.assertEqual(self.place(), rows)
        np.testing.assert_array_equal(self.height, terrain)
        self.assertLessEqual(len(rows), 600)
        widths = [r[5] for r in rows]
        self.assertLess(min(widths), 1.)
        self.assertGreater(max(widths), 4.)
        for kind, x, y, z, _, size, _ in rows:
            self.assertEqual(kind, "beachblock")
            self.assertTrue(.6 <= size <= 5.)
            self.assertLess(x, 0.)
            self.assertAlmostEqual(y, 48.+.29*x)
            self.assertGreater(y, 32.+.36*size)
        self.assertFalse(self.place(occupied=iter(rows)))

    def test_fragments_spread_downhill_and_sort_by_size(self):
        pieces = list(talus._fan(np.zeros((10, 2)), np.arange(10, dtype="u4"),
                                 np.tile([1., 0.], (10, 1)), np.full(10, 12.)))
        first, last = pieces[2], pieces[-1]
        self.assertTrue(np.all(last[0][:, 0] < first[0][:, 0]))
        self.assertLess(last[1].mean(), first[1].mean())
        self.assertLess(first[1].mean(), pieces[0][1].mean())
        self.assertGreater(np.ptp(last[0][:, 1]), 2.)

    def test_source_and_habitat(self):
        self.assertFalse(self.place(Scarp(lift=-2.)))
        self.assertFalse(self.place(Scarp(side=-1)))
        self.sand.fill(0)
        self.assertFalse(self.place())
        self.sand.fill(255)
        self.density.fill(128)
        self.assertFalse(self.place())
        self.density.fill(0)
        self.height.fill(48.)
        self.assertFalse(self.place())

    def test_final_positions_respect_course_road_and_water(self):
        class Road:
            def query(self, q, margin):
                return (np.abs(q[:, 1]-191.)-2.,)

        self.route.update(origin=[0., 0., 0.], lateral=[0., 0.], length=36.)
        rows = self.place(roads=Road())
        self.assertTrue(rows)
        for _, x, _, z, _, size, _ in rows:
            self.assertGreater(talus.route_clearance(x, z, self.route), 135.+size)
            self.assertGreater(abs(z-191.), 5.+size)
        self.assertFalse(self.place(levels=np.full_like(self.height, 8200, dtype="<u2")))
        ribbon = b"TRV1"+struct.pack("<Iff8f", 2, 0., 0.,
                                     -18., 49., -300., 18., -18., 49., 300., 18.)
        dry = self.place(ribbons=ribbon)
        self.assertTrue(dry)
        self.assertTrue(all(abs(x+18.) > 9. for _, x, *_ in dry))
