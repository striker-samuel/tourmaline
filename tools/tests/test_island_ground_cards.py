"""Ground scatter asset tools, using synthetic masks and no installed scans."""
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import island_ground_cards as cards
    import island_materials as mats
except ImportError as error:
    raise unittest.SkipTest(str(error)) from error


def sample():
    alpha = np.zeros((300, 240), "u1")
    for x, y, w, h in [(3, 5, 95, 98), (127, 11, 106, 52), (46, 131, 47, 151), (176, 150, 41, 79)]:
        alpha[y:y+h, x:x+w] = 255
    alpha[0, 0] = 255
    rgb = np.zeros((300, 240, 3), "u1")
    rgb[alpha == 0] = (5, 199, 224)
    rgb[alpha > 0] = (201, 88, 52)
    return rgb, alpha


class GroundCardTests(unittest.TestCase):
    def test_cells_and_coverage_mips(self):
        image = cards.pack(*sample())
        self.assertEqual(image.shape, (512, 512, 4))
        for y in [0, 256]:
            for x in [0, 256]:
                tile = image[y:y+256, x:x+256, 3]
                self.assertGreater(tile[128, 128], 0)
                self.assertFalse(tile[:8].any() or tile[-8:].any() or tile[:, :8].any() or tile[:, -8:].any())
        with tempfile.TemporaryDirectory() as work:
            path = Path(work) / "ground_cards.npz"
            np.savez(path, rgba=image)
            raw = io.BytesIO()
            mats.ground_card_mips(raw, path, min_cell=8)
            raw.seek(0)
            for level in range(10):
                edge = 512 >> level
                mip = np.frombuffer(raw.read(4*edge*edge), "u1").reshape(edge, edge, 4)
                covered = mip[:, :, 3] >= 97
                if edge >= 32:
                    np.testing.assert_array_less(np.abs(mip[covered][:, :3].astype(int) - [201, 88, 52]), 2)
                    cells = covered.reshape(2, edge//2, 2, edge//2).mean((1, 3))
                    if not level:
                        target = cells
                    np.testing.assert_allclose(cells, target, atol=.09)
            self.assertEqual(raw.read(1), b"")
            np.savez(path, rgba=image[::2])
            with self.assertRaises(ValueError):
                mats.ground_card_mips(io.BytesIO(), path, min_cell=4)

    def test_sloping_stem_is_centered_and_retains_blade(self):
        # Four copies of a leaf with a thin slanting stem on an asymmetric blade.
        # A detached dot in its bounding box must not be copied.
        y, x = np.indices((240, 240))
        stem = (y <= 81) & (np.abs(x-(82-.1*y)) <= 2)
        blade = ((x-119.5)/120)**2 + ((y-143.5)/96)**2 <= 1
        alpha = (stem | blade).astype("u1")*255
        alpha[23, 35] = 255
        rgb = np.zeros((240, 240, 3), "u1")
        rgb[alpha == 0] = (4, 179, 218)
        rgb[alpha > 0] = (200, 80, 31)
        rgb[23, 35] = (255, 0, 0)
        rgba = cards.pack(np.tile(np.pad(rgb, ((5,5),(5,5),(0,0))), (2,2,1)),
                          np.tile(np.pad(alpha, 5), (2,2)))
        for y0 in (0, 256):
            for x0 in (0, 256):
                cell = rgba[y0:y0+256, x0:x0+256]
                solid = cell[..., 3] >= 97
                rows = [np.flatnonzero(row).mean() for row in solid[10:46]]
                np.testing.assert_allclose(rows, 127.5, atol=1.0)
                self.assertEqual(cards.cv2.connectedComponents(solid.astype("u1"))[0], 2)
                self.assertAlmostEqual(solid.sum()/(stem | blade).sum(), 1., delta=.035)
                np.testing.assert_array_less(np.abs(cell[solid][:, :3].astype(int)-[200, 80, 31]), 2)
                self.assertFalse(solid[:8].any() or solid[-8:].any() or
                                 solid[:, :8].any() or solid[:, -8:].any())

        # A two-texel seam cannot lose alternate sections at mip one.
        archive, stream = io.BytesIO(), io.BytesIO()
        np.savez(archive, rgba=rgba)
        archive.seek(0)
        mats.ground_card_mips(stream, archive, min_cell=8)
        first = np.frombuffer(stream.getbuffer(), "u1", 256*256*4, offset=512*512*4)
        alpha = first.reshape(256, 256, 4)[:128, :128, 3]
        self.assertTrue((alpha[6:23, 63:65] >= 97).any(axis=1).all())

    def test_no_stem_preserves_original_card(self):
        card = np.ones((178, 240, 4), "f")
        self.assertIs(cards._align_midrib(card), card)

    def test_missing_and_mismatched_silhouettes(self):
        rgb, alpha = sample()
        with self.assertRaises(ValueError):
            cards.pack(rgb[:, 1:], alpha)
        alpha[150:, 150:] = 0
        with self.assertRaises(ValueError):
            cards.pack(rgb, alpha)

    def test_attachment_idempotent_and_preserves_authored_graph(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            (folder/"effects").mkdir()
            path = folder / "world.effects"
            path.write_text('{"procedurals":[]}', encoding="utf-8")
            mats.stage_ground_cards(folder, True)
            mats.stage_ground_cards(folder, True)
            guid, = json.loads(path.read_bytes())["procedurals"]
            asset = folder/"effects"/(guid+".procedural")
            self.assertTrue(asset.with_suffix(".procedural.meta").exists())
            mats.stage_ground_cards(folder, False)
            self.assertEqual(json.loads(path.read_bytes())["procedurals"], [])
            asset.write_text('{"custom":true}', encoding="utf-8")
            mats.stage_ground_cards(folder, True)
            mats.stage_ground_cards(folder, False)
            self.assertEqual(json.loads(path.read_bytes())["procedurals"], [guid])
            self.assertEqual(json.loads(asset.read_bytes()), {"custom": True})


if __name__ == "__main__":
    unittest.main()
