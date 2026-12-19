"""GPU-free contracts for the snow course and its rendered probe source."""
import itertools
import json
from pathlib import Path
import sys
import tempfile
import unittest

try:
    import numpy as np
    import PIL
except ImportError:
    np = None

if np is not None:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    try:
        import snow_island as island
    finally:
        sys.path.pop(0)


@unittest.skipIf(np is None, "Snow island generation requires NumPy and Pillow")
class SnowIslandTests(unittest.TestCase):
    def test_surface_wind(self):
        zones = island.snow_map()
        wind = zones["wind"]
        grid = wind["grid"]
        self.assertTrue(all(len(row) == len(grid) for row in grid))
        self.assertTrue(all(0 <= speed <= 32 for row in grid for _, speed in row))
        self.assertGreater(grid[0][2][1], grid[1][2][1])
        self.assertTrue(0 < wind["gust"] <= 1)
        graphs = zones["assetPalettes"]["powder"]["procedurals"]
        self.assertIn(island.CLIFF_STREAMERS, graphs)
        with tempfile.TemporaryDirectory() as directory:
            out = Path(directory)
            island.stage_procedurals(zones, out)
            self.assertEqual(set(island.procedural_sources(out)),
                             set(graphs + zones["procedurals"]))
            surface = json.loads((out / "island_surface.procedural").read_text())
            self.assertTrue({"TerrainScatter", "GpuMeshInstances", "Shoreline", "FoamRibbon"}
                            <= {node["type"] for node in surface["nodes"]})
            stones = json.loads((out / "beach_stones.procedural").read_text())
            mesh = next(node["mesh"] for node in stones["nodes"] if node["type"] == "GpuMeshInstances")
            self.assertEqual(len(mesh["indices"]) % 3, 0)
            self.assertLess(max(mesh["indices"]), len(mesh["positions"]))
            snow = out / "alpine.procedural"
            nodes = json.loads(snow.read_text())["nodes"]
            self.assertEqual(sum(n["type"] == "GpuSprites" for n in nodes), 2)
            box = next(n for n in nodes if n["type"] == "CameraBox")
            self.assertEqual(box["values"]["vy"], -2.25)
            moved = out / "renamed.procedural"
            snow.rename(moved)
            Path(str(snow) + ".meta").rename(Path(str(moved) + ".meta"))
            snow = moved
            snow.write_text("local edits")
            island.stage_procedurals(zones, out)
            self.assertEqual(snow.read_text(), "local edits")
            zones["procedurals"] = ["../outside.procedural"]
            with self.assertRaises(ValueError):
                island.stage_procedurals(zones, out)

    def test_cove_and_headlands(self):
        # Sample at the heightfield pitch. The run crosses one connected
        # beach with two distinct headlands and safe water beyond them.
        pitch = 10000 / 1024
        x = np.arange(-12, 13) * pitch
        offsets = island.shoreline_offset(x)
        self.assertLess(offsets.min(), -15)
        self.assertGreater(offsets[x < -60].max(), 25)
        self.assertGreater(offsets[x > 60].max(), 20)
        self.assertLess(np.abs(offsets).max(), 50)
        self.assertLess(np.abs(np.diff(offsets)).max(), 2 * pitch)
        # Tile boundaries must not change the shape.
        np.testing.assert_array_equal(offsets, np.concatenate(
            [island.shoreline_offset(part) for part in np.array_split(x, 2)]))

    def test_release_pack(self):
        balls = island.downhill_balls()
        self.assertEqual(balls, island.downhill_balls())
        self.assertEqual(len(balls), 31)
        radii = [b["radius"] for b in balls]
        self.assertGreater(max(radii) / min(radii), 20)
        for a, b in itertools.combinations(balls, 2):
            gap = np.hypot(a["lane"] - b["lane"], a["advance"] - b["advance"])
            self.assertGreater(gap, sum(v["radius"] + v["halfLength"] for v in (a, b)))
        chrome = next(b for b in balls if b["finish"] == "Chrome")
        self.assertLess(chrome["advance"], 0)
        self.assertGreater(chrome["pace"], balls[1]["pace"])
        self.assertLess(chrome["lane"] * chrome["drift"], 0)

    def test_wide_bank_covers_every_shot(self):
        with tempfile.TemporaryDirectory() as folder:
            camera = island.camera_settings(Path(folder))
        self.assertEqual(camera["shots"].keys(), camera["panoramic"].keys())
        for key, shot in camera["shots"].items():
            wide = camera["panoramic"][key]
            self.assertNotIn("screenFollow", shot)
            framing = wide["screenFollow"]
            for anchor in framing["anchor"]:
                self.assertIn(anchor, (1/3, 2/3))
            self.assertTrue(0 < framing["padding"] < 1/3)
            for name in ("offset", "endOffset"):
                self.assertGreater(np.linalg.norm(wide[name]), 3 * np.linalg.norm(shot[name]))

    def test_skin_sphere(self):
        skin, = (b for b in island.downhill_balls() if b["finish"] == "Skin")
        self.assertEqual(skin["shape"], "Sphere")
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "Skin"
            island.rolling_mesh(path)
            asset = json.loads((path / "Skin.gltf").read_text())
        ext = "SMVK_materials_skinDualLobe"
        self.assertIn(ext, asset["extensionsUsed"])
        mat, = asset["materials"]
        self.assertTrue(mat["extensions"][ext]["enabled"])
        pbr = mat["pbrMetallicRoughness"]
        self.assertEqual(pbr["metallicFactor"], 0)
        self.assertAlmostEqual(pbr["roughnessFactor"], .32)

    def test_luminous_spheres(self):
        names = [b["finish"] for b in island.downhill_balls()]
        with tempfile.TemporaryDirectory() as folder:
            for name in ("Ember", "Violet"):
                self.assertEqual(names.count(name), 1)
                path = Path(folder) / name
                island.rolling_mesh(path)
                asset = json.loads((path / (name + ".gltf")).read_text())
                mat = asset["materials"][0]
                strength = mat["extensions"]["KHR_materials_emissive_strength"]["emissiveStrength"]
                self.assertGreater(strength, 1000)
                if name == "Ember":
                    self.assertNotIn("KHR_lights_punctual", asset["extensionsUsed"])
                    continue
                ext = "KHR_lights_punctual"
                self.assertEqual(asset["nodes"][0]["extensions"][ext]["light"], 0)
                light, = asset["extensions"][ext]["lights"]
                self.assertEqual(light["type"], "point")
                r, g, b = light["color"]
                self.assertGreater(b, r)
                self.assertGreater(r, 10*g)
                self.assertGreater(light["range"], 10)

    def test_solar_stream_order(self):
        import struct

        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            poses = [(0., 1., 2.), (3., 4., 5.)]
            for i in range(120):
                np.full((4, 4, 4), i+1, dtype="<f4").tofile(root / f"{i}.rgba32f")
            island.write_probe_stream(root, poses, 1, 10)
            with (root / "capture").open("rb") as stream:
                self.assertEqual(struct.unpack("<4sIII", stream.read(16)), (b"RCF2", 1, 2, 10))
                for i, pose in enumerate(poses):
                    self.assertEqual(struct.unpack("<4f", stream.read(16)), (*pose, 650.))
                    faces = np.fromfile(stream, "<f4", count=10*6*4).reshape(10, 6, 4)
                    for key in range(10):
                        start = 1 + 60*i + 6*key
                        np.testing.assert_array_equal(faces[key, :, 0], np.arange(start, start+6))
                self.assertEqual(stream.read(1), b"")

    def test_linear_face_orientation_and_filter(self):
        image = np.zeros((8, 8, 4), dtype="<f4")
        image[1, 0, 0] = 16000
        image[6, 6, 1] = 32000
        result = island.probe_face(image, 2)
        self.assertEqual(result.shape, (2, 2, 4))
        self.assertEqual(result[0, 1, 0], 1000)
        self.assertEqual(result[1, 0, 1], 2000)
        with self.assertRaises(ValueError):
            island.probe_face(image[:7], 2)
        image[0, 0, 0] = np.nan
        with self.assertRaises(ValueError):
            island.probe_face(image, 2)
