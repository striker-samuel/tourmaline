"""Cross-language map authoring fixtures used by PakHostTests."""
import math
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    from map_nodes import append_descent, read_valley
finally:
    sys.path.pop(0)


def sample(base):
    graph = base / "Follow.statemachine"
    graph.write_text("statemachine 1\nentry Follow\nstate Follow\n", encoding="utf-8")
    return dict(origin=[0, 600, 0], length=512, side=64, spacing=200, lateral=[0]*6,
                camera=dict(graph=graph.name, shots=dict(Follow=dict(offset=[0, 4, 10])),
                            panoramic=dict(Follow=dict(offset=[0, 12, 30]))),
                balls=[dict(lane=lane, advance=0, radius=r, bounce=.2, sink=.1,
                            finish="Chrome" if lane == 6 else "Matte")
                       for lane, r in [(0, 3), (6, .7), (-6, .5)]])


class MapNodesTests(unittest.TestCase):
    def test_native_fixture(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            lines = []
            append_descent(lines, sample(base), base)
        fixture = Path(__file__).resolve().parents[2] / "tests/fixtures/descent.tour"
        self.assertEqual(lines, fixture.read_text(encoding="utf-8").splitlines())

    def test_reference_offset_and_samples(self):
        with tempfile.TemporaryDirectory() as folder:
            base = Path(folder)
            lines = ['createTransform -p 0 -name "Prior" -t 0 0 0 0 0 0 -s 1 1 1;']
            data = sample(base)
            data["lateral"] = list(range(33))
            append_descent(lines, data, base)
            self.assertTrue(lines[2].startswith("setSchema -ref 1 -at 46101 "))
            self.assertTrue(lines[6].startswith("setSchema -ref 3 -at 46102 -t 32 32 0 "))
            data["origin"][0] = math.inf
            with self.assertRaises(ValueError):
                append_descent([], data, base)

    def test_editor_save_after_first_zone_deleted(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "edited.tour"
            path.write_text('//Name: edited.tour\n//Last modified: today\n'
                            'fileInfo -k "version" -v "1";\nuuid -n 0 -v abc;\n'
                            'createTransform -root -name "Second" -t 12 3 4 0 39 0 -s 8 9 10;\n'
                            'setEnvVolume -ref 0 -t 20 9 0.2;\nsetSchema -ref 0 -at 46106 -t 2;\n'
                            'createNode -at exportSettings -p 0 -name "Export";\n'
                            'setExportAttr -ref 0 -at lods -v on;\n', encoding="utf-8")
            zone, = read_valley(path)["zones"]
            self.assertEqual((zone["center"], zone["yaw"], zone["halfExtent"], zone["ecotope"]),
                             ([12, 3, 4], 39, [8, 9, 10], "heath"))

    def test_invalid_ref(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "broken.tour"
            path.write_text("setEnvVolume -ref 5 -t 1 1 1;", encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "dangling"):
                read_valley(path)

    def test_valley(self):
        root = Path(__file__).resolve().parents[2] / "benchmarks"
        data = read_valley(root / "bistro_valley.tour")
        self.assertEqual(len(data["zones"]), 5)
        self.assertEqual(data["zones"][0]["density"], .00155)
        self.assertEqual(len(read_valley(root / "cinder_sound.tour")["bistros"]), 3)
