"""Physical scale, relief and tile boundaries of the high-resolution meadow."""
import sys
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import cv2
    import numpy as np
    import island_materials as mats
except ImportError as error:
    raise unittest.SkipTest(str(error)) from error


class MeadowWeave(unittest.TestCase):
    def setUp(self):
        self.path = Path("study.png")
        self.data = [np.full((256, 256, 3), 2800., "f"),
                     np.full((256, 256, 2), 127.5, "f")]
        self.data.extend(np.full((256, 256), v, "f") for v in (181., 203., 115., 0.))

    def apply(self, tile):
        with patch.object(cv2, "imread", return_value=tile):
            mats.turf_filaments(self.path, *self.data)

    def test_overlap_weights_preserve_a_constant_study(self):
        # Deliberately include grids that don't split evenly into thirds.
        for side in (64, 128, 192):
            study = np.full((side, side, 3), [117., 61., 35.], "f")
            rgb, contrast = mats.turf_quilt(study)
            np.testing.assert_allclose(rgb, np.tile(study, (2, 2, 1)), atol=.00003)
            self.assertGreaterEqual(contrast.min(), .5)
            self.assertEqual(contrast.max(), 1.)
            self.assertLess(float(contrast[:, 0].mean()), .99)

    def test_staggered_crops_wrap_a_nonperiodic_study(self):
        z, x = np.indices((256, 256), dtype="f")
        study = np.dstack((z, x, z))
        rgb, _ = mats.turf_quilt(study)
        np.testing.assert_array_equal(rgb, mats.turf_quilt(study)[0])
        for axis in (0, 1):
            # A sharp wrap of the input would produce a 255-step jump.
            # The steepest smoothstep over 16 texels is 1.5 / 16.
            slope = rgb - np.roll(rgb, 1, axis)
            self.assertLess(float(np.max(abs(slope))), 26.)

    def test_strands_follow_height_and_preserve_flower_peaks(self):
        tile = np.full((128, 128, 3), 54, "u1")
        tile[:, 1::9] = (32, 132, 190)
        self.data[4][20:25, 20:25] = 220.
        originals = [v.copy() for v in self.data]
        self.apply(tile)
        for src, dst in zip(originals, self.data):
            np.testing.assert_array_equal(src[20:25, 20:25], dst[20:25, 20:25])
            self.assertTrue(np.isfinite(dst).all())
        rgb, xy, rough, cavity, height, _ = self.data
        straw = rgb[..., 0] > 17000.
        self.assertGreater(straw.mean(), .05)
        for field in (height, cavity, -rough):
            self.assertGreater(field[straw].mean(), field[~straw].mean())
        self.assertLess(float(np.max(abs(height-originals[4]))) * mats.TURF_DEPTH/255., .002)

    def test_wrapped_normals_follow_the_joined_height_once(self):
        # Isolate a raised strand on each side of the wrap. A partial bed
        # mask catches any accidental second attenuation of the gradient.
        tile = np.full((128, 128, 3), 54, "u1")
        rgb = np.full((256, 256, 3), 54., "f")
        rgb[0, :] = rgb[:, 0] = (190., 132., 32.)
        self.data[4].fill(168.)
        with patch.object(mats, "turf_quilt", return_value=(rgb, np.ones((256, 256), "f"))):
            self.apply(tile)
        xy, height = self.data[1], self.data[4]
        self.assertLess(xy[40, -1, 0], 127.5)
        self.assertGreater(xy[40, 1, 0], 127.5)
        self.assertLess(xy[-1, 40, 1], 127.5)
        self.assertGreater(xy[1, 40, 1], 127.5)
        metres = (height-168.) * (mats.TURF_DEPTH/255.)
        for k, axis in enumerate((1, 0)):
            diff = np.roll(metres, 1, axis) - np.roll(metres, -1, axis)
            expected = 127.5 + diff * (127.5*len(metres)/(2*mats.TURF_PERIOD))
            np.testing.assert_allclose(xy[..., k], expected, atol=.00004)

    def test_reject_stretched_and_low_resolution_study(self):
        for shape in ((256, 128), (64, 64)):
            with self.assertRaises(ValueError):
                self.apply(np.zeros((*shape, 3), "u1"))

    def test_grit_footprint_in_metres(self):
        y, x = np.indices((80, 80))
        patch = np.clip(1.-((x-40)**2+(y-40)**2)/1100., 0., 1.).astype("f")
        area = []
        for n in (1024, 2048):
            src = np.full((n, n, 3), 107, "u1")
            layer = src[..., 0]
            rgb, xy, top, rough, ao = mats.gravel_caps(
                [patch], src, src[..., :2], layer, layer, layer, bed="pasture")
            area.append(np.mean(top > 115))
            self.assertGreater(area[-1], .01)
        self.assertAlmostEqual(area[0], area[1], delta=.15*area[0])
