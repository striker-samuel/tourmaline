"""Asset-free checks for the measured PBR sheet."""
import contextlib
import io
from pathlib import Path
import sys
import unittest
import tempfile
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import rock_sheet as rock
except ModuleNotFoundError as e:
    if e.name not in {"cv2", "numpy"}:
        raise
    rock = None
finally:
    sys.path.pop(0)


@unittest.skipIf(rock is None, "Install NumPy and OpenCV for rock sheets")
class RockSheetTests(unittest.TestCase):
    def setUp(self):
        shape = (32, 32)
        self.macro = np.full((80, 80, 3), 110, "u1")
        self.albedo = np.full(shape+(3,), [81, 132, 172], "u1")
        self.normal = np.full(shape+(3,), [240, 176, 90], "u1")
        self.ao = np.full(shape, 220, "u1")
        self.rough = np.full(shape, 123, "u1")

    def bake(self, **kw):
        opts = dict(detail_metres=1., macro_metres=2.5, size=64)
        return rock.bake_sheet(self.macro, self.albedo, self.normal, self.ao, self.rough, **{**opts, **kw})

    def test_packing_orientation_and_unit_length(self):
        rgb, n, arm = self.bake()
        self.assertTrue(np.all(arm == [0, 123, 220]))  # OpenCV BGR
        self.assertLessEqual(np.ptp(rgb), 1)
        self.assertTrue(np.all(n[:, :, 1] > 128))
        np.testing.assert_allclose(np.linalg.norm(n/127.5-1., axis=2), 1., atol=.007)
        self.normal[:, :, 1] = 255-self.normal[:, :, 1]
        np.testing.assert_array_equal(self.bake(normal_y="down")[1], n)

    def test_macro_weight_changes_only_albedo(self):
        self.macro[:34, :, 0] = 65
        self.macro[11:65, :, 1] = 97
        zero = self.bake(macro_weight=0.)
        full = self.bake(macro_weight=1.)
        self.assertEqual(int(np.ptp(zero[0][:, :, 0])), 0)
        self.assertGreater(int(np.ptp(full[0][:, :, 0])), 20)
        for actual, a, b in zip(self.bake(), zero, full):
            np.testing.assert_allclose(actual, .66*a+.34*b, atol=1.)
        for i in [1, 2]:
            np.testing.assert_array_equal(zero[i], full[i])
        for bad in (-.01, 1.01, float("nan")):
            with self.assertRaisesRegex(ValueError, "Macro weight"):
                self.bake(macro_weight=bad)

    def test_period_and_registration(self):
        self.ao[:, 11:15] = 64
        self.rough = self.ao.copy()
        for m in self.bake():
            np.testing.assert_array_equal(m[:32, :32], m[32:, 32:])
        self.macro[:, 25:45] = 52
        _, _, arm = self.bake()
        np.testing.assert_array_equal(arm[:, :, 1], arm[:, :, 2])
        self.assertGreater(np.ptp(arm[:, :, 1]), 100)
        self.assertFalse(np.array_equal(arm[:, :32], arm[:, 32:]))

    def test_nonperiodic_crop_wraps_in_both_directions(self):
        y, x = np.indices(self.macro.shape[:2])
        self.macro[:] = (30+x+y)[:, :, None]
        crop = rock._macro(self.macro, (.1, .1, .9, .9), 48, 16)
        for axis in (0, 1):
            jump = abs(np.take(crop, 0, axis)-np.take(crop, -1, axis))
            self.assertLess(jump.max(), 2./255.)
        want = self.bake(macro_uv=(.1, .1, .9, .9))
        self.macro = self.macro[8:72, 8:72]
        for x, y in zip(want, self.bake()):
            np.testing.assert_array_equal(x, y)

    def test_rejects_bad_dimensions_and_scale(self):
        for bad in (dict(size=63), dict(repeats=0), dict(detail_metres=float("nan")),
                    dict(macro_metres=2.), dict(macro_metres=2.001), dict(macro_metres=float("inf")),
                    dict(macro_uv=(.6, .3, .2, .7)), dict(macro_uv=(0., 0., .001, .5)),
                    dict(normal_y="unknown")):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                self.bake(**bad)
        self.rough = self.rough.astype("u2")
        with self.assertRaisesRegex(ValueError, "8-bit"):
            self.bake()
        self.rough = self.ao[:16]
        with self.assertRaisesRegex(ValueError, "matching"):
            self.bake()

    def test_command_reports_measured_density_and_preserves_input(self):
        argv = ["--macro", "wall", "--albedo", "base", "--normal", "n", "--ao", "ao",
                "--roughness", "r", "--detail-metres", "1", "--macro-metres", "2.5",
                "--output", "joint", "--size", "64"]
        layers = [self.macro, self.albedo, self.normal, self.ao, self.rough]
        out = io.StringIO()
        with tempfile.TemporaryDirectory() as folder:
            stem = Path(folder)/"joint"
            argv[argv.index("joint")] = str(stem)
            self.assertIsNone(rock.period_metres(stem))
            with patch.object(rock.cv2, "imread", side_effect=layers), contextlib.redirect_stdout(out):
                rock.main(argv)
            self.assertEqual(rock.period_metres(stem), 2.)
            self.assertIn("2 m per repeat, 32 texels/m", out.getvalue())
            files = sorted(Path(folder).iterdir())
            before = {p.name: p.read_bytes() for p in files}
            self.assertEqual(set(before), {"joint.png", "joint_normal.png", "joint_arm.png", "joint.rocksheet"})
            with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit):
                rock.main(argv)
            self.assertEqual(before, {p.name: p.read_bytes() for p in files})

    def test_bad_registration_fails_before_population(self):
        with tempfile.TemporaryDirectory() as folder:
            stem = Path(folder)/"stone"
            _, _, _, record = rock.sheet_paths(stem)
            for bad in ["null", "true", "-1", "0", "1e500"]:
                record.write_text('{"periodMetres": '+bad+'}', encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "periodMetres"):
                    rock.period_metres(stem)
            record.write_text('{"periodMetres": 2}', encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "Missing registered"):
                rock.period_metres(stem)


if __name__ == "__main__":
    unittest.main()
