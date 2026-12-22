"""Asset-free checks for the island's packed sand override."""
import io
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import island_sand_detail as sand
except ModuleNotFoundError as e:
    if e.name not in {"numpy", "cv2"}:
        raise
    sand = None
finally:
    sys.path.pop(0)


@unittest.skipIf(sand is None, "Install NumPy and OpenCV for island material tools")
class SandDetailTests(unittest.TestCase):
    def test_seek_mixed_size_layer_pair(self):
        # A tiny TSF6 prefix with 4K pasture and 2K snow size codes.
        def image(edge, value):
            return bytes([value])*(edge*edge*4) + (image(edge//2, 0) if edge > 1 else b"")

        with patch.multiple(sand, TILE=8, OVERVIEW=16):
            raw = b"TSF6\x02\x01\0\0" + image(16, 5) + 2*image(32, 6) + image(8, 41) + image(8, 93)
            color, relief = sand.read_sand(io.BytesIO(raw))
            self.assertEqual(color.shape, (8, 8, 4))
            self.assertTrue(np.all(color == 41) and np.all(relief == 93))
            for bad in (raw[:-1], raw[:7], b"TSF5"+raw[4:]):
                with self.assertRaises(ValueError):
                    sand.read_sand(io.BytesIO(bad))
            for bits in (3, 4, 8, 3 << 8, 1 << 10, 1 << 30):
                with self.assertRaises(ValueError):
                    sand.read_sand(io.BytesIO(b"TSF6"+bits.to_bytes(4, "little")+raw[8:]))

    def bake(self, shift=(0, 0), flat=False):
        color = np.full((64, 64, 4), (176, 152, 120, 198), dtype="u1")
        relief = np.full_like(color, (128, 127, 128, 204))
        if not flat:
            relief[:, :, 2] = np.rint(128.-54.*np.cos(np.arange(64) * (np.pi/32)))

        def scans(folder, edge, repeat):
            self.assertEqual(edge, 128)
            self.assertEqual(repeat, {"crest": 4, "lag": 3, "fines": 13}[folder.name])
            # A raised pale fragment beside dark grit, repeated across
            # the tile seam and at a wind crest on the opposite side.
            z, x = np.indices((edge, edge), dtype="f")
            x = (x - 2*shift[1] + 32) % 64 - 32
            z = (z - 2*shift[0] + 8) % 16 - 8
            v = np.exp(-.32*(x*x + z*z)) - .56*np.exp(-.5*((x-4)**2 + (z+2)**2))
            if flat or folder.name != "lag":
                v.fill(0.)
            rgb = np.repeat((80.+64.*v)[:, :, None], 3, axis=2)
            xy = np.stack((128.+20.*v, 128.-30.*v), axis=-1)
            return rgb, xy, 190.-32.*v, 220.+18.*v, 124.+9.*v

        with patch.object(sand, "turf_layer", side_effect=scans):
            return sand.sand_detail(color, np.roll(relief, shift, (0, 1)), Path("sand"))

    def test_flat_scans_do_not_regrade_the_original(self):
        color, packed = self.bake(flat=True)
        for tile, pixel in ((color, (176, 152, 120, 198)), (packed, (128, 127, 128, 204))):
            self.assertEqual(tile.shape, (128, 128, 4))
            self.assertEqual(tile.dtype, np.uint8)
            self.assertTrue(np.all(tile == pixel))

    def test_lag_flecks_preserve_mean_and_ripple_height(self):
        color, packed = self.bake()
        self.assertGreater(int(color[0, 0, 0]), int(color[0, 64, 0]) + 6)
        self.assertLess(color[0, 0, 3], 198)
        self.assertGreater(packed[0, 0, 0], 128)
        self.assertLess(packed[0, 0, 1], 127)
        self.assertGreater(packed[0, 0, 3], 204)
        self.assertEqual(tuple(packed[0, [0, 64], 2]), (74, 182))
        linear = ((color[:, :, :3]/255.+.055)/1.055)**2.4
        expected = ((np.array([176, 152, 120])/255.+.055)/1.055)**2.4
        np.testing.assert_allclose(linear.mean((0, 1)), expected, rtol=.003)
        self.assertAlmostEqual(color[:, :, 3].mean(), 198., delta=.2)

    def test_moving_a_seam_fragment_into_the_interior_is_equivalent(self):
        for tile, shifted in zip(self.bake(), self.bake((13, -9))):
            expected = np.roll(tile, (26, -18), (0, 1))
            np.testing.assert_allclose(shifted, expected, atol=1)
