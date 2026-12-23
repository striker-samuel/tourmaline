"""Tests for the mask-conservative, crease-preserving plant mesher."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import cv2
    import numpy as np
    from foliage_fit import CardFitter, triangle_quality, _triangulate
except ModuleNotFoundError as e:
    if e.name not in {"numpy", "cv2"}:
        raise
    CardFitter = None
finally:
    sys.path.pop(0)


@unittest.skipIf(CardFitter is None, "Install OpenCV and NumPy for island tools")
class FoliageFitTests(unittest.TestCase):
    def card(self, folded=False):
        cols = (0., .5, 1.) if folded else (0., 1.)
        return np.array([[u, 1.-v, .2*abs(.5-u), 0., 0., 1., u, v, .3*u+.7*v]
                         for v in (1., 0.) for u in cols])

    def test_support_covers_separate_stems_and_filters_without_leaving_slivers(self):
        mask = np.zeros((256, 256), "u1")
        cv2.ellipse(mask, (126, 118), (54, 91), -29, 0, 360, 255, -1)
        cv2.line(mask, (70, 10), (77, 29), 220, 1)
        mask[244, 202] = 65
        fitter = CardFitter(mask)
        for folded in (False, True):
            cols = 3 if folded else 2
            original = self.card(folded)
            points, f = fitter.fit(original, cols)
            coverage = np.zeros_like(mask)
            triangles = points[f.reshape(-1, 3), 6:8]
            for t in triangles:
                cv2.fillConvexPoly(coverage, np.rint(t*256-.5).astype("i"), 1)
                if folded:
                    self.assertFalse(t[:, 0].min() < .5 < t[:, 0].max())
            padded = cv2.dilate(mask, np.ones((9, 9), dtype="u1"))
            self.assertTrue(np.all(coverage[padded > 0]))
            self.assertLess(coverage.mean(), .76)
            area, shape = triangle_quality(points[:, :3], f)
            self.assertGreaterEqual(shape.min(), .52)
            self.assertGreater(area.min(), .017)
            self.assertTrue(np.all(points[:, 6:8] >= 0))
            self.assertTrue(np.all(points[:, 6:8] <= 1))
            np.testing.assert_allclose(points[:, 2], .2*abs(.5-points[:, 0]) if folded else .1, atol=1e-8)
            np.testing.assert_allclose(points[:, 8], points[:, 6:8] @ [.3, .7])
            np.testing.assert_allclose(np.linalg.norm(points[:, 3:6], axis=1), 1.)
            points2, back = fitter.fit(original, cols, flip=True)
            np.testing.assert_array_equal(points, points2)
            np.testing.assert_array_equal(f.reshape(-1, 3), back.reshape(-1, 3)[:, ::-1])
        self.assertEqual(len(fitter.patterns), 2)
        self.assertEqual(len(fitter.supports), 1)

    def test_opaque_neighbor_stays_in_its_atlas_tile(self):
        alpha = np.full((160, 320), 255, "u1")
        alpha[:, :160] = 0
        alpha[23:130, 48:112] = 255
        fitter = CardFitter(alpha)
        v = self.card()
        v[:, 6] = .006+.488*v[:, 6]
        left, _ = fitter.fit(v, 2)
        self.assertLess(left[:, 6].max(), .39)
        self.assertGreater(left[:, 6].min(), .11)
        v[:, 6] += .5
        right, f = fitter.fit(v, 2)
        self.assertEqual(len(f), 6)
        np.testing.assert_allclose(right[:, 6].min(), .506)
        np.testing.assert_allclose(right[:, 6].max(), .994)
        self.assertEqual(len(fitter.patterns), 2)

    def test_avoid_sliver_from_naive_fan(self):
        # The 0,1,2 ear has almost no area. The other diagonal spans
        # two broad triangles with the exact same polygon boundary.
        polygon = [(0., 0.), (.51, -.001), (1., 0.), (.53, .88)]
        quality, faces = _triangulate(polygon, 1., 1.)
        self.assertGreater(quality, .65)
        self.assertEqual(len(faces), 2)
        self.assertTrue(all(1 in f and 3 in f for f in faces))

    def test_reduced_card_can_cut_fill_without_tessellating(self):
        mask = np.zeros((128,128), "u1")
        mask[18:108, 27:95] = 255
        fitter = CardFitter(mask)
        v = self.card()
        new, f = fitter.fit(v, 2, triangle_cost=.18)
        self.assertEqual(len(f), 6)
        self.assertLess(triangle_quality(new[:, :3], f)[0].sum(), .63)

    def test_reject_unsupported_atlas_data(self):
        with self.assertRaises(ValueError):
            CardFitter(None)
        with self.assertRaises(ValueError):
            CardFitter(np.zeros((32, 32, 3), "u1"))
        with self.assertRaisesRegex(ValueError, "Empty foliage"):
            CardFitter(np.zeros((32, 32), "u1")).fit(self.card(), 2)
        v = self.card()
        v[0, 6] = .2
        with self.assertRaisesRegex(ValueError, "rectangular"):
            CardFitter(np.full((32, 32), 255, "u1")).fit(v, 2)
        v = self.card(folded=True)
        v[1::3, 6] = 0.
        with self.assertRaisesRegex(ValueError, "rectangular"):
            CardFitter(np.full((32, 32), 255, "u1")).fit(v, 3)


if __name__ == "__main__":
    unittest.main()
