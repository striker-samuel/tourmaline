"""Device-free checks for the meshlet cone test shared by all raster paths."""
import math
from pathlib import Path
import unittest


def dot(a, b):
    return sum(x * y for x, y in zip(a, b))


def cross(a, b):
    return (a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2],
            a[0] * b[1] - a[1] * b[0])


def cosine(a, b):
    return dot(a, b) / (math.hypot(*a) * math.hypot(*b))


def culled(basis, origin_relative, apex, axis, cutoff):
    x, y, z = basis
    rows = (cross(y, z), cross(z, x), cross(x, y))
    det = dot(x, rows[0])
    if det <= 1e-12:
        return False
    to_apex = tuple(v + dot(row, origin_relative) / det for v, row in zip(apex, rows))
    return math.hypot(*to_apex) >= 1e-6 and cosine(axis, to_apex) > cutoff + 1e-5


class MeshletConeTests(unittest.TestCase):
    def test_shader_paths_share_the_inverse_basis_test(self):
        root = Path(__file__).resolve().parents[1] / "engine/shaders"
        common = " ".join((root / "gfxfilter.hlsli").read_text(encoding="utf-8").split())
        self.assertIn("dot(a, originRelative), dot(b, originRelative), dot(c, originRelative)) / det", common)
        self.assertIn("apexCutoff.xyz + localOffset", common)
        self.assertIn("det <= 1e-12f", common)
        self.assertIn("GfxObjectConeCulled(c.c, c.d.xyz, model.", common)
        for name in ("gpu_scene_meshlet.task.hlsl", "gpu_scene_meshlet_candidate_scatter.cs.hlsl"):
            source = (root / name).read_text(encoding="utf-8")
            self.assertIn("GfxObjectConeCulled(c.c, c.d.xyz, inst.basisX.xyz", source)
            self.assertIn("DoubleFloatRelative(inst.worldPosition, view.origin)", source)

    def test_projected_sphere_scale_bounds_sheared_instances(self):
        import random
        rng = random.Random(112)
        for basis in [((1, 0, 0), (0, 1, 0), (0, 0, 1)),
                      ((1, 0, 0), (.75, 1, 0), (0, .35, -1)),
                      ((1, .2, 0), (0, 0, 0), (0, 0, .7))]:
            limit = max(sum(abs(dot(x, y)) for y in basis) for x in basis)
            if basis[1] == (0, 1, 0):
                self.assertEqual(limit, 1)
            for _ in range(512):
                delta = [rng.uniform(-1, 1) for _ in range(3)]
                world = tuple(dot(row, delta) for row in zip(*basis))
                self.assertLessEqual(dot(world, world), limit * dot(delta, delta) + 1e-10)
        task = Path(__file__).resolve().parents[1] / "engine/shaders/gpu_scene_meshlet.task.hlsl"
        self.assertIn("GfxSphereScale(a, b, c)", task.read_text(encoding="utf-8"))

    def test_nonuniform_scale_keeps_a_front_facing_triangle(self):
        # A 30-degree cone around +X and a triangle on its rim. The instance
        # stretches X by two and rotates it onto +Y. In world space the old
        # axis-only test rejected this meshlet despite the visible triangle.
        basis = ((0, 2, 0), (-1, 0, 0), (0, 0, 1))
        axis = (1, 0, 0)
        cutoff = 0.5
        local_ray = (0.4, math.sqrt(0.84), 0)
        world_ray = (-local_ray[1], 2 * local_ray[0], 0)
        self.assertLess(dot((math.cos(math.pi / 6), -0.5, 0), local_ray), 0)
        self.assertGreater(cosine((0, 1, 0), world_ray), cutoff)
        self.assertFalse(culled(basis, world_ray, (0, 0, 0), axis, cutoff))

    def test_shear_translation_and_mirrored_winding(self):
        basis = ((1, 0, 0), (2, 1, 0), (0, 0, 1))
        apex, axis = (0, 1, 0), (1, 0, 0)
        # Inverse shear maps (-1,-1,0) to (1,-1,0), directly behind the apex.
        self.assertTrue(culled(basis, (-1, -1, 0), apex, axis, 0.5))
        self.assertFalse(culled(basis, (-2, -1, 0), apex, axis, 0.5))  # Eye at apex.
        for z in ((0, 0, -1), (0, 0, 0)):
            self.assertFalse(culled((*basis[:2], z), (-1, -1, 0), apex, axis, 0.5))


if __name__ == "__main__":
    unittest.main()
