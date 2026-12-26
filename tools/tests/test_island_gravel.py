"""Synthetic two-LOD contact checks for the gravel cooker."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    from island_gravel import deposit
    from island_rock import welded_boundary
    from island_spall import _quality
except ModuleNotFoundError as e:
    if e.name not in ("numpy", "scipy"):
        raise
    np = None
finally:
    sys.path.pop(0)


@unittest.skipIf(np is None, "Install NumPy and SciPy for the optional island tools")
class GravelTests(unittest.TestCase):
    def test_batch_is_closed_and_straddles_both_beds(self):
        origin = np.array([3980., 18., -11001.])
        stones = [(origin[0]+i*.5, origin[2], .195 if i%2 else .082, i) for i in range(24)]
        yaw = .78

        def ground(xz):
            h = origin[1]+(xz-origin[::2]) @ np.array([.17, -.08])
            return h+.014, h

        mesh, kept = deposit(origin, yaw, stones, ground, period_metres=2.)
        p, n, uv, tri, t = mesh
        v, f, rim, counts = welded_boundary(p.astype('f'), tri)
        self.assertGreater(len(kept), 15)
        self.assertEqual(len(rim), 0)
        self.assertTrue((counts == 2).all())
        self.assertGreater(_quality(v[f]).min(), .269)
        self.assertTrue(np.allclose(np.linalg.norm(n, axis=1), 1.))
        self.assertTrue(((0. <= t) & (t <= 1.)).all())
        self.assertTrue(np.isfinite(uv).all())
        self.assertTrue((np.abs(np.linalg.det(uv[tri[:, 1:]]-uv[tri[:, :1]])) > 1.e-9).all())
        c, s = np.cos(yaw), np.sin(yaw)
        xz = v[:, ::2] @ np.array([[c, -s], [s, c]]) + origin[::2]
        for x, z, width, seed in kept:
            site = np.linalg.norm(xz-[x, z], axis=1) < .24
            for surface in ground(xz[site]):
                offset = origin[1]+v[site, 1]-surface
                self.assertLess(offset.min(), -.005)
                self.assertGreater(offset.max(), .005)

    def test_missing_and_unstable_sites_emit_nothing(self):
        def step(p):
            return np.zeros(len(p)), np.ones(len(p))
        for stones in ([], [(1., 0., .2, 6)]):
            self.assertEqual(deposit((0., 0., 0.), 0., stones, step, period_metres=1.), (None, []))

    def test_invalid_metric_inputs_are_rejected(self):
        def unmeasured(p):
            return np.zeros(len(p)), np.full(len(p), np.nan)
        for width, period in ((.1, 0.), (.1, 1.), (-.1, 1.)):
            with self.assertRaises(ValueError):
                deposit((0., 0., 0.), 0., [(1., 0., width, 6)], unmeasured, period_metres=period)
