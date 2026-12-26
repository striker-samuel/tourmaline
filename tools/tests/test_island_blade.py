"""Asset-free checks for jointed rocks, their contact and their UV charts."""
from pathlib import Path
import sys
import unittest

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
try:
    import numpy as np
    from island_blade import blade, _limit_displacement
    from island_rock import welded_boundary
except ModuleNotFoundError as e:
    if e.name != "numpy":
        raise
    np = None
finally:
    sys.path.pop(0)


def ground(p):
    return 17.+.30*p[:, 0]-.21*p[:, 1]+.28*np.sin(.38*p[:, 0]+.13*p[:, 1])


@unittest.skipIf(np is None, "Install NumPy for the optional island tools")
class IslandBladeTests(unittest.TestCase):
    def test_closed_surface_contact_and_uv(self):
        for x, z, yaw, width, stretch in ((47., -81., .62, 8., 1.23),
                                          (48., 82., -1., 1.7, .31),
                                          (-38., 53., 1.9, 3.5, .9)):
            with self.subTest(width=width):
                y = ground(np.array([[x, z]]))[0]
                args = (x, y, z), yaw, width, stretch, ground
                p, n, uv, tri, tint = blade(*args, weathering=True)
                for data in (p, n, uv, tint):
                    self.assertTrue(np.all(np.isfinite(data)))
                    self.assertEqual(len(data), len(p))
                self.assertTrue(np.all((tri >= 0) & (tri < len(p))))
                self.assertTrue(np.all((tint >= 0.) & (tint <= 1.)))
                self.assertTrue(np.all(tint[:, 3] == 1.))

                # Every geometric edge is shared by exactly two opposite faces,
                # including where normals and UVs duplicate vertices.
                points, faces, rim, counts = welded_boundary(p.astype("f"), tri)
                self.assertEqual(len(rim), 0)
                self.assertTrue(np.all(counts == 2))
                self.assertEqual(len(points)-len(counts)+len(faces), 2)
                edges = faces[:, [[0, 1], [1, 2], [2, 0]]].reshape(-1, 2)
                self.assertEqual(set(map(tuple, edges)), set(map(tuple, edges[:, ::-1])))

                a, b, c = p[tri].transpose(1, 0, 2)
                area = np.cross(b-a, c-a)
                size = np.linalg.norm(area, axis=1)
                self.assertGreater(size.min(), 1.e-5)
                self.assertGreater(np.sum(a*area), 0.)  # positive signed volume
                np.testing.assert_allclose(np.linalg.norm(n, axis=1), 1., atol=1.e-6)
                dots = np.einsum("ni,nji->nj", area/size[:, None], n[tri])
                self.assertGreaterEqual(dots.min(), .79-1.e-6)
                # Same handedness and >0.5 UV units/m even on the weakest face.
                det = np.linalg.det(uv[tri][:, 1:]-uv[tri][:, 0, None])
                self.assertGreater(np.min(det/size), .25)

                rotation = np.array([[np.cos(yaw), -np.sin(yaw)],
                                     [np.sin(yaw), np.cos(yaw)]])
                h = p[:, 1]+y-ground(p[:, ::2]@rotation+[x, z])
                self.assertGreater(h.max(), .25)
                self.assertLess(h[n[:, 1] < -.96].max(), -.5)

    def test_weathering_preserves_seams_geometry_and_contact(self):
        x, z = 47., -81.
        y = ground(np.array([[x, z]]))[0]
        for width in (2., 8.):
            with self.subTest(width=width):
                args = (x, y, z), 0., width, .93, ground
                dry = blade(*args)
                wet = blade(*args, weathering=True)
                for a, b in zip(dry[:4], wet[:4]):
                    np.testing.assert_array_equal(a, b)
                for a, b in zip(wet, blade(*args, weathering=True)):
                    np.testing.assert_array_equal(a, b)
                p = wet[0]
                _, first, ids = np.unique(p, axis=0, return_index=True, return_inverse=True)
                np.testing.assert_array_equal(wet[-1], wet[-1][first][ids.ravel()])
                foot = p[:, 1]+y-ground(p[:, ::2]+[x, z]) <= .19
                np.testing.assert_array_equal(wet[-1][foot], dry[-1][foot])
                self.assertEqual(bool(np.any(dry[-1] != wet[-1])), width == 8.)

    def test_ledge_displacement_keeps_exposed_faces_upright(self):
        # A chipped upper corner of a sun-facing wall used to swing the
        # whole first triangle below the horizon and hard-split its normals.
        base = np.array([[0., 0., 0.], [1., 0., 0.], [1., 1., .21], [0., 1., .21]])
        tri = np.array([[0, 2, 1], [0, 3, 2]])
        offset = np.zeros_like(base)
        offset[2, 2] = -.58
        points = _limit_displacement(base, tri, offset)
        a, b, c = points[tri].transpose(1, 0, 2)
        normal = np.cross(b-a, c-a)
        self.assertTrue(np.all(normal[:, 1] > 0.))
        self.assertLess(points[2, 2], base[2, 2])
        # Preserve a deliberate overhang already present in the base.
        base[:, 2] *= -1.
        np.testing.assert_array_equal(_limit_displacement(base, tri, offset*0.), base)

    def test_registered_repeat_respects_projection_and_seams(self):
        for width in (.76, 8.1):
            args = ((0., 17., 0.), -.45, width, .88, ground)
            p, _, uv, t, _ = blade(*args, period_metres=2.)
            p2, _, uv2, t2, _ = blade(*args, period_metres=1.)
            np.testing.assert_array_equal(p2, p)
            np.testing.assert_array_equal(t2, t)
            np.testing.assert_allclose(np.diff(uv2[t], axis=1), 2.*np.diff(uv[t], axis=1), atol=1e-8)
            # At least half the measured density is retained even on tilted triangles.
            for axis in (0, 1):
                local = np.linalg.norm(np.diff(p[t], axis=1)[:, axis], axis=1)
                pitch = 2.*np.linalg.norm(np.diff(uv[t], axis=1)[:, axis], axis=1)
                self.assertTrue(np.all((pitch >= .5*local-1.e-7) & (pitch <= local+1.e-7)))
        for invalid in [0., -1., float("nan"), float("inf")]:
            with self.assertRaises(ValueError):
                blade(*args, period_metres=invalid)

    def test_rejects_bad_dimensions_and_samples(self):
        for width, stretch in ((0., 1.), (1., -1.), (float("nan"), 1.)):
            with self.assertRaises(ValueError):
                blade((0., 17., 0.), 0., width, stretch, ground)
        for sample in (lambda p: 0., lambda p: np.full(len(p), np.inf)):
            with self.assertRaises(ValueError):
                blade((0., 17., 0.), 0., 5., .84, sample)
