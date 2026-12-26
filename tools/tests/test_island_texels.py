"""Small synthetic UV and camera tests. No source scans required."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    from island_texels import jacobian, metrics, pixel_demand
except ModuleNotFoundError as e:
    if e.name not in ("numpy", "PIL"):
        raise
    np = None
finally:
    sys.path.pop(0)


@unittest.skipIf(np is None, "Island processing dependencies unavailable")
class IslandTexels(unittest.TestCase):
    def test_scale_aspect_and_mirror(self):
        v = [[0, 0, 0], [1, 0, 0], [0, 0, 1]]
        uv = [[0, 0], [0, 1], [1, 0]]
        for order in [[0, 1, 2], [1, 2, 0], [2, 1, 0]]:
            area, low, high = jacobian(v, uv, order, [-2., 1., 4.], [2048, 512])
            np.testing.assert_allclose([area, low, high], [[4.], [256.], [512.]])

    def test_unequal_uv_shear(self):
        # Even with identical UV edge lengths, shear leaves one direction
        # under-resolved. Compare against an independent matrix SVD.
        v = [[0, 0, 0], [0, 2, 0], [0, 1, 3]]
        uv = [[0, 0], [1, 0], [.96, .28]]
        a, lo, hi = jacobian(v, uv, [0, 1, 2], 1, [1024, 1024])
        expected = 1024*np.array([[1., .96], [0., .28]]) @ np.linalg.inv([[2., 1.], [0., 3.]])
        np.testing.assert_allclose([hi[0], lo[0]], np.linalg.svd(expected, compute_uv=False))
        self.assertEqual(metrics(a, lo, hi, 120.)["stretched_percent"], 100.)

    def test_collapsed_uv_and_zero_area_faces(self):
        v = [[0, 0, 0], [1, 0, 0], [0, 0, 1]]
        area, lo, hi = jacobian(v, [[.5, .5]]*3, [0, 1, 2, 0, 0, 2], 1, [512, 512])
        self.assertEqual(len(area), 1)
        self.assertEqual(metrics(area, lo, hi, 100.)["collapsed_percent"], 100.)
        self.assertEqual(metrics(area, lo, hi, 100.)["under_percent"], 100.)

    def test_area_weights(self):
        data = metrics(np.array([1., 8., 1.]), np.array([4., 128., 6.]), np.array([5., 256., 8.]), 50.)
        self.assertEqual(data["median"], 128.)
        self.assertEqual(data["under_percent"], 20.)

    def test_projection(self):
        self.assertAlmostEqual(pixel_demand(1., 90.), 810.)
        self.assertAlmostEqual(pixel_demand(2., 90., 2160), 540.)
        with self.assertRaises(ValueError):
            pixel_demand(0.)


if __name__ == "__main__":
    unittest.main()
