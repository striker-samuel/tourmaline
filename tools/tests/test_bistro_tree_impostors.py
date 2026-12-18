# SPDX-License-Identifier: MIT
"""Geometry and coverage tests for the optional Bistro foliage baker."""
from pathlib import Path
import sys
import tempfile
import unittest

try:
    import numpy as np
    import PIL
except ImportError:
    np = None

if np is not None:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    try:
        import bistro_tree_impostors as cards
    finally:
        sys.path.pop(0)


@unittest.skipIf(np is None, "Tree impostor baking needs NumPy and Pillow")
class TreeImpostorTests(unittest.TestCase):
    def test_mask_holes_wrap_and_duplicate_coverage(self):
        # Three coincident triangles with different, constant source UVs.
        # The transparent last one must not erase a visible sample.
        triangle = [[0, 0, 0.6], [1, 0, 0.6], [0, 1, 0.6]]
        uv = np.array([[[u, 0.5]] * 3 for u in (-0.9, 1.4, 0.8)])
        texture = np.array([[[1, 2, 3, 255], [3, 4, 5, 128], [6, 7, 8, 127]]], dtype=np.uint8)
        out = cards.project(np.array([triangle] * 3), uv, texture, 32)
        np.testing.assert_array_equal(out[2, 5, 5], [3, 4, 5, 128])
        self.assertFalse(out[:, :cards.GUTTER].any())
        self.assertFalse(out[[0, 1, 3]].any())
        self.assertFalse(out[2, 26, 26].any())

    def test_three_axes_local_bounds_and_top_view(self):
        points = np.array([[1., 1., 1.], [3., 1., 1.], [1., 8., 1.], [1., 1., 4.]])
        indices = np.array([0, 1, 2, 0, 1, 3, 0, 2, 3])
        uv = np.zeros((4, 2))
        texture = np.full((2, 2, 4), 255, dtype=np.uint8)
        xyz, normals, coords, faces, atlas = cards.bake(points, uv, indices, texture, 32)
        self.assertGreater(len(faces), 0)
        self.assertLess(len(faces), 3 * 4 * 4 * 6)  # empty corner patches trimmed
        self.assertEqual(len(faces) % 6, 0)
        for axis in range(3):
            block = np.array(xyz)[axis * 25:(axis + 1) * 25]
            np.testing.assert_allclose(block[:, axis], points[0, axis])
        self.assertTrue(np.all(np.array(xyz) >= points.min(axis=0)))
        self.assertTrue(np.all(np.array(xyz) <= points.max(axis=0)))
        self.assertTrue(np.all((np.array(coords) > 0) & (np.array(coords) < 1)))
        np.testing.assert_allclose(np.linalg.norm(normals, axis=1), 1.0)
        self.assertLess(max(faces), len(xyz))
        alpha = np.asarray(atlas)[:, :, 3]
        for axis in range(3):
            self.assertTrue(alpha[axis * 32:(axis + 1) * 32, :32].any())
        self.assertFalse(alpha[96:].any())
        with self.assertRaisesRegex(ValueError, "alpha test"):
            cards.bake(points, uv, indices, texture * 0, 32)

    def test_source_and_existing_destination_are_protected(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            model = root / "source" / "test.gltf"
            model.parent.mkdir()
            model.write_text("unchanged", encoding="utf-8")
            for dest in (model.parent / "output", root):
                with self.assertRaisesRegex(ValueError, "fresh output"):
                    cards.build(model, dest, 128)
            self.assertEqual(model.read_text(), "unchanged")
            with self.assertRaisesRegex(ValueError, "relative"):
                cards.local_file(model.parent, "../outside.bin")

    def test_accessor_stride_and_offsets(self):
        doc = {"accessors": [{"type": "VEC2", "componentType": 5126, "bufferView": 0,
                              "byteOffset": 4, "count": 2}],
               "bufferViews": [{"buffer": 0, "byteOffset": 4, "byteStride": 12}]}
        buf = np.array([0, 0, 1, 2, 0, 3, 4], dtype="<f4").tobytes()
        np.testing.assert_array_equal(cards.read_array(doc, [buf], 0), [[1, 2], [3, 4]])


if __name__ == "__main__":
    unittest.main()
