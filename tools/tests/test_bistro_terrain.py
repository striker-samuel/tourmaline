"""Height, mask and flight contracts for the tiled Bistro scene."""
import json
import sys
import unittest
from pathlib import Path

try:
    import numpy as np
except ImportError:
    np = None

if np is not None:
    sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
    try:
        import bistro_terrain as terrain
    finally:
        sys.path.pop(0)


@unittest.skipIf(np is None, "Bistro terrain generation needs NumPy")
class TerrainTests(unittest.TestCase):
    def test_volcanic_relief_and_masks(self):
        axis = np.linspace(-20_000, 20_000, 161)
        y = terrain.volcanic_island(axis, axis[:, None])
        self.assertGreater(y.max() - y.min(), 3600)
        self.assertTrue(np.all(y[[0, -1]] < terrain.WATER_Y))
        self.assertTrue(np.all(y[:, [0, -1]] < terrain.WATER_Y))
        self.assertGreater(y.min(), terrain.ISLAND_BASE)
        self.assertLess(y.max(), terrain.ISLAND_BASE + terrain.ISLAND_RANGE)
        zones = terrain.load_zones(Path(__file__).resolve().parents[2] /
                                   "benchmarks/cinder_sound.json")
        self.assertEqual({zone["ecotope"] for zone in zones}, {"meadow", "heath", "wetland"})
        water = terrain.sample_tile(0, 0, False, island=True, zones=zones)
        self.assertFalse(water[..., 1].any())
        self.assertTrue(np.all(water[..., 3] == 255))
        self.assertTrue(np.all(water[..., 0].astype(int) + water[..., 2] <= 255))

    def test_cinder_bistros(self):
        path = Path(__file__).resolve().parents[2] / "benchmarks/cinder_sound.json"
        sites = json.loads(path.read_text(encoding="utf-8"))["bistros"]
        self.assertEqual(sorted(s["ecotope"] for s in sites), ["heath", "meadow", "wetland"])
        tour = terrain.bistro_tour(sites)
        self.assertEqual(tour.count(" -resident "), 3)
        self.assertEqual(tour.count("createLight "), 18)
        self.assertEqual(tour.count("setLightAttr "), 18)
        # A quarter turn around Y rotates the actual imported sconce with its block.
        self.assertIn('MeadowSconce" -at point -t -3365.550 110.450 5384.530 ', tour)
        zones = terrain.load_zones(path)
        q = round((100 - terrain.WM_BASE) * 65535 / terrain.ISLAND_RANGE)
        atlas = np.full((terrain.SAMPLES, terrain.SAMPLES), q, dtype=np.uint16)
        terrain.grade_bistros(atlas, sites)
        for site in sites:
            x, y, z = site["position"]
            ix = int((x - terrain.ORIGIN) / terrain.PITCH)
            iz = int((z - terrain.ORIGIN) / terrain.PITCH)
            self.assertEqual(atlas[iz, ix+17], q)
            ground = terrain.WM_BASE + float(atlas[iz, ix]) * terrain.ISLAND_RANGE / 65535
            self.assertAlmostEqual(ground, y - 0.65, delta=0.04)
            self.assertGreater(ground, terrain.WATER_Y)
            tx, u = divmod(x - terrain.ORIGIN, terrain.BLOCK)
            tz, v = divmod(z - terrain.ORIGIN, terrain.BLOCK)
            mask = terrain._mask(tx, tz, atlas, False, zones, True, terrain.WM_BASE,
                                 terrain.ISLAND_RANGE, sites)
            r, g, b, a = map(int, mask[v * terrain.MASK_RES // terrain.BLOCK,
                                      u * terrain.MASK_RES // terrain.BLOCK])
            self.assertEqual((g, a), (0, 255))
            weights = {"meadow": 255 - r - b, "heath": r, "wetland": b}
            self.assertEqual(max(weights, key=weights.get), site["ecotope"])

    def test_world_machine_linear_height_import(self):
        from tempfile import TemporaryDirectory
        from unittest.mock import patch
        try:
            from PIL import Image
        except ImportError:
            self.skipTest("World Machine PNG import needs Pillow")
        # Use a small asymmetric image to catch flips and normalization.
        with TemporaryDirectory() as tmp, patch.object(terrain, "SAMPLES", 4):
            path = Path(tmp) / "export.png"
            a = np.arange(16, dtype=np.uint16).reshape(4, 4) * 3391 + 271
            Image.fromarray(a).save(path)
            np.testing.assert_array_equal(terrain.world_machine_atlas(path), a)
            for bad in (a.astype(np.uint8), a[:2], np.zeros_like(a)):
                Image.fromarray(bad).save(path)
                with self.assertRaises(ValueError):
                    terrain.world_machine_atlas(path)

    def test_world_machine_masks_use_export_datum(self):
        from tempfile import TemporaryDirectory
        from unittest.mock import patch
        try:
            from PIL import Image
        except ImportError:
            self.skipTest("World Machine PNG import needs Pillow")

        # One tile of seabed at 20 m. Decoding the seed datum would raise
        # this to 291 m, giving it dry heath and building invitations.
        with TemporaryDirectory() as tmp, patch.multiple(
                terrain, WORLD=1000, H_TILE=1000, ORIGIN=-500, SAMPLES=128,
                H_RES=128, PITCH=1000 / 128, MASK_RES=32):
            out = Path(tmp)
            q = round((20 - terrain.WM_BASE) * 65535 / terrain.ISLAND_RANGE)
            h = np.full((128, 128), q, dtype=np.uint16)
            h[0, 0] += 1
            Image.fromarray(h).save(out / "export.png")
            terrain.generate(out, island=True, world_machine=out / "export.png")
            with Image.open(out / "h_00_00.png") as tile:
                rg = np.asarray(tile, dtype=np.uint16)
                np.testing.assert_array_equal(rg[..., 0] * 256 + rg[..., 1], h)
            with Image.open(out / "m_00_00.png") as tile:
                paint = np.asarray(tile)
                self.assertTrue(np.all(paint == [0, 0, 255, 255]))
            self.assertIn(f"baseY={terrain.WM_BASE}\n",
                          (out / "terrain.meta").read_text(encoding="utf-8"))

    def test_valley_mask_layout(self):
        zones = terrain.load_zones(Path(__file__).resolve().parents[2] /
                                   "benchmarks/bistro_valley.msgpack")
        for tx, tz in [(19, 18), (20, 19), (20, 17), (30, 25)]:
            original = terrain.sample_tile(tx, tz, False, river_bed=True)
            mask = terrain.sample_tile(tx, tz, False, river_bed=True, zones=zones)
            np.testing.assert_array_equal(mask[..., 1::2], original[..., 1::2])
            self.assertTrue(np.all(mask[..., 0].astype(int) + mask[..., 2] <= 255))
            self.assertTrue(np.all(original[..., 2] == 0))
        # Compare the same ground height to isolate the authored influence.
        x = np.array([[-516., 660., 211., 235.]])
        z = np.array([[-1320., -990., -2310., 192.]])
        heath, wet = terrain.ecotopes(x, z, np.full_like(x, 64), zones)
        self.assertGreater(wet[0, 0], 0.8)
        self.assertGreater(heath[0, 1], 0.8)
        self.assertGreater((1 - wet - heath)[0, 2], 0.6)
        self.assertGreater(wet[0, 3], 0.8)  # rotated Willow Bend
        _, shore = terrain.ecotopes(x, z, np.full_like(x, terrain.WATER_Y), zones)
        self.assertTrue(np.all(shore == 1))

    def test_valley_priority_and_tile_continuity(self):
        zone = dict(center=[0, 50, 0], halfExtent=[100, 25, 100], yaw=37,
                    feather=100, ecotope="wetland")
        x = np.array([[-0.001, 0.001]])
        z, y = np.zeros_like(x), np.full_like(x, 50)
        weights = terrain.ecotopes(x, z, y, [zone, dict(zone, ecotope="heath")])
        self.assertTrue(np.all(weights[1] > 0.8))
        for w in weights:
            self.assertAlmostEqual(w[0, 0], w[0, 1], places=4)

    def test_world_and_flight(self):
        self.assertEqual(terrain.WORLD, 40_000)
        self.assertEqual(terrain.ORIGIN, -20_000)
        self.assertEqual(terrain.H_TILE * 4, terrain.WORLD)
        self.assertEqual(terrain.BLOCK * 40, terrain.WORLD)
        self.assertEqual(terrain.H_RES * 4, 4096)
        heights = terrain.landscape(0, np.arange(300, -2701, -5))
        self.assertLess(float(heights.max()) + 25, 125)

    def test_rg16_across_tile_seam(self):
        step = terrain.H_TILE / terrain.H_RES
        z = (np.arange(terrain.H_RES) + 0.5) * step
        for tx, col, x in [(1, -1, -0.5 * step), (2, 0, 0.5 * step)]:
            pixels = terrain.sample_tile(tx, 2, True)
            self.assertEqual(pixels.shape, (1024, 1024, 4))
            q = pixels[:, col, 0].astype(int) * 256 + pixels[:, col, 1]
            y = terrain.BASE_Y + terrain.HEIGHT_RANGE * (q / 65535)
            np.testing.assert_allclose(y, terrain.landscape(x, z),
                                       atol=terrain.HEIGHT_RANGE / 65535, rtol=0)

    def test_short_scale_relief(self):
        # A local second difference removes the broad mountain slope.
        # Check that the ~10 m samples carry shape above quantization
        # noise, with quieter relief along the path through the valley.
        z = np.arange(terrain.ORIGIN, -terrain.ORIGIN, terrain.PITCH)
        valley = np.std(np.diff(terrain.landscape(0, z), n=2))
        upland = np.std(np.diff(terrain.landscape(4500, z), n=2))
        self.assertGreater(upland, 0.8)
        self.assertGreater(upland, valley * 2)

    def test_river_crossings_and_dry_banks(self):
        z = np.arange(terrain.ORIGIN, -terrain.ORIGIN, terrain.PITCH)
        axis = terrain.channel(z)
        bed = terrain.landscape(axis, z, river_bed=True)
        self.assertTrue(np.all(bed < terrain.WATER_Y - 3))
        # A mask-only change would leave a dry trench or drowned sites.
        # Sample the G tile across the same channel, including both banks.
        mask = terrain.sample_tile(20, 20, False, river_bed=True)[..., 1]
        centres = (np.arange(terrain.MASK_RES) + 0.5) * terrain.BLOCK / terrain.MASK_RES
        y = terrain.landscape(centres[None, :], centres[:, None], river_bed=True)
        self.assertTrue(np.any(y < terrain.WATER_Y))
        self.assertTrue(np.any(mask > 0))
        self.assertTrue(np.all(mask[y < terrain.WATER_Y] == 0))
        # The dry generator and distant terrain stay identical.
        np.testing.assert_array_equal(terrain.landscape(5500, z),
                                      terrain.landscape(5500, z, river_bed=True))

    def test_mask_halo_uses_adjacent_tiles(self):
        # A height step at a tile boundary must veto invitations to place
        # a building even when its centre lies on perfectly flat ground.
        n = terrain.SAMPLES
        line = np.zeros(n, dtype=np.uint16)
        line[n // 2:] = 4000
        atlas = np.broadcast_to(line, (n, n))
        left = terrain.sample_tile(19, 20, False, atlas)[..., 1]
        right = terrain.sample_tile(20, 20, False, atlas)[..., 1]
        self.assertTrue(np.all(left[:, -10:] == 0))
        self.assertTrue(np.all(right[:, :10] == 0))
        self.assertTrue(np.all(left[:, :100] == 255))
        self.assertTrue(np.all(right[:, -100:] == 255))

    def test_placement_mask(self):
        mask = terrain.sample_tile(20, 20, False)
        self.assertEqual(mask.shape, (256, 256, 4))
        self.assertTrue(np.all(mask[..., 3] == 255))
        self.assertTrue(np.any(mask[..., 1] == 0))
        self.assertTrue(np.any(mask[..., 1] == 255))
        self.assertTrue(np.array_equal(mask, terrain.sample_tile(20, 20, False)))
        self.assertTrue(np.all(terrain.sample_tile(0, 0, False)[:, :25, 1] == 0))
