"""Asset-free checks for the optional NVIDIA forest converter."""

import io
import sys
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    try:
        import nvforest_scene as forest
        from nvforest_scene import np
    except ModuleNotFoundError as e:
        if e.name not in {"cv2", "numpy"}:
            raise
        forest = None
    if forest:
        try:
            from nvforest_plants import raster
        except ModuleNotFoundError as e:
            if e.name != "numba":
                raise
            raster = None
finally:
    sys.path.pop(0)


@unittest.skipIf(forest is None, "Install the optional forest converter dependencies")
class ForestTests(unittest.TestCase):
    def test_surface_mip_chain_linear_color_and_alpha(self):
        image = np.zeros((2, 2, 4), dtype="u1")
        image[1] = 255
        data = io.BytesIO()
        forest.mip_chain(data, image, srgb=True)
        self.assertEqual(data.getvalue()[:16], image.tobytes())
        # Half-white in linear light encodes as 188 in sRGB. Alpha stays linear.
        self.assertEqual(data.getvalue()[16:], bytes((188, 188, 188, 128)))

    def test_pixel_centres_and_axis_order(self):
        height = np.array([[0, 1], [4, 5]], dtype="f")
        step = 5000 / 8192
        origin = -2500 + step / 2
        self.assertAlmostEqual(forest.sample(height, origin, origin + step * 0.5), 2)
        self.assertAlmostEqual(forest.sample(height, origin + step * 0.5, origin), 0.5)

    def test_instances_are_children_of_import_rotation(self):
        with TemporaryDirectory() as folder:
            path = Path(folder) / "Woodland.gltf"
            model = forest.Model(path)
            xyz = np.eye(3, dtype="f")
            key = model.mesh(
                "wood", 0, xyz, xyz, xyz[:, :2], np.arange(3), instanced=True
            )
            model.instance(key, "first", (1, 2, 3))
            model.instance(key, "second", (3, 2, 1))
            model.mesh("grove", 1, xyz, xyz, xyz[:, :2], np.arange(3))
            model.save()
            doc = forest.read(path)
            root = doc["nodes"][doc["scenes"][0]["nodes"][0]]
            self.assertEqual(root["rotation"], [0, 1, 0, 0])
            self.assertEqual(
                [doc["nodes"][i]["mesh"] for i in root["children"]], [0, 0, 1]
            )
            self.assertEqual(
                doc["buffers"][0]["byteLength"], path.with_suffix(".bin").stat().st_size
            )

    def test_oriented_twig_and_sliced_canopy(self):
        if raster is None:
            self.skipTest("Numba unavailable")
        xyz = np.array([[0, 0, 0], [1, 0, 0], [0, 0, 1]], dtype="f")
        tex = np.full((1, 1, 4), 255, dtype="u1")
        mats = np.tile(np.eye(4, dtype="f")[:3], (3, 1, 1))
        mats[:, 1, 3] = [0.1, 0.5, 0.9]
        for layers in (1, 3):
            color = np.zeros((layers, 16, 16, 4), dtype="u1")
            depth = np.full(color.shape[:-1], -np.inf, dtype="f")
            raster(
                xyz,
                xyz[:, :2].copy(),
                np.array([[0, 1, 2]], dtype="i"),
                mats,
                tex,
                0,
                np.zeros(3),
                np.ones(3),
                color,
                depth,
            )
            np.testing.assert_allclose(depth[:, 10, 4], mats[-layers:, 1, 3])
            self.assertTrue(np.all(color[:, 10, 4, 3] == 255))
            self.assertFalse(color[:, 2, 14, 3].any())
