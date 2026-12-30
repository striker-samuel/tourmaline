import json
import shutil
import struct
import zlib
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import tile_atlas as atlas
import texture_tileset as ts

try:
    from PIL import Image
except ImportError:
    Image = None


class UvTests(unittest.TestCase):
    def test_local_uv_transform(self):
        r = (0.25, 0.125, 0.5, 0.25)
        self.assertEqual(atlas.uv(r, 0, 0), (0.25, 0.125))
        self.assertEqual(atlas.uv(r, 0, 0, turns=1), (0.75, 0.125))
        self.assertEqual(atlas.uv(r, 1, 0, flip_u=True, flip_v=True), (0.25, 0.375))
        for value in [-0.01, 1.1, float("nan")]:
            with self.assertRaises(ValueError):
                atlas.uv(r, value, 0.5)


@unittest.skipUnless(Image, "Pillow unavailable")
class PackerTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.recipe = self.root / "kit.json"
        self.output = self.root / "packed"
        self.spec = {
            "size": [8, 8], "columns": 2, "gutter": 4,
            "layers": {"color": {"file": "kit.ktx2"},
                       "rough": {"file": "rough.ktx2", "divisor": 2, "filter": "linear-data"}},
            "tiles": [],
        }
        for i, value in enumerate((0, 255, 75)):
            name = f"tile{i}"
            image = Image.new("RGBA", (8, 8), (value, 90, 50, value))
            image.putpixel((0, 0), (value, 25, 89, value))
            image.save(self.root / f"{name}.png")
            Image.new("L", (8, 8), value).save(self.root / f"{name}_r.png")
            self.spec["tiles"].append({"name": name, "files": {
                "color": f"{name}.png", "rough": f"{name}_r.png"}})

    def bake(self):
        self.recipe.write_text(json.dumps(self.spec), encoding="utf-8")
        return atlas.layout(self.recipe)

    @unittest.skipUnless(shutil.which("ktx"), "KTX tools unavailable")
    def test_packed_transfers_and_mip_limits(self):
        self.bake()
        result = atlas.pack(self.recipe, self.output)
        self.assertEqual(json.loads((self.output / "kit.atlas.json").read_text()), result)
        self.assertEqual(sorted(p.name for p in self.output.iterdir()),
                         ["kit.atlas.json", "packed.tileset"])
        raw = (self.output / result["tileset"]).read_bytes()
        magic, count, size, crc, _, pos = ts.HEADER.unpack_from(raw)
        self.assertEqual((magic, count, size, crc), (ts.MAGIC, 2, len(raw)-pos, zlib.crc32(raw[pos:])))
        for fmt, levels in [(43, 3), (37, 2)]:
            n, m, length, offset, crc = ts.ENTRY.unpack_from(raw, pos)
            data = raw[offset:offset+length]
            self.assertEqual(zlib.crc32(data), crc)
            self.assertEqual(struct.unpack_from("<I", data, 12)[0], fmt)
            self.assertEqual(struct.unpack_from("<II", data, 40), (levels, 2))
            self.assertEqual(len(ts.describe(data)), levels)
            pos += ts.ENTRY.size + n + 4*m
        self.assertEqual(pos, len(raw))

    def test_layers_corners_and_mips(self):
        result, sheets = self.bake()
        self.assertEqual(result["tiles"]["tile2"]["pixels"], [4, 20, 8, 8])
        self.assertEqual(result["tiles"]["tile1"]["uv"], [.625, .125, .25, .25])
        color = sheets["kit.ktx2"]
        with color.copy() as color:
            self.assertEqual(color.getpixel((0, 0)), (0, 25, 89, 0))
            self.assertEqual(color.getpixel((31, 15)), (255, 90, 50, 255))
        for key in ["color", "rough"]:
            layer = result["layers"][key]
            with sheets[layer["file"]].copy() as raw:
                image = raw if key == "rough" else raw.getchannel("A")
                for level in range(layer["lastAlignedGutterMip"] + 1):
                    mip = image.reduce(2 ** level)
                    # Both adjacent tiles stay constant all the way to the gutter edge.
                    x, y = mip.width // 2, mip.height // 4
                    self.assertEqual(mip.getpixel((x - 1, y)), 0)
                    self.assertEqual(mip.getpixel((x, y)), 255)

    def test_invalid_layout_fails_before_publication(self):
        for key, value in [("gutter", 3), ("columns", 0), ("size", [8, 9])]:
            initial = self.spec[key]
            self.spec[key] = value
            with self.assertRaises(ValueError):
                self.bake()
            self.spec[key] = initial
        self.spec["layers"]["rough"]["file"] = "../oops.png"
        with self.assertRaises(ValueError):
            self.bake()
        self.assertFalse(self.output.exists())

    def test_duplicate_tile(self):
        self.spec["tiles"][1]["name"] = "tile0"
        with self.assertRaises(ValueError):
            self.bake()


if __name__ == "__main__":
    unittest.main()
