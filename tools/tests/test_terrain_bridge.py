# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""Round trips through the actual tiled source and DCC file formats."""
from pathlib import Path
import os
import sys
import tempfile
import unittest
from unittest.mock import patch

try:
    import numpy as np
    from PIL import Image
except ImportError:
    np = None

if np is not None:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    try:
        import terrain_bridge as bridge
    finally:
        sys.path.pop(0)


def pixels(path):
    with Image.open(path) as image:
        return np.array(image)


@unittest.skipIf(np is None, "Install NumPy and Pillow to exercise the terrain bridge")
class TerrainBridgeTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name) / "terrain"
        self.root.mkdir()
        self.folder = self.root.parent / "maps"
        self.meta = self.root / "terrain.meta"
        self.meta.write_text(
            "# two height tiles per axis, four masks\nbaseY=-40\nrange=420\n"
            "worldSize=2048\noriginX=-512\noriginZ=200\nhTileSize=1024\nhRes=1024\n"
            "gBlock=512\npacking=rg16\nresolution.world=half\n", encoding="utf-8")
        for z in range(2):
            for x in range(2):
                Image.new("RGBA", (1024, 1024), (x, z, 17, 0)).save(
                    self.root / f"h_{x:02}_{z:02}.png")
        for z in range(4):
            for x in range(4):
                Image.new("RGBA", (256, 256), (x, z, 29, 255)).save(
                    self.root / f"m_{x:02}_{z:02}.png")

    def snapshot(self):
        return {p.name: p.read_bytes() for p in self.root.iterdir()}

    def edit(self, name, rect, value):
        path = self.folder / (name + ".png")
        data = pixels(path)
        data[rect] = value
        Image.fromarray(data).save(path)

    def test_cs6_png_conversion_and_review(self):
        # Expected values from an invert/invert/save of a grayscale CS6 ramp.
        ramp = np.arange(65536, dtype=np.uint16)
        expected = np.arange(65536, dtype=np.uint16)
        expected[1:32768:2] += 1
        expected[32770::2] -= 1
        np.testing.assert_array_equal(bridge.photoshop_height(ramp), expected)
        before = self.snapshot()
        bridge.export_maps(self.root, self.folder, layers=["height", "coverage"], flip_z=True)
        path = self.folder / "height.png"
        original = pixels(path)
        cs6 = expected[original]
        Image.fromarray(cs6).save(path)
        plain = bridge.import_maps(self.root, self.folder, dry_run=True)
        self.assertEqual(plain["changed_pixels"]["height"], 2 * 1024**2)
        clean = bridge.import_maps(self.root, self.folder, dry_run=True, photoshop=True)
        self.assertEqual(clean["tiles"], [])

        # Keep a deliberate one-step edit opposite to the measured rounding,
        # and a second sample over the tile seam. Leave mask changes untouched.
        cs6[1023, 1023:1025] = [0, 32769]
        Image.fromarray(cs6).save(path)
        self.edit("coverage", (0, 0), 254)
        reviewed = bridge.import_maps(self.root, self.folder, dry_run=True, photoshop=True)
        self.assertEqual(reviewed["changed_pixels"], {"height": 2, "coverage": 1})
        dest = self.folder.parent / "patch"
        args = dict(review=reviewed["review"], patch_out=dest)
        with self.assertRaisesRegex(ValueError, "changed since review"):
            bridge.import_maps(self.root, self.folder, **args)
        bridge.import_maps(self.root, self.folder, photoshop=True, **args)
        self.assertEqual(before, self.snapshot())
        self.assertEqual(pixels(dest / "h_00_01.png")[0, -1].tolist(), [0, 0, 17, 0])
        self.assertEqual(pixels(dest / "h_00_01.png")[0, -2].tolist(), [0, 1, 17, 0])
        self.assertEqual(pixels(dest / "h_01_01.png")[0, 0].tolist(), [128, 1, 17, 0])
        bridge.import_maps(self.root, self.folder, photoshop=True)
        self.assertEqual(bridge.import_maps(self.root, self.folder, photoshop=True)["tiles"], [])

    def test_seam_flip_precision_and_repeat(self):
        before = self.snapshot()
        layers = bridge.export_maps(self.root, self.folder, flip_z=True)
        self.assertEqual(layers["coverage"]["metres_per_pixel"], 2)
        height = pixels(self.folder / "height.png")
        self.assertEqual(height[0, -1], 257)
        self.assertEqual(height[-1, 0], 0)
        self.assertFalse(bridge.import_maps(self.root, self.folder)["tiles"])
        self.edit("height", np.s_[1023, 1023:1025], [65535, 32769])
        preview = bridge.import_maps(self.root, self.folder, dry_run=True)
        self.assertEqual(preview["changed_pixels"]["height"], 2)
        self.assertEqual(self.snapshot(), before)
        result = bridge.import_maps(self.root, self.folder)
        self.assertEqual(result["tiles"], ["h_00_01.png", "h_01_01.png"])
        for name in result["tiles"]:
            self.assertEqual((Path(result["backup"]) / name).read_bytes(), before[name])
        self.assertEqual(pixels(self.root / "h_00_01.png")[0, -1].tolist(), [255, 255, 17, 0])
        self.assertEqual(pixels(self.root / "h_01_01.png")[0, 0].tolist(), [128, 1, 17, 0])
        self.assertFalse(bridge.import_maps(self.root, self.folder)["tiles"])
        self.edit("height", (1023, 1024), 256)
        self.assertEqual(bridge.import_maps(self.root, self.folder)["tiles"], ["h_01_01.png"])

    def test_reviewed_editor_patch_preserves_source_and_exchange(self):
        before = self.snapshot()
        bridge.export_maps(self.root, self.folder, layers=["height", "coverage"])
        manifest = (self.folder / bridge.MANIFEST).read_bytes()
        dest = self.folder.parent / "patch"
        self.edit("height", (1000, 1024), 40001)
        self.edit("coverage", (0, 441), 15)
        result = bridge.import_maps(self.root, self.folder, dry_run=True)
        args = dict(review=result["review"], patch_out=dest)
        bridge.import_maps(self.root, self.folder, **args)
        self.assertEqual(sorted(p.name for p in dest.iterdir()), sorted(result["tiles"]))
        self.assertEqual(pixels(dest / "h_01_00.png")[1000, 0].tolist(), [156, 65, 17, 0])
        self.assertEqual(pixels(dest / "m_01_00.png")[0, 185].tolist(), [1, 0, 29, 15])
        with self.assertRaises(ValueError):
            bridge.import_maps(self.root, self.folder, **args)
        self.assertEqual(before, self.snapshot())
        self.assertEqual(manifest, (self.folder / bridge.MANIFEST).read_bytes())

    def test_reject_stale_review_and_unsigned_patch(self):
        bridge.export_maps(self.root, self.folder, layers=["height"])
        dest = self.folder.parent / "patch"
        self.edit("height", (0, 1), 35100)
        before = self.snapshot()
        with self.assertRaises(ValueError):
            bridge.import_maps(self.root, self.folder, patch_out=dest)
        review = bridge.import_maps(self.root, self.folder, dry_run=True)["review"]
        self.edit("height", (0, 1), 35101)
        with self.assertRaisesRegex(ValueError, "changed since review"):
            bridge.import_maps(self.root, self.folder, patch_out=dest, review=review)
        self.assertFalse(dest.exists())
        self.assertEqual(before, self.snapshot())

    def test_region_selective_import_and_source_conflict(self):
        layers = bridge.export_maps(self.root, self.folder, region=[1024, 0, 1024])
        self.assertEqual(layers["blend"]["min_x"], 512)
        self.assertEqual(layers["blend"]["width"], 512)
        self.edit("blend", (0, 0), 120)
        self.edit("coverage", (0, 0), 0)
        tile = self.root / "m_02_00.png"
        Image.new("RGBA", (256, 256), (80, 90, 29, 255)).save(tile)
        bridge.import_maps(self.root, self.folder, ["coverage"])
        self.assertEqual(pixels(tile)[0, 0].tolist(), [80, 90, 29, 0])
        with self.assertRaisesRegex(ValueError, "Conflicting"):
            bridge.import_maps(self.root, self.folder)

    def test_world_height_tiff(self):
        bridge.export_maps(self.root, self.folder, ["height"], metres=True)
        path = self.folder / "height.tif"
        with self.assertRaisesRegex(ValueError, "PNG height"):
            bridge.import_maps(self.root, self.folder, dry_run=True, photoshop=True)
        atlas = pixels(path)
        self.assertEqual(atlas[0, 0], -40)
        atlas[0, 0] = 380
        Image.fromarray(atlas).save(path)
        result = bridge.import_maps(self.root, self.folder)
        self.assertEqual(result["changed_pixels"], {"height": 1})
        self.assertEqual(pixels(self.root / "h_00_00.png")[0, 0].tolist(), [255, 255, 17, 0])
        for bad in (np.nan, 381):
            atlas[0, 0] = bad
            Image.fromarray(atlas).save(path)
            with self.assertRaisesRegex(ValueError, "elevation"):
                bridge.import_maps(self.root, self.folder)

    def test_bad_map_or_metadata_leaves_source_untouched(self):
        with self.assertRaisesRegex(ValueError, "aligned"):
            bridge.export_maps(self.root, self.folder, region=[1, 0, 1024])
        bridge.export_maps(self.root, self.folder)
        before = self.snapshot()
        self.edit("height", (1, 1), 400)
        for name, mode, size in (("coverage", "L", 512), ("height", "L", 2048)):
            Image.new(mode, (size, size)).save(self.folder / (name + ".png"))
            with self.assertRaisesRegex(ValueError, name):
                bridge.import_maps(self.root, self.folder)
            self.assertEqual(before, self.snapshot())
        self.meta.write_bytes(before["terrain.meta"] + b"# changed\n")
        with self.assertRaisesRegex(ValueError, "terrain.meta"):
            bridge.import_maps(self.root, self.folder)

    def test_transient_directory_lock_retries_only_for_fresh_output(self):
        locked = PermissionError("locked")
        locked.winerror = 5
        with patch.object(Path, "rename", side_effect=[locked, None]) as rename:
            bridge.publish_directory(self.root, self.folder)
            self.assertEqual(rename.call_count, 2)
        with patch.object(Path, "rename", side_effect=locked) as rename:
            with self.assertRaises(PermissionError):
                bridge.publish_directory(self.folder, self.root)
            self.assertEqual(rename.call_count, 1)

    def test_failed_publication_rolls_back(self):
        bridge.export_maps(self.root, self.folder, ["coverage"])
        before = self.snapshot()
        self.edit("coverage", np.s_[0, 255:257], 0)
        replace = os.replace

        def fail_second(src, dst):
            if dst.name == "m_01_00.png":
                raise OSError("simulated failure")
            replace(src, dst)

        with patch.object(os, "replace", fail_second):
            with self.assertRaisesRegex(OSError, "simulated"):
                bridge.import_maps(self.root, self.folder)
        self.assertEqual(self.snapshot(), before)
        self.assertEqual(len(bridge.import_maps(self.root, self.folder)["tiles"]), 2)
