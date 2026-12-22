"""Asset-free checks for the optional Snow Island river authoring tools."""
import struct
import sys
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    import numpy as np
    import scipy.interpolate
    import scipy.spatial
    import island_waters as water
except ModuleNotFoundError as e:
    if e.name not in {"numpy", "scipy"}:
        raise
    water = None
finally:
    sys.path.pop(0)


@unittest.skipIf(water is None, "Install NumPy and SciPy for the optional island tools")
class IslandWaterTests(unittest.TestCase):
    def test_steep_water_exposes_ribs_but_keeps_an_open_chute(self):
        x = np.arange(0., 1200., 5.)[:, None]
        z = np.arange(-90., 91., 5.)[None, :]
        bed = np.maximum(-35., (abs(z)-85.)*.44) + 0*x
        flat = water.rapid_bed(x, z, x, z, 90., .02, bed)
        np.testing.assert_array_equal(flat, bed)
        rapids = water.rapid_bed(x, z, x, z, 90., .4, bed)
        self.assertTrue(np.all(rapids >= bed))
        np.testing.assert_array_equal(rapids[:, -2:], bed[:, -2:])
        self.assertTrue(np.all((rapids < -6.).sum(axis=1) >= 5))
        self.assertGreater(np.mean(rapids[bed < -8.] > 0.), .08)
        self.assertLess(np.mean(rapids[bed < -8.] > 0.), .5)

    def test_scour_follows_wet_sill_and_preserves_bank(self):
        # A local cut should survive crossing the centre tile seam and
        # leave high banks and voids in the ribbon untouched.
        z = np.full((400, 400), 220., dtype="f")
        stream = b"TRV1" + struct.pack("<Iff", 2, 1., 1.) + struct.pack(
            "<8f", -100., 220., 0., 1200., 650., 220., 0., 1200.)
        z[201, 201] = 228.
        old = z.copy()
        water.scour_chute(z, stream, (-350., -350.), (350., 350.), width=130., drop=3.)
        self.assertEqual(z[198, 198], 220.)
        self.assertEqual(z[201, 201], 228.)
        self.assertEqual(z[199, 199], 217.)
        self.assertEqual(z[200, 200], 217.)
        self.assertTrue(217. < z[200, 199] < 220.)
        self.assertTrue(np.all((old-z >= 0.) & (old-z <= 3.)))
        self.assertTrue(np.array_equal(z[:195], old[:195]))
        self.assertTrue(np.array_equal(z[205:], old[205:]))
        self.assertTrue(np.array_equal(z[:, :195], old[:, :195]))
        with self.assertRaises(ValueError):
            water.scour_chute(z, stream, (0., 0.), (0., 0.), width=4., drop=1.)

    def test_shelves_vary_without_moving_the_waterline(self):
        x = np.arange(-800., 1600., 8.)[:, None]
        edge = np.arange(-140., 100., 1.)[None, :]
        bank = water.bank_profile(x, -1100., edge, 125.)
        self.assertTrue(np.all(bank[:, :140] < 0))
        self.assertTrue(np.all(bank[:, 141:] > 0))
        self.assertTrue(np.all(bank[:, 140] == 0))
        self.assertGreater(np.ptp(bank[:, 146]), 2.)
        self.assertTrue(np.all(np.diff(bank, axis=1) >= -1.e-6))

    def test_lake_breakup_is_bounded_and_tile_independent(self):
        x = np.arange(-9100., -6000., 10.)[:, None]
        z = np.arange(-3700., -2420., 10.)[None, :]
        r = 635.
        reach = water.bank_radius(x, z, r)
        a = water.bank_radius(x[:100], z, r)
        b = water.bank_radius(x[100:], z, r)
        np.testing.assert_array_equal(np.vstack([a, b]), reach)
        # World-space rock relief stays inside the river mesh and stops
        # growing on the broad lake reaches. Remove only the main inlet.
        residual = reach-r*(1+.13*np.sin(x/107 + z/191))
        self.assertLess(np.abs(residual).max(), 50.)
        self.assertGreater(np.std(residual), 10.)
        self.assertLess(reach.max(), r*1.25+42.)
        self.assertLess(np.abs(np.diff(residual, axis=0)).max(), 10.)
        self.assertAlmostEqual(water.bank_radius(x[50, 0], z[0, 60], r), reach[50, 60], places=4)

    def test_surface_height_atlas(self):
        def segment(y0, y1, z):
            return (struct.pack("<Iff", 2, 1., 1.) +
                    struct.pack("<8f", 0., y0, z, 4., 8., y1, z, 4.))
        data = b"TRV1" + segment(50, 42, 3) + segment(38, 38, 9)
        grid = water.water_heights(data, 12, origin=(0, 0), span=12)
        level = grid * (5120./65535.) - 512
        self.assertEqual(grid.dtype, np.dtype("<u2"))
        for row in level[1:5]:
            np.testing.assert_allclose(row[:8], 49.5-np.arange(8), atol=.04)
        np.testing.assert_allclose(level[7:11, :8], 38, atol=.04)
        self.assertFalse(grid[5:7].any())
        self.assertFalse(grid[:, 8:].any())
        with self.assertRaises(ValueError):
            water.water_heights(data[:-3], 12)
        with self.assertRaises(ValueError):
            water.water_heights(b"TRV1" + segment(50, float("nan"), 3), 12)

    def test_root_samples_follow_triangle_edges_and_topmost_ribbon(self):
        def reach(z, h, drop):
            return struct.pack("<Iff8f", 2, 1., 1., 0., h, z, 2., 12., h-drop, z, 2.)
        data = b"TRV1" + reach(3, 54, 12) + reach(4, 49, 0)
        points = [[8., 2.001], [8., 1.999], [8., 3.5], [2., 3.5], [2., 4.5], [12.1, 3.]]
        np.testing.assert_allclose(water.water_at(data, points, 29.), [46., 29., 49., 52., 49., 29.])
        np.testing.assert_allclose(water.water_at(data, points, 60.), 60.)
        self.assertEqual(len(water.water_at(data, [], 29.)), 0)

    def test_outlet_breaches_the_western_saddle_only(self):
        points = water.channel(water.COURSES[0])[:, [0, 2, 1, 3]].astype("<f4")
        points[:, 3] = 2.*(1.25*points[:, 3] + 42.)
        stream = b"TRV1" + struct.pack("<Iff", len(points), 3.4, .57) + points.tobytes()
        bed = np.full((2048, 2048), 84., dtype="f")
        water.open_west_mouth(bed, stream, 29.)
        z, x = np.where(bed < 84.)
        centers = (np.column_stack([x, z]) + .5)*(40000./len(bed))-20000.
        level = water.water_at(stream, centers, -np.inf)
        self.assertTrue(np.all(np.isfinite(level)))
        self.assertTrue(np.all(np.linalg.norm(centers-[-10420., -1811.], axis=1) < 225.))
        saddle = np.linalg.norm(centers-[-10420., -1811.], axis=1) < 36.
        self.assertGreater(np.max(level[saddle] - bed[z[saddle], x[saddle]]), 4.)
        # The same operation may lower a high lip but must never fill a
        # channel which already carries deep water.
        bed.fill(0.)
        water.open_west_mouth(bed, stream, 29.)
        self.assertEqual(np.count_nonzero(bed), 0)

    def test_west_outlet_fits_the_ocean_banks(self):
        points = water.channel(water.COURSES[0])
        count = len(points)
        original = points[:, [0, 2, 1, 3]].astype("<f4")
        original[:, 3] = 2.*(1.25*original[:, 3] + 42.)
        stream = struct.pack("<Iff", count, 3.4, .57) + original.tobytes()
        data = b"TRV1" + stream + stream
        fitted = water.fit_west_outlet(data)
        self.assertEqual(fitted, water.fit_west_outlet(fitted))
        self.assertEqual(fitted[:16], data[:16])
        self.assertEqual(fitted[16+16*count:], stream)
        q = np.frombuffer(fitted, "<f4", 4*count, 16).reshape(-1, 4)
        np.testing.assert_array_equal(q[:, :3], original[:, :3])
        self.assertTrue(np.all(q[:, 3] <= original[:, 3]))
        self.assertTrue(np.all(q[q[:, 1] <= 31., 3] == 192.))
        np.testing.assert_array_equal(q[q[:, 1] >= 47.], original[q[:, 1] >= 47.])
        edges = water.ribbon_edges(q)
        delta = np.diff(q[:, ::2], axis=0)
        self.assertTrue(np.all((np.diff(edges, axis=0)*delta[:, None, :]).sum(axis=2) > 0.))

    def test_downstream_profiles_and_bank_miters(self):
        for points in water.COURSES:
            p = water.channel(points)
            drop = -np.diff(p[:, 2])
            self.assertTrue(np.all(drop >= 0))
            self.assertLess(p[-1, 2], 29)
            tangent = np.diff(p[:, :2], axis=0)
            length = np.linalg.norm(tangent, axis=1)
            self.assertGreater(length[drop == 0].sum(), 1500)
            self.assertGreater(p[:, 3].max(), 450)
            # Expand the exact shared miters used by WaterSettings::AddRiver.
            tangent /= length[:, None]
            normal = tangent[:, ::-1] * [1, -1]
            a = np.vstack((normal[0], normal))
            b = np.vstack((normal, normal[-1]))
            radius = p[:, 3] * 1.25 + 42
            offset = (a+b) * (radius / (1 + (a*b).sum(axis=1)))[:, None]
            for side in (-1, 1):
                bank = p[:, :2] + side * offset
                self.assertTrue(np.all((np.diff(bank, axis=0)*tangent).sum(axis=1) > 0))

    def test_cook_and_tree_exclusion(self):
        height = np.full((1024, 1024), 840, dtype="f")
        with TemporaryDirectory() as folder:
            clear, valley = water.carve(height, Path(folder))
            data = (Path(folder) / "rivers.bin").read_bytes()
        self.assertEqual(data[:4], b"TRV1")
        cursor = 4
        for points in water.COURSES:
            count, speed, foam = struct.unpack_from("<Iff", data, cursor)
            cursor += 12
            self.assertGreater(speed, 0)
            self.assertGreater(foam, 0)
            p = np.frombuffer(data, "<f4", count*4, cursor).reshape(-1, 4)
            cursor += count*16
            expected = water.channel(points)
            np.testing.assert_array_equal(p[:, :3], expected[:, [0, 2, 1]])
            x, y, z, width = p[np.argmax(p[:, 3])]
            i, j = int((z+20000)*.0256), int((x+20000)*.0256)
            self.assertLess(height[i, j], y - 20)
            self.assertEqual(clear[i, j], 1)
            self.assertEqual(valley[i, j], 1)
        self.assertEqual(cursor, len(data))
        # Rolling course between the summit and the north coast.
        self.assertTrue(np.all(height[153:390, 493:515] == 840))
        self.assertFalse(clear[153:390, 493:515].any())
