"""Asset-free checks for the Highlands meadow recipe and its ECO2 round trip."""
import json
from pathlib import Path
import struct
import sys
import tempfile
import unittest


TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
try:
    import cv2
    import numpy as np
    import island_meadow_paint as meadow
    from nvforest_scene import apply_ecotope_paint
except ModuleNotFoundError as e:
    if e.name not in {"cv2", "numpy"}:
        raise
    meadow = None
finally:
    sys.path.pop(0)


@unittest.skipIf(meadow is None, "Install OpenCV and NumPy for island tools")
class MeadowTests(unittest.TestCase):
    def test_patch_crosses_seams_and_preserves_existing_paint(self):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp)
            (p / "terrain.meta").write_bytes(b"gBlock=8\nworldSize=16\noriginX=-8\noriginZ=-8\n")
            rules = p / "ecotopes.placement"
            rules.write_bytes(b'ecotopes1\nrule "Trees" 1\nrule "Field" 0 1\n')
            # One authored 64/255 mix and three empty RLE tiles. The brush
            # covers the seam at the center of the four adjacent tiles.
            table = p / "ecotopes.bin"
            table.write_bytes(struct.pack("<4sIIB3B", b"ECO2", 2, 8, 2, 0, 1, 255)
                              + b"\x05Field\0\0\x04Wood\xff\0"
                              + struct.pack("<II8BI8B", 64, 63, *([0]*8), 1, 1, 0, 0, 0, 64, 0, 0, 0)
                              + bytes(12))
            mask = np.full((16, 16, 4), [0, 0, 127, 255], dtype="u1")
            mask[8, 7, 1] = 9  # canopy
            mask[7, 8, 3] = 0  # hole
            for j in range(2):
                for i in range(2):
                    tile = mask[8*j:8*j+8, 8*i:8*i+8]
                    self.assertTrue(cv2.imwrite(str(p / f"m_{i:02}_{j:02}.png"), tile))
            source = TOOLS / "procedurals/island_surface.procedural"
            guid = source.with_suffix(".procedural.meta").read_text().splitlines()[0].split("=")[1]
            asset = p / "effects" / (guid + ".procedural")
            asset.parent.mkdir()
            asset.write_bytes(source.read_bytes())
            self.assertEqual(len(meadow.paint(p, 0, 0, 7)), 4)
            self.assertEqual(rules.read_bytes(), b'ecotopes1\nrule "Trees" 1\nrule "Field" 0 1 2\n')
            apply_ecotope_paint(table, mask, side=8)
            self.assertEqual(mask[7, 7, 2], 159)  # retains the 64/255 mix
            self.assertEqual(mask[8, 7, 2], 127)
            self.assertEqual(mask[7, 8, 2], 127)
            self.assertEqual(mask[8, 8, 2], 0)
            self.assertEqual(mask[8, 8, 0], 26)
            self.assertEqual(mask[0, 0, 2], 127)
            self.assertTrue(((mask[..., 2] > 0) & (mask[..., 2] < 127)).any())
            nodes = json.loads(asset.read_bytes())["nodes"]
            self.assertEqual(nodes[0]["values"]["value"], 4)
            self.assertEqual(nodes[3]["values"]["cardDensity"], 6)
            self.assertEqual(nodes[3]["values"]["meadowPockets"], 1.)
            self.assertEqual(nodes[4:], json.loads(source.read_bytes())["nodes"][4:])
            with self.assertRaisesRegex(ValueError, "already painted"):
                meadow.paint(p, 0, 0, 7)
