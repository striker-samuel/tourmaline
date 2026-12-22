"""Synthetic terrain checks for island_spall, without scene data or a renderer."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    from island_rock import welded_boundary
    from island_spall import Neighbor, spall
except ModuleNotFoundError as e:
    if e.name not in ("numpy", "scipy"):
        raise
    np = None
finally:
    sys.path.pop(0)


def ground(p):
    return 17.+.30*p[:, 0]-.21*p[:, 1]+.28*np.sin(.38*p[:, 0]+.13*p[:, 1])


@unittest.skipIf(np is None, "Install NumPy and SciPy for the optional island tools")
class IslandSpallTests(unittest.TestCase):
    def test_closed_surface_contact_and_metric_uv(self):
        for profile, (x, z, yaw, width, stretch) in enumerate((
                (3., -15., .62, 4., .41), (8., 21., -.32, 2.8, .57),
                (-4., -12., 1.77, 3.2, .34), (18.07, -36.96, -2.82, 1.09, .556))):
            with self.subTest(profile=profile):
                y = ground(np.array([[x, z]]))[0]
                p, n, uv, tri, tint = spall((x, y, z), yaw, width, stretch, ground,
                                            profile=profile, period_metres=2.)
                v, f, rim, counts = welded_boundary(p.astype("f"), tri)
                self.assertEqual(len(rim), 0)
                self.assertTrue(np.all(counts == 2))
                self.assertEqual(len(v)-len(counts)+len(f), 2)
                a, b, c = p[tri].transpose(1, 0, 2)
                area = np.cross(b-a, c-a)
                size = np.linalg.norm(area, axis=1)
                self.assertGreater(size.min(), 1.e-6)
                self.assertGreater(np.sum(a*area), 0.)
                np.testing.assert_allclose(np.linalg.norm(n, axis=1), 1., atol=1.e-6)
                self.assertGreaterEqual(np.einsum("ni,nji->nj", area/size[:, None], n[tri]).min(),
                                        .79-1.e-6)
                # The least sampled direction must retain half the sheet density.
                chart = uv[tri][:, 1:]-uv[tri][:, :1]
                self.assertTrue(np.all(np.linalg.det(chart) > 0.))
                world = p[tri][:, 1:]-p[tri][:, :1]
                spans = np.linalg.svd(np.linalg.solve(chart, world), compute_uv=False)
                self.assertTrue(np.all((spans >= 2.-1.e-6) & (spans <= 4.+1.e-6)))
                self.assertTrue(np.all((tint >= 0.) & (tint <= 1.)))
                self.assertTrue(np.all(tint[:, 3] == 1.))
                _, first, ids = np.unique(p, axis=0, return_index=True, return_inverse=True)
                np.testing.assert_array_equal(tint, tint[first][ids.ravel()])
                rotation = np.array([[np.cos(yaw), -np.sin(yaw)],
                                     [np.sin(yaw), np.cos(yaw)]])
                h = p[:, 1]+y-ground(p[:, ::2] @ rotation+[x, z])
                self.assertGreater(h.max(), .15)
                self.assertLess(h.min(), -.5)

    def test_neighbor_affects_only_tint(self):
        args = (0., 17., 0.), .2, 3., .52, ground
        plain = spall(*args)
        shaded = spall(*args, neighbors=[Neighbor(1.6, .2, .1, 2., .62)])
        for src, dst in zip(plain[:4], shaded[:4]):
            np.testing.assert_array_equal(src, dst)
        self.assertTrue(np.any(shaded[-1] < plain[-1]))
        self.assertTrue(np.all(shaded[-1] <= plain[-1]))
        for src, dst in zip(plain, spall(*args)):
            np.testing.assert_array_equal(src, dst)

    def test_steep_side_fold_relaxes(self):
        # Relief initially crosses the normal guard on one steep end face.
        x, z = -53.49014587000604, 6.708773678161194
        y = ground(np.array([[x, z]]))[0]
        p, n, _, tri, _ = spall((x, y, z), .9442147902953351, 3.8838163317757366,
                                .7069468963895272, ground, profile=1)
        self.assertTrue(np.all(welded_boundary(p, tri)[-1] == 2))
        np.testing.assert_allclose(np.linalg.norm(n, axis=1), 1., atol=1.e-6)

    def test_bad_inputs(self):
        for options in (dict(profile=-1), dict(profile=4), dict(period_metres=0.),
                        dict(period_metres=float("inf"))):
            with self.assertRaises(ValueError):
                spall((0., 17., 0.), 0., 2., .5, ground, **options)
        for sample in (lambda p: 0., lambda p: np.full(len(p), np.inf)):
            with self.assertRaises(ValueError):
                spall((0., 17., 0.), 0., 2., .5, sample)
        with self.assertRaises(ValueError):
            spall((0., 17., 0.), 0., 0., .5, ground)
