import json
from pathlib import Path
import sys
import tempfile
import unittest

from importlib.util import find_spec

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from woodland_trace import WoodlandTrace


class TraceTest(unittest.TestCase):
    @unittest.skipUnless(find_spec("numpy") and find_spec("cv2"),
                         "Woodland image tracing needs NumPy and OpenCV")
    def test_signed_changes_and_copy(self):
        import cv2
        import numpy as np
        with tempfile.TemporaryDirectory() as root:
            out = Path(root) / "trace"
            trace = WoodlandTrace(out, (0, 39), Path(root) / "build")
            original = np.array([[0, 100], [255, 40]], dtype="u1")
            data = original.copy()
            trace.record("initial", data)
            data[:] = [[30, 50], [0, 40]]
            trace.record("roads", data)
            trace.finish(None, False)
            report = json.loads((out / "manifest.json").read_text())
            self.assertEqual(report["bounds_xz"], [-20000, 19000, -19000, 20000])
            stage = report["stages"][1]
            self.assertEqual([stage[k] for k in ("increased", "decreased", "newly_zero",
                                                "newly_nonzero", "change")], [1, 2, 1, 1, -275])
            self.assertFalse(report["stages"][2]["enabled"])
            np.testing.assert_array_equal(cv2.imread(str(out / "initial.png"), -1), original)

    def test_bounds_and_destination(self):
        with tempfile.TemporaryDirectory() as root:
            out = Path(root) / "build"
            for tile in [(-1, 2), (0, 40)]:
                with self.assertRaises(ValueError):
                    WoodlandTrace(Path(root) / "trace", tile, out)
            with self.assertRaises(ValueError):
                WoodlandTrace(out / "trace", (1, 2), out)
