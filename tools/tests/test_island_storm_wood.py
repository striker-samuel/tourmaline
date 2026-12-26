"""Asset-free checks for the timber and angular blocks on Windward Strand."""
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import island_dunes as dunes
    import island_skirts as skirts
except ModuleNotFoundError as e:
    if e.name not in {"numpy", "cv2", "scipy"}:
        raise
    dunes = None
finally:
    sys.path.pop(0)


@unittest.skipIf(dunes is None, "Install NumPy, OpenCV and SciPy for the optional island tools")
class StormWoodTests(unittest.TestCase):
    def test_adjacent_logs_use_different_compatible_scans(self):
        timbers = [("a", "split", 1.88), ("b", "pole", 1.96), ("c", "fork", 3.07)]
        scans = [("stone", "basalt", 1.2)], timbers, []
        logs = [("wrack", 1200., 32., z, .8, width, .92)
                for z, width in [(6., 2.18), (3., 2.56), (0., 4.1)]]
        sand = np.full((32, 32), 255, dtype="u1")
        picks = dunes.beach_variants(logs, sand, 29., scans)
        self.assertEqual(picks["wrack", 1200., 0.][0][2], "fork")
        self.assertEqual({row[0][2] for row in picks.values()}, {"split", "fork", "pole"})
        # A separate cove and an unrelated rock must not change this group.
        more = [("wrack", 1200., 32., 90., 0., 3., 1.), ("beachblock", 1201., 32., 1., 0., 1., 1.)]
        other = dunes.beach_variants(reversed(logs + more), sand, 29., scans)
        for key in picks:
            self.assertEqual(other[key], picks[key])
        # A short stock list never overrides the physical size limit.
        short = dunes.beach_variants(logs, sand, 29., ([], timbers[:1], []))
        self.assertAlmostEqual(short["wrack", 1200., 0.][1], 1.76*1.88)

    def setUp(self):
        n = 512
        x = (np.arange(n)+.5)*(40000./n)-20000.
        self.height = np.broadcast_to(29.+.135*(x-3000.), (n, n))
        self.dry = np.full(self.height.shape, 255, "u1")
        self.ocean = dunes.exterior_sea(self.height, 29.)
        self.route = dict(origin=[0., 0., 0.], lateral=[0., 0., 0.], spacing=500., length=1000.)
        self.anchors = [(3000., z, 90., 1.) for z in range(-1300, 1300, 500)]

    def sweep(self, rocks=True):
        return list(dunes.storm_line(self.height, self.dry, self.dry*0, self.ocean,
                                     self.route, 0., 29., self.anchors, rocks=rocks))

    def test_timber_sizes_directions_and_group_spacing(self):
        rows = self.sweep()
        self.assertEqual(rows, self.sweep())
        logs = [s for s in rows if s[0] == "wrack"]
        self.assertTrue(any(s[0] == "beachblock" for s in rows))
        self.assertTrue(any(s[5] < 1.5 for s in logs))
        self.assertTrue(any(s[5] > 2.8 for s in logs))
        # On an east-facing grade the shore runs along Z. Check both
        # directions of departure from the contour on the main trunks.
        angles = np.array([s[4] for s in logs if s[5] > 2.])
        self.assertTrue(np.any(np.cos(angles) > .5))
        self.assertTrue(np.any(np.cos(angles) < -.5))
        positions = np.array([(s[1], s[3]) for s in rows])
        lengths = np.array([s[5] for s in rows])
        i, j = np.triu_indices(len(rows), k=1)
        separation = np.linalg.norm(positions[i]-positions[j], axis=1)
        self.assertTrue(np.all(separation >= .41*(lengths[i]+lengths[j])))

    def test_a_clear_pivot_cannot_bridge_unsuitable_ground(self):
        logs = self.sweep(rocks=False)
        self.assertEqual({r[0] for r in logs}, {"wrack"})
        row = max(logs, key=lambda s: s[5])
        _, x, _, z, yaw, length, _ = row
        tip = np.array([x, z]) + .5*length*np.array([np.cos(yaw), -np.sin(yaw)])
        sample = skirts.terrain_y

        def patch_of_peat(field, points):
            if field is self.dry:
                return np.where(np.linalg.norm(points-tip, axis=1) < .1, 0., 255.)
            return sample(field, points)

        with patch.object(skirts, "terrain_y", patch_of_peat):
            selected = self.sweep(rocks=False)
        self.assertNotIn(row, selected)
        self.assertIn(logs[-1], selected)
