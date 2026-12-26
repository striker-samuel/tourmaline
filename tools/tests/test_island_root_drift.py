# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Root banks must close below the snow and follow the ground at both tiers."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import island_trees
except ModuleNotFoundError as e:
    if e.name not in {"cv2", "numpy", "scipy"}:
        raise
    island_trees = None


@unittest.skipIf(island_trees is None, "Island mesh tools require NumPy and OpenCV")
class RootDriftTests(unittest.TestCase):
    def banks(self):
        for i, form in enumerate(island_trees.FORMS):
            if form[0] in ("fir", "pine"):
                for reduced in (False, True):
                    tree = island_trees.Tree(i, reduced, None)
                    phase = tree.rng.uniform(0., 6.28)
                    before = tree.rng.bit_generator.state
                    tree.root_drift(phase)
                    self.assertEqual(tree.rng.bit_generator.state, before)
                    yield tree, tree.parts[0]

    def test_closed_winding_bounds_and_ground_tags(self):
        for tree, (p, n, uv, color, indices) in self.banks():
            faces = indices.reshape(-1, 3)
            self.assertLessEqual(len(faces), 180 if tree.reduced else 370)
            self.assertTrue(np.all(uv == [-16., 0.]))
            self.assertTrue(np.all(color == [0., 0., .9, 0.]))
            self.assertLess(np.linalg.norm(p[:, ::2], axis=1).max(), 2.2)
            self.assertLess(p[:, 1].min(), -.13)
            self.assertLess(p[:, 1].max(), .5)
            self.assertGreater(p[:, 1].max(), .14)
            edges = np.column_stack((faces.ravel(), np.roll(faces, 1, axis=1).ravel()))
            directed = set(map(tuple, edges))
            self.assertEqual(len(directed), len(edges))
            self.assertEqual(directed, set(map(tuple, edges[:, ::-1])))
            a, b, c = p[faces].transpose(1, 0, 2)
            fn = np.cross(b-a, c-a)
            self.assertGreater(np.sum(a*fn), 0.)
            self.assertTrue(np.all(np.sum(fn*n[faces].mean(axis=1), axis=1) > 0.))

    def test_soft_asymmetric_ground_intersection(self):
        for tree, (p, n, _, _, indices) in self.banks():
            # Intersect the actual triangles with the snowpack, including
            # diagonal edges. The buried return must never form a raised lip.
            faces = indices.reshape(-1, 3)
            y = p[faces, 1]
            contact = faces[(y.min(axis=1) < 0.) & (y.max(axis=1) > 0.)]
            a, b, c = p[contact].transpose(1, 0, 2)
            self.assertGreater(island_trees.unit(np.cross(b-a, c-a))[:, 1].min(), .96)
            i, j = contact.ravel(), np.roll(contact, 1, axis=1).ravel()
            crosses = (p[i, 1] > 0.) & (p[j, 1] < 0.)
            i, j = i[crosses], j[crosses]
            t = p[i, 1:2]/(p[i, 1:2]-p[j, 1:2])
            seam = p[i]+t*(p[j]-p[i])
            radius = np.linalg.norm(seam[:, ::2], axis=1)
            self.assertGreater(radius.max(), radius.min()*1.55)
            self.assertGreater(np.linalg.norm(seam.mean(axis=0)), .09*radius.mean())
            self.assertLess(radius.min(), 2.5*tree.radius)
            self.assertGreater(radius.max(), 3.4*tree.radius)

            # Apply the same inverse-transpose as the vertex drape on a ridge.
            normal = n[i]+t*(n[j]-n[i])
            grade = np.array([.78, -.67])
            normal[:, ::2] -= normal[:, 1:2]*grade
            bed = island_trees.unit(np.array([-grade[0], 1., -grade[1]]))
            self.assertGreater(np.min(island_trees.unit(normal) @ bed), .998)
