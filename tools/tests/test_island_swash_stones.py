# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Asset-free contact, coverage and batching checks for the wet beach."""
from pathlib import Path
import sys
import unittest
from unittest.mock import Mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import island_swash_stones as sw
except ModuleNotFoundError as e:
    if e.name not in {"numpy", "cv2", "scipy"}:
        raise
    sw = None
finally:
    sys.path.pop(0)


@unittest.skipIf(sw is None, "Install NumPy, OpenCV and SciPy for the optional island tools")
class SwashStoneTests(unittest.TestCase):
    def setUp(self):
        x = (np.arange(256)+.5)*(40000./256)-20000.
        self.height = np.broadcast_to(29.+.17*x, (256, 256)).copy()
        self.sand = np.full((256, 256), 255, dtype="u1")
        self.density = np.zeros_like(self.sand)
        self.route = dict(origin=[1000., 0., 0.], spacing=200, lateral=[1000., 1000.], length=200)
        z = np.arange(-90., 90., 10.)
        self.coast = np.column_stack((z*0., z))

    def sites(self, levels=None, roads=None):
        return list(sw._sites(self.coast, self.height, self.sand, self.density, self.route,
                              .12, 29., levels, roads))

    def test_patch_contacts_are_sparse_and_repeatable(self):
        rows = self.sites()
        self.coast = np.vstack((self.coast[::-1], self.coast[:3]))
        self.assertEqual(self.sites(), rows)
        self.assertEqual(len(set(row[1] for row in rows)), len(rows))
        self.assertEqual(set(row[0] for row in rows), set(range(4)))
        self.assertTrue(50 < len(rows) < 400)
        for choice, _, center, length, quat in rows:
            local = np.asarray(sw.GROUPS[choice])
            offsets = np.column_stack((local[:, 0], np.zeros(len(local)), local[:, 1]))
            q = center + sw.Rotation.from_quat(quat).apply(offsets*length)
            width = local[:, 2]*length
            self.assertTrue(np.all((width >= .05) & (width <= .18)))
            ground, slope = sw._bed(self.height, q[:, ::2], .12, 29.)
            self.assertTrue(np.all(np.abs(q[:, 1]-ground) < .16*width))
            self.assertTrue(np.all(np.linalg.norm(slope, axis=1) < .32))
            low = sw.near_ground(self.height, q[:, ::2], .12, 29.)
            self.assertTrue(np.all(q[:, 1]-low < .41*width))
            self.assertTrue(29.18 < center[1] < 31.5)

    def test_no_dry_cliffs_forest_rivers_roads_or_descent(self):
        roads = Mock()
        roads.query.side_effect = lambda p, margin: (np.zeros(len(p)),)
        self.assertFalse(self.sites(roads=roads))
        self.assertFalse(self.sites(levels=np.ones_like(self.sand)))
        self.density.fill(25)
        self.assertFalse(self.sites())
        self.density.fill(0)
        self.sand.fill(150)
        self.assertFalse(self.sites())
        self.sand.fill(255)
        self.route.update(origin=[0., 0., 200.], lateral=[0., 0.], length=400.)
        self.assertFalse(self.sites())
        self.route.update(lateral=[1000., 1000.])
        self.height[:] = 29.+5.*(self.height-29.)
        self.assertFalse(self.sites())
        self.height.fill(34.)
        self.assertFalse(self.sites())

    def test_closed_crowns_with_outward_normals_and_shared_material(self):
        class Model:
            def __init__(self):
                self.doc = {"nodes": []}
                self.materials = []

            def mesh(self, label, material, pos, normals, uv, faces, *, instanced, colors):
                self.materials.append((material, instanced))
                self.assert_mesh(pos, normals, faces, colors)
                return len(self.materials)-1

            def instance(self, mesh, name, center, *, scale):
                self.doc["nodes"].append({"mesh": mesh})

        def verify(pos, normals, faces, colors):
            np.testing.assert_allclose(np.linalg.norm(normals, axis=1), 1., atol=1e-6)
            a, b, c = pos[faces].transpose(1, 0, 2)
            outward = (np.cross(b-a, c-a)*normals[faces].mean(axis=1)).sum(axis=1)
            self.assertGreater(outward.min(), 0.)
            self.assertTrue((colors[:, :3] < .5).all())
            # Weld UV splits and require each edge exactly twice.
            ids = np.unique(pos, axis=0, return_inverse=True)[1].ravel()[faces]
            edges = np.sort(np.stack((ids, np.roll(ids, 1, axis=1)), axis=2).reshape(-1, 2))
            self.assertTrue((np.unique(edges, axis=0, return_counts=True)[1] == 2).all())

        model = Model()
        model.assert_mesh = verify
        args = model, 32, self.height, self.sand, self.density, self.route, .12, 29., [(0., 0.)]
        self.assertEqual(list(sw.swash_stones(*args)), list(range(4)))
        self.assertEqual(model.materials, [(32, True)]*4)
        self.assertTrue(all(len(node["rotation"]) == 4 for node in model.doc["nodes"]))
        self.height.fill(31.)
        self.height[127:129, 127:129] = 28.
        self.assertFalse(list(sw.swash_stones(*args)))
