"""Device-free regression checks for GPU Scene sphere/plane rejection."""
import math
from pathlib import Path
import unittest


IDENTITY = ((1, 0, 0), (0, 1, 0), (0, 0, 1))


def reach(basis, normal, radius=1.0):
    return radius * math.hypot(*(sum(a * b for a, b in zip(axis, normal))
                                 for axis in basis))


class PlaneReachTests(unittest.TestCase):
    def test_shader_shares_support_between_frustum_and_receivers(self):
        path = Path(__file__).resolve().parents[1] / "engine/shaders/gpu_scene_cull_view.hlsli"
        source = " ".join(path.read_text(encoding="utf-8").split())
        self.assertIn("float3(dot(bx, n), dot(by, n), dot(bz, n))", source)
        self.assertIn("return localRadius * length(axis)", source)
        frustum, receiver = source.split("view.receiverInfo.x")
        for loop in (frustum, receiver):
            self.assertIn("GpuScenePlaneReach(bx, by, bz, p.xyz, localRadius)", loop)
            self.assertIn("d < -(reach + slack)", loop)

    def test_unit_sphere_outside_plane(self):
        distance = 1.25
        self.assertLess(distance, math.sqrt(3))  # Previous bound kept this instance.
        self.assertGreater(distance, reach(IDENTITY, (1, 0, 0)) + 0.021)

    def test_reflection_and_nonuniform_scale(self):
        axes = ((0, -3, 0), (-0.5, 0, 0), (0, 0, 2))
        self.assertEqual(reach(axes, (1, 0, 0), 2), 1)
        self.assertEqual(reach(axes, (0, 1, 0), 2), 6)

    def test_shear_preserves_oblique_tangent(self):
        # x' = x + y. The unit point (1, 2, 0)/sqrt(5) maps to
        # (3, 2, 0)/sqrt(5), tangent along the diagonal normal.
        axes = ((1, 0, 0), (1, 1, 0), (0, 0, 1))
        n = 1 / math.sqrt(2)
        self.assertAlmostEqual(reach(axes, (n, n, 0)), 5 * n / math.sqrt(5))


if __name__ == "__main__":
    unittest.main()
