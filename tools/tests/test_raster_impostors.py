# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""End-to-end raster impostor checks using the native command-line importer."""
import json
import math
import os
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

try:
    from PIL import Image
except ImportError:
    Image = None


ROOT = Path(__file__).resolve().parents[2]
IMPORT = Path(os.environ.get("TOURMALINE_IMPORT_EXE",
              ROOT / "out/build/x64-Release" / ("Import.exe" if os.name == "nt" else "Import")))


@unittest.skipUnless(IMPORT.is_file() and Image, "Build Import and install Pillow")
class RasterImpostorTests(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory()
        self.addCleanup(work.cleanup)
        self.folder = Path(work.name)
        self.source = self.folder / "Shrubs.gltf"
        self.card = self.folder / "Shrubs_Octahedral.gltf"
        # An off-centre quad. Left half transparent, right half green.
        image = Image.new("RGBA", (16, 16), (245, 0, 0, 0))
        image.paste((50, 180, 90, 255), (8, 0, 16, 16))
        image.save(self.folder / "Mask.png")
        payload = struct.pack("<20f6I", 1, 0, 3, 3, 0, 3, 3, 2, 3, 1, 2, 3,
                              0, 1, 1, 1, 1, 0, 0, 0, 0, 2, 1, 0, 3, 2)
        self.source.with_suffix(".bin").write_bytes(payload)
        primitive = {"attributes": {"POSITION": 0, "TEXCOORD_0": 1},
                     "indices": 2, "material": 0, "mode": 4}
        doc = {
            "asset": {"version": "2.0"}, "scene": 0, "scenes": [{"nodes": [0, 1]}],
            "nodes": [{"mesh": 0}, {"mesh": 1, "translation": [10, 0, 0]}],
            "meshes": [{"primitives": [primitive]} for _ in range(2)],
            "buffers": [{"uri": "Shrubs.bin", "byteLength": len(payload)}],
            "bufferViews": [{"buffer": 0, "byteOffset": offset, "byteLength": size}
                            for offset, size in [(0, 48), (48, 32), (80, 24)]],
            "accessors": [{"bufferView": 0, "componentType": 5126, "type": "VEC3",
                           "count": 4, "min": [1, 0, 3], "max": [3, 2, 3]},
                          {"bufferView": 1, "componentType": 5126, "type": "VEC2", "count": 4},
                          {"bufferView": 2, "componentType": 5125, "type": "SCALAR", "count": 6}],
            "images": [{"uri": "Mask.png"}], "textures": [{"source": 0}],
            "materials": [{"alphaMode": "MASK", "doubleSided": True,
                           "pbrMetallicRoughness": {"baseColorTexture": {"index": 0}}}],
        }
        self.source.write_text(json.dumps(doc), encoding="utf-8")

    def bake(self, *args, ok=True):
        result = subprocess.run([IMPORT.resolve(), self.source, "--raster-impostor", "octahedral",
                                 "--raster-impostor-res", "32", *args], cwd=self.folder,
                                stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        log = result.stdout.decode("utf-8", "replace")
        self.assertEqual(result.returncode == 0, ok, log[-1200:])
        return log

    def check_strip(self, doc, prim):
        """Reconstruct packed offsets like the VS and check the shared edges."""
        blob = self.card.with_suffix(".bin").read_bytes()

        def rows(index):
            acc = doc["accessors"][index]
            view = doc["bufferViews"][acc["bufferView"]]
            code = {"VEC3": "3f", "VEC4": "4f", "VEC2": "2f", "SCALAR": "I"}[acc["type"]]
            start = view["byteOffset"]
            return list(struct.iter_unpack("<"+code, blob[start:start+view["byteLength"]]))

        attr = prim["attributes"]
        offsets, profile, caps = [], [], set()
        for pos, uv, rgba in zip(*[rows(attr[k]) for k in ("POSITION", "TEXCOORD_0", "COLOR_0")]):
            span, height, left, right = [round(c*255.)/255. for c in rgba]
            bits = round(height * 255)
            caps.add(min(bits, 255-bits))
            x = math.copysign(span, uv[0])
            y = math.copysign(float(bits >= 128), uv[1])
            radius = abs(struct.unpack("<e", struct.pack("<e", uv[0]))[0])
            self.assertAlmostEqual(pos[0]-x*radius, 2., places=6)
            self.assertAlmostEqual(pos[1]-y*radius, 1., places=6)
            offsets.append((-left if x < 0 else right, y))
            profile.append((span, left, right))
        idx = [i for (i,) in rows(prim["indices"])]
        self.assertIn(len(offsets), (4, 6))
        self.assertEqual(len(idx), (len(offsets)-2)*3)
        self.assertEqual(set(idx), set(range(len(offsets))))
        widest = max(max(row[1:]) for row in profile)
        for i in range(0, len(offsets), 2):
            self.assertEqual(profile[i], profile[i+1])
            self.assertEqual(profile[i][0], widest)
            self.assertEqual(offsets[i][1], offsets[i+1][1])
            self.assertLess(offsets[i][0], 0.)
            self.assertGreater(offsets[i+1][0], 0.)
            if i:
                for j in (i, i+1):
                    dx = abs(offsets[j][0]-offsets[j-2][0])
                    dy = offsets[j][1]-offsets[j-2][1]
                    self.assertLessEqual(dx/dy, .46)
        area = 0.
        for i in range(0, len(idx), 3):
            indices = idx[i:i+3]
            self.assertEqual(max(indices)//2 - min(indices)//2, 1)
            o, a, b = [offsets[j] for j in indices]
            cross = (a[0]-o[0])*(b[1]-o[1]) - (a[1]-o[1])*(b[0]-o[0])
            self.assertGreater(cross, .7)
            area += cross*.5
        integral = sum((offsets[i][1]-offsets[i-2][1]) *
                       sum(profile[i][1:]+profile[i-2][1:])*.5
                       for i in range(2, len(offsets), 2))
        self.assertAlmostEqual(area, integral)
        self.assertLessEqual(area, 4.)
        self.assertEqual(len(caps), 1)
        return offsets, widest, caps.pop()

    def test_split_only_when_taper_pays_for_the_extra_edges(self):
        for tip, expected in ((6, 4), (3, 6)):
            with self.subTest(tip=tip):
                mask = Image.new("RGBA", (16, 16))
                for y in range(16):
                    width = round(8 - (8-tip)*abs(y-7.5)/7.5)
                    mask.paste((50, 180, 90, 255), (8-width, y, 8+width, y+1))
                mask.save(self.folder / "Mask.png")
                self.bake("--raster-impostor-res", "64", "--raster-impostor-count", "1")
                doc = json.loads(self.card.read_bytes())
                points, _, _ = self.check_strip(doc, doc["meshes"][0]["primitives"][0])
                self.assertEqual(len(points), expected)

    def test_strips_cover_all_views_under_roll(self):
        # A tapered canopy needs a flared base. Isolated pixels at the two
        # margins must survive, even when a neighbouring view rotates.
        mask = Image.new("RGBA", (16, 16))
        for y in range(16):
            width = 2 if y < 5 or y > 11 else 7
            mask.paste((50, 180, 90, 255), (8-width, y, 8+width, y+1))
        mask.putpixel((1, 13), (50, 180, 90, 255))
        mask.save(self.folder / "Mask.png")
        self.bake("--raster-impostor-res", "64", "--raster-impostor-count", "1")
        doc = json.loads(self.card.read_bytes())
        points, widest, caps = self.check_strip(doc, doc["meshes"][0]["primitives"][0])
        self.assertLess(widest, 1.)
        with Image.open(self.card.with_suffix(".png")) as tex:
            support = set()
            limits = (1., 1., 1., 1.-(caps & 3)/15., 1.-((caps >> 2) & 3)/10.,
                      1.-(caps >> 4)/15., 1.-(caps >> 4)/15.)
            for x0 in range(13):
                for y0 in range(13):
                    ring = abs(6-abs(x0-6)-abs(y0-6))
                    for j in range(64):
                        for i in range(64):
                            if tex.getpixel((64*x0+i, 64*y0+j))[3]:
                                support.add((i, j))
                                self.assertLessEqual(math.hypot(i-31.5, j-31.5)/32., limits[ring])
        self.assertTrue(support)
        for roll in (0., -.045, .12, -.3, 1.2, 2.8):
            c, s = math.cos(roll), math.sin(roll)
            expand = min(1., 1.11 * math.hypot(c-1., s) / (1.-widest))
            for i, j in support:
                u, v = (i-31.5)/32., (31.5-j)/32.
                x, y = u*c-v*s, u*s+v*c
                k = (2 if y > 0 and len(points) == 6 else 0) + int(x > 0)
                a, b = points[k], points[k+2]
                width = abs(a[0]+(b[0]-a[0])*(y-a[1])/(b[1]-a[1]))
                self.assertLessEqual(abs(x), width + expand*(1.-width) + 1.e-6)

    def test_mask_poles_pages_and_reimport(self):
        self.bake("--impostor", "off")
        self.assertTrue(self.source.with_suffix(".geometry").is_file())
        self.assertTrue(self.card.with_suffix(".geometry").is_file())
        doc = json.loads(self.card.read_text(encoding="utf-8"))
        self.assertEqual(doc["images"][0]["uri"], "Shrubs_Octahedral.coverage.ktx2")
        atlas = self.folder / doc["images"][0]["uri"]
        self.assertEqual(atlas.read_bytes()[:12], b"\xabKTX 20\xbb\r\n\x1a\n")
        self.assertEqual(len(doc["meshes"]), 2)
        for mesh in doc["meshes"]:
            prim, = mesh["primitives"]
            self.check_strip(doc, prim)
            pos = doc["accessors"][prim["attributes"]["POSITION"]]
            self.assertAlmostEqual(pos["min"][0] + pos["max"][0], 4)
        self.assertEqual(len(doc["images"]), 3)
        with Image.open(self.card.with_suffix(".png")) as tex:
            self.assertEqual(tex.size, (832, 416))
            for base in (0, 416):
                x = base + 6*32 + 16
                # Both horizontal directions and edge-on top pole.
                self.assertEqual(tex.getpixel((x-5, 400))[3], 0)
                self.assertEqual(tex.getpixel((x+5, 400)), (50, 180, 90, 255))
                self.assertEqual(tex.getpixel((x-5, 16))[3], 255)
                self.assertEqual(tex.getpixel((x+5, 16))[3], 0)
                self.assertEqual(tex.getpixel((x, 208))[3], 0)
        # A -Z normal must still be -Z from the other side of a crown.
        with Image.open(self.folder/"Shrubs_OctahedralNormal.png") as tex:
            for sample in ((213, 400), (203, 16)):
                self.assertEqual(tex.getpixel(sample), (128, 128, 0, 255))
        self.bake("--impostor", "on", "--raster-impostor-count", "1")
        self.assertEqual(len(json.loads(self.card.read_text(encoding="utf-8"))["meshes"]), 1)

    def test_direct_atlas_matches_cli_png_input(self):
        tool = IMPORT.with_name("CutoutMips" + IMPORT.suffix)
        if not tool.is_file():
            self.skipTest("Build CutoutMips beside Import")
        self.bake("--impostor", "off")
        output = self.folder / "standalone.ktx2"
        subprocess.run([tool.resolve(), self.card.with_suffix(".png"), output,
                        "--grid", "26x13", "--cutoff", ".48"], check=True,
                       stdout=subprocess.DEVNULL, timeout=30)
        self.assertEqual(self.card.with_suffix(".coverage.ktx2").read_bytes(),
                         output.read_bytes())

    def test_bad_arguments_and_artist_collision(self):
        self.bake("--raster-impostor-res", "31", ok=False)
        self.bake("--raster-impostor-count", "3", ok=False)
        self.assertFalse(self.card.exists())
        sibling = self.card.with_suffix(".png")
        sibling.write_bytes(b"artist")
        self.assertIn("Refusing to overwrite", self.bake(ok=False))
        self.assertEqual(sibling.read_bytes(), b"artist")
