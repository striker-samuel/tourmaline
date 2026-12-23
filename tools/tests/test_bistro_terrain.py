"""Height, mask and flight contracts for the tiled Bistro scene."""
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
