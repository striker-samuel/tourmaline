# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Asset-free checks for litter on the near conifer meshes."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import island_trees
    from island_pine_litter import add_litter
except ModuleNotFoundError as e:
    if e.name not in {"numpy", "cv2", "scipy"}:
        raise
    island_trees = None


@unittest.skipIf(island_trees is None, "Island mesh tools require NumPy and OpenCV")
class PineLitterTests(unittest.TestCase):
    def grow(self, species, reduced=False):
        tree = island_trees.Tree(species, reduced, None)
        phase = tree.rng.uniform(0., 6.28)
        before = tree.rng.bit_generator.state
        add_litter(tree, phase)
        self.assertEqual(before, tree.rng.bit_generator.state)
        return tree

    def test_only_near_conifers_and_repeatable(self):
        for i, form in enumerate(island_trees.FORMS):
            self.assertFalse(self.grow(i, True).parts)
            parts = self.grow(i).parts
            self.assertEqual(bool(parts), form[0] in ("fir", "pine"))
            other = self.grow(i).parts
            self.assertEqual(len(parts), len(other))
            for left, right in zip(parts, other):
                for a, b in zip(left, right):
                    np.testing.assert_array_equal(a, b)

    def test_contacts_tag_atlas_and_scale(self):
        for i in [3, 4, 5, 6]:
            tree = self.grow(i)
            triangles = 0
            anchors = []
            for p, n, uv, rgba, idx in tree.parts:
                triangles += len(idx)//3
                # All faces of one rigid piece must see the same point,
                # even after quantizing the vertex stream to UNORM8.
                data = np.rint(rgba*255.)
                np.testing.assert_allclose(data, rgba*255.)
                np.testing.assert_array_equal(data, np.broadcast_to(data[0], data.shape))
                np.testing.assert_array_equal(data[0, 2:], [29., 128.])
                xz = data[0, :2]*8./255.-4.
                anchors.append(tuple(xz))
                self.assertLess(np.linalg.norm(p[:, ::2]-xz, axis=1).max(), .34)
                self.assertGreater(np.linalg.norm(p[:, ::2], axis=1).min(), 1.6*tree.radius+.46)
                self.assertLess(np.abs(p[:, 1]).max(), .06)
                self.assertTrue(((uv > 0) & (uv < [.125, .5])).all())
            # A twig and its two forks stay joined as the ground grade changes.
            self.assertEqual(anchors[0], anchors[1])
            self.assertEqual(anchors[1], anchors[2])
            self.assertGreater(len(set(anchors)), 4)
            self.assertLessEqual(triangles, 128 if tree.radius < .2 else 650)

    def test_closed_outward_faces(self):
        for i in [3, 4, 5, 6]:
            for p, n, uv, rgba, idx in self.grow(i).parts:
                tri = idx.reshape(-1, 3)
                a, b, c = p[tri].transpose(1, 0, 2)
                face = np.cross(b-a, c-a)
                self.assertGreater((face*a).sum(), 0.)
                self.assertTrue(((face*n[tri].mean(axis=1)).sum(axis=1) > 0.).all())
                np.testing.assert_allclose(np.linalg.norm(n, axis=1), 1.)
                # Flat scale faces duplicate vertices. Weld those seams
                # before requiring every edge to have a reverse mate.
                _, ids = np.unique(p, return_inverse=True, axis=0)
                welded = ids.ravel()[tri]
                edges = np.stack((welded.ravel(), np.roll(welded, -1, axis=1).ravel()), axis=1)
                self.assertCountEqual(map(tuple, edges), map(tuple, edges[:, ::-1]))


if __name__ == "__main__":
    unittest.main()
