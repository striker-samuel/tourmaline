# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""CPU-only geometric contracts. No scan library, renderer or project required."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
try:
    import numpy as np
    import skimage.measure
    from isosurface import bake, Field, write_crowns
except ModuleNotFoundError as e:
    if e.name not in {"numpy", "scipy", "skimage"}:
        raise
    bake = None
finally:
    sys.path.pop(0)


@unittest.skipIf(bake is None, "Install NumPy, SciPy and scikit-image")
class BakeTests(unittest.TestCase):
    def test_offline_crown_library(self):
        import struct
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "bakes/canopy.crowns"
            field = bake([[0., 0, 0]], pitch=.5, radius=2)
            fields = {"tree.geometry#mesh.2": field, "a": field}
            write_crowns(path, fields)
            original = path.read_bytes()
            magic, version, checksum, meshes = struct.unpack_from("<4sIII", original)
            self.assertEqual((magic, version, meshes), (b"TCRN", 1, 2))
            fnv = 2166136261
            for value in original[12:]:
                fnv = ((fnv ^ value) * 16777619) & 0xffffffff
            self.assertEqual(fnv, checksum)
            n, count = struct.unpack_from("<II", original, 16)
            self.assertEqual((n, count, original[24:25]), (1, len(field.columns()), b"a"))
            np.testing.assert_allclose(np.frombuffer(original, "<f4", count*5, 25).reshape(-1, 5),
                                       field.columns())
            write_crowns(path, dict(reversed(list(fields.items()))))
            self.assertEqual(path.read_bytes(), original)
            for bad in ({}, {"": field}, {"bad\0uri": field}, {"x"*4097: field}):
                with self.assertRaises(ValueError):
                    write_crowns(path, bad)
                self.assertEqual(path.read_bytes(), original)

    def test_sphere_closed_outward_and_repeatable(self):
        center = [-12., 5., 8.]
        field = bake([center], pitch=.25, radius=8)
        surface = field.surface()
        v, f = surface.vertices-center, surface.faces
        a, b, c = v[f].transpose(1, 0, 2)
        self.assertTrue(((np.cross(b-a, c-a)*a).sum(axis=1) > 0).all())
        edges = np.vstack([f[:, [i, (i+1) % 3]] for i in range(3)])
        unique, counts = np.unique(np.sort(edges, axis=1), axis=0, return_counts=True)
        self.assertTrue((counts == 2).all())
        self.assertEqual(len(v)-len(unique)+len(f), 2)
        np.testing.assert_allclose(np.linalg.norm(v, axis=1), 2., atol=.25)
        np.testing.assert_allclose(np.linalg.norm(surface.normals, axis=1), 1., atol=1.e-6)
        self.assertGreater((surface.normals*v).sum(axis=1).min(), 1.65)
        np.testing.assert_array_equal(field.surface().faces, f)

    def test_alpha_and_triangle_interiors(self):
        p = [[0,0,0], [8,0,0], [0,8,0]]
        uv = np.array(p)[:, :2]/8
        mask = np.array([[255, 0], [255, 0]], dtype=np.uint8)
        field = bake(p, [[2,1,0]], uv=uv, alpha=mask, pitch=.25)
        self.assertGreater(field.sample([[2,2,0]])[0], .8)
        self.assertEqual(field.sample([[6,1,0]])[0], 0)
        with self.assertRaises(ValueError):
            bake(p, [[0,1,2]], uv=uv, alpha=mask*0)

    def test_stamp_transform_gap_and_cut(self):
        source = bake([[2,0,0]], pitch=.25)
        dst = Field([-6,-3,-6], .25, np.zeros((49,25,49)))
        dst.stamp(source, [1,0,1], np.pi/2, 1.5)
        dst.stamp(source, [-1,0,2])
        donors = [[1,0,-2], [1,0,2]]
        self.assertTrue((dst.sample(donors) > .5).all())
        self.assertLess(dst.sample([[1,0,0]])[0], .01)
        self.assertFalse((dst.columns()[:, 1] == 0).any())
        dst.stamp(source, [-1,0,2], subtract=True)
        self.assertLess(dst.sample(donors)[1], .5)
        dst.surface()

    def test_invalid_or_clipped(self):
        for args in (dict(pitch=0), dict(level=1), dict(radius=-1), dict(smooth=np.nan),
                     dict(resolution=512), dict(faces=[[0,1,2]])):
            with self.assertRaises(ValueError):
                bake([[0,0,0], [1,1,1]], **args)
        with self.assertRaises(ValueError):
            Field([0,0,0], 1, np.ones((3,3,3))).surface()

    def test_bundle_and_reload(self):
        with tempfile.TemporaryDirectory() as temp:
            src = Path(temp) / "leaf.obj"
            src.write_text("v 0 0 0\nv 1 0 0\nv 0 1 0\nvt 0 0\nf -3/1 -2/1 -1/1\n")
            folder = Path(temp) / "bake"
            cmd = [sys.executable, str(TOOLS/"touriso.py")]
            subprocess.run([*cmd, src, folder], check=True, capture_output=True)
            self.assertIn("f 1/1/1 2/1/2 3/1/3", (folder/"shaded.obj").read_text())
            field = Field.load(folder/"field.npz")
            self.assertEqual(len((folder/"columns.inc").read_text().splitlines()), len(field.columns()))
            other = Path(temp) / "again"
            subprocess.run([*cmd, folder/"field.npz", other], check=True, capture_output=True)
            self.assertEqual((folder/"hull.obj").read_bytes(), (other/"hull.obj").read_bytes())

    def test_tree_tiers_keep_nonfoliage_and_metadata(self):
        sys.path.insert(0, str(TOOLS))
        try:
            import cv2
            from island_trees import Tree
            import island_pine_litter
        except ModuleNotFoundError as exc:
            if exc.name != "cv2":
                raise
            self.skipTest("Install OpenCV for island tools")
        finally:
            sys.path.pop(0)
        detailed = Tree(6, False, ([],)).grow()
        p, f, _ = detailed.crown_mesh()
        hull = bake(p, f, resolution=24).surface()
        for tier in [detailed, Tree(6, True, ([],)).grow()]:
            before = list(tier.parts)
            tier.shade_crown(hull, .6)
            changed = 0
            foliage = set(tier.foliage)
            for i, (old, new) in enumerate(zip(before, tier.parts)):
                if i not in foliage:
                    self.assertIs(old, new)
                    continue
                for j in (0, 2, 3, 4):
                    self.assertIs(old[j], new[j])
                np.testing.assert_allclose(np.linalg.norm(new[1], axis=1), 1., atol=1.e-6)
                self.assertTrue(((new[1]*old[1]).sum(axis=1) > 0).all())
                changed += not np.allclose(old[1], new[1])
            self.assertGreater(changed, 0)
