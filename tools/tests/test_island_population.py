"""Asset-free regression tests for the island prototype and contact pipeline."""
import io
import json
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

TOOLS = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(TOOLS))
try:
    import cv2
    import numpy as np
    import island_bark as bark
    import island_canopy as canopy
    import island_camp as camp
    import island_crags as crags
    import island_erosion as erosion
    import island_scale as scale
    import island_materials
    import island_noise
    import island_drift
    import island_understory
    import island_population as island
    import island_dunes as dunes
    import island_meadows as meadows
    import island_rock as rock
    import island_rime as rime
    import island_skirts as skirts
    import island_shingle as shingle
    import island_roads as roads
    import island_wayside
    import island_trees
except ModuleNotFoundError as e:
    if e.name not in {"numpy", "cv2", "scipy"}:
        raise
    island = None
finally:
    sys.path.pop(0)


@unittest.skipIf(island is None, "Install NumPy, OpenCV and SciPy for the optional island tools")
class IslandPopulationTests(unittest.TestCase):
    @patch("island_import.subprocess.run")
    def test_island_geometry_reimport_matches_distant_lod_recipe(self, run):
        tools = Path("build")
        source = Path("content/models/Island/Island.gltf")
        island.import_geometry(tools, source)
        cmd, = run.call_args.args
        self.assertEqual(cmd[:2], [tools.resolve() / "Import", source.resolve()])
        self.assertEqual(cmd[cmd.index("--lod-ratios") + 1], "0.75,0.5,0.3,0.15,0.065,0.025")
        self.assertEqual(cmd[cmd.index("--lod-error") + 1], "0.045")
        self.assertIn("--force", cmd)
        self.assertTrue(run.call_args.kwargs["check"])

    @classmethod
    def setUpClass(cls):
        # Roads and tree generation load sibling tools lazily. A focused
        # run must not rely on other test modules importing them first.
        imports = patch.object(sys, "path", [str(TOOLS)] + sys.path)
        imports.start()
        cls.addClassCleanup(imports.stop)

    route = dict(origin=[0, 0, 0], lateral=[0, 0, 0], spacing=500, length=1000)

    def test_canopy_tests_mesh_faces_and_leaves_gaps_between_pillars(self):
        # The second face has the opposite winding. A degenerate face
        # and a buried ledge share the gap.
        v = np.array([[0, 3, 0], [1, 3, 0], [0, 3, 1],
                      [2, 1, 0], [2, 1, 1], [3, 1, 0],
                      [1, .2, 0], [2, .2, 0], [1, .2, 1]])
        tri = np.array([[0, 1, 2], [3, 4, 5], [2, 2, 2], [6, 7, 8]])
        xz = np.array([[0, .5], [2.4, .2], [1.4, .25], [2.2, .3], [0, 1.01]])
        bed = np.array([0., .4, 0., .8, 0.])
        result = canopy.RockGroups(v, tri).covers(xz, bed, np.zeros(3), np.eye(3))
        np.testing.assert_array_equal(result, [1, 1, 0, 0, 0])

    def test_canopy_clears_the_dominant_donor_instead_of_the_entire_patch(self):
        density = np.full((4, 4), 200, np.uint8)
        points = np.array([[-4600., -4500.]])
        roll = np.array([.59])
        canopy.lower_density(density, points, roll)
        cells, weights = canopy.taps(points, 4)
        x, z = cells[0].T
        value = density[z, x] @ weights[0]
        self.assertLessEqual(np.floor(value), roll[0]*255)
        self.assertEqual(np.count_nonzero(density != 200), 1)
        self.assertLess(density[1, 1], 200)
        prior = density.copy()
        canopy.lower_density(density, points, roll)
        np.testing.assert_array_equal(density, prior)

    def test_canopy_crosses_tile_borders_without_touching_ground_or_coverage(self):
        density = np.full((512, 512), 255, np.uint8)
        rgba = np.full((256, 256, 4), [63, 255, 74, 99], np.uint8)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for i in range(2):
                for j in range(2):
                    cv2.imwrite(str(root / f"m_{i:02}_{j:02}.png"), rgba)
            self.assertEqual(canopy.apply(root, density, np.array([[0., 0., 0.]])), 4)
            for file in root.glob("m_*.png"):
                out = cv2.imread(str(file), -1)
                np.testing.assert_array_equal(out[:, :, [0, 2, 3]], rgba[:, :, [0, 2, 3]])
                self.assertEqual(np.count_nonzero(out[:, :, 1] != 255), 1)
            self.assertTrue((density == 255).all())

    def test_canopy_uses_final_tilt_scale_and_origin(self):
        clearance = canopy.CanopyClearance()
        shape = (np.array([[0., 0., 0.], [1., 0., 0.], [0., 0., 1.]]), np.array([0, 1, 2]))
        node = dict(name="ridge_01", mesh=1, scale=[4., 1., 2.],
                    translation=[10., 2., 20.], rotation=[0., 1., 0., 0.])
        clearance.add(node, shape)
        node["mesh"] = 2  # A wet material variant still uses the original geometry.
        rows = np.array([[9., 19., .2], [7., 18.5, .2], [10., 20.1, .2]], dtype="<f4")
        with patch.object(canopy.subprocess, "run") as query:
            query.return_value.stdout = rows.tobytes()
            result = clearance.blocked(Path("tools"), np.full((4, 4), 255, np.uint8),
                                       lambda p: np.zeros(len(p)))
        np.testing.assert_array_equal(result, rows[:1])

    def test_cliff_relief_preserves_shear_without_quantising_the_slope(self):
        points = np.random.default_rng(42).uniform(-1., 1., (7, 5)).astype("f")
        for strike in (0, -3, 5):
            out = island_noise.periodic_cubic(points, 512, strike)
            # Every sixteenth texel has an exact coordinate in the
            # 32-step reference kernel, including the negative wrap.
            v, u = np.indices((32, 32), dtype="f") / 32
            tiled = np.vstack((np.roll(points, -strike, axis=1), points,
                               np.roll(points, strike, axis=1)))
            reference = cv2.remap(tiled, u*5 + strike*v, v*7 + 7, cv2.INTER_CUBIC,
                                  borderMode=cv2.BORDER_WRAP)
            np.testing.assert_allclose(out[::16, ::16], reference, atol=1e-6)
            # Coarse interpolation plates would create flat spots and
            # spikes in the derivative, including along the sheet seam.
            for axis in (0, 1):
                change = out - np.roll(out, 1, axis)
                self.assertLess(float(np.mean(change == 0)), .001)
                self.assertLess(float(np.std(change-np.roll(change, 1, axis))),
                                .12*float(np.std(change)))

    def test_cliff_joint_sheet_preserves_scale_and_normal_length(self):
        n = 256
        white = np.ones((n, n), dtype="f")
        rgb = np.ones((n, n, 3), dtype="f")
        normals = rgb * np.array([1., 0., 0.], dtype="f")
        rock, detail, rough, cavity = crags.jointed_surface(.48*rgb, normals, .7*white, white)
        self.assertEqual(rock.shape, rgb.shape)
        np.testing.assert_allclose(np.linalg.norm(detail, axis=2), 1., atol=1e-5)
        self.assertGreater(float(detail[:, :, 2].std()), .1)
        self.assertGreater(float(rock.std()), .075)
        # The gradient across upright mineral seams exceeds the one
        # along them, even as the fine chips break up at smaller mips.
        self.assertGreater(np.diff(rock, axis=1).std(), 1.2*np.diff(rock, axis=0).std())
        self.assertTrue(np.all(detail[:, :, 0] > 0.))
        self.assertTrue(np.all((rough >= .35) & (rough <= .97)))
        self.assertTrue(np.all((cavity >= 0.) & (cavity <= 1.)))
        self.assertLess(float(cavity.min()), .4)
        # One dark quadrant in every metre of the source must reappear
        # at the same physical pitch even on a larger sheet.
        rgb[:n//2, :n//2] = 0.
        tiled = crags.jointed_surface(rgb, normals, .7*white, white)[0]
        pitch = n // crags.JOINT_PERIOD
        self.assertTrue(np.all(tiled[::pitch, ::pitch] == 0.))
        self.assertTrue(np.all(tiled[pitch//2::pitch, pitch//2::pitch] > 0.))
        with self.assertRaisesRegex(ValueError, "multiple"):
            crags.jointed_surface(rgb, normals, white, white[:-1, :-1])

    def test_scarp_mesh_intersects_eroded_slope(self):
        def ground(xz):
            return 774. + 1.15*xz[:, 0] + np.sin(.23*xz[:, 1])

        yaw = np.pi/2
        origin = (0., 774., 0.)
        scale = 134.
        pos, normal, uv, faces, tint = crags.spur(origin, yaw, scale, 1.35, ground)
        xyz = pos[:, [2, 0]]*[1., -1.]
        rise = pos[:, 1] + origin[1] - ground(xyz)
        edge = (abs(pos[:, 0]) >= .499*scale) | (abs(pos[:, 2]) >= .444*scale)
        self.assertTrue(np.all(rise[edge] < -4.))
        self.assertGreater(float(rise.max()), 30.)
        self.assertGreater(len(np.flatnonzero(rise > 0.)), 100)
        self.assertTrue(np.isfinite(uv).all() and np.isfinite(tint).all())
        self.assertTrue(np.all((tint >= 0.) & (tint <= 1.)))
        self.assertTrue(np.all(normal[:, 1] > 0.))
        np.testing.assert_allclose(np.linalg.norm(normal, axis=1), 1., atol=1e-5)
        p, q, r = pos[faces].transpose(1, 0, 2)
        self.assertTrue(np.all(np.cross(q-p, r-p)[:, 1] > 0.))
        rim = skirts.intersection(pos/scale, faces, rise)
        self.assertIsNotNone(rim)
        self.assertGreater(np.ptp(rim[:, 0])*scale, 60.)
        section, _, transform = skirts.placed_section(pos/scale, faces, origin, yaw, scale, 1., ground)
        np.testing.assert_allclose(section, rim, atol=1e-6)
        np.testing.assert_allclose(section @ transform, rim[:, ::-1]*[1., -1.], atol=1e-6)

    def test_headland_beds_form_a_broad_buried_contact(self):
        def ground(xz):
            return 82. + 1.21*xz[:, 0] + np.sin(.23*xz[:, 1])

        for width in (21., 78., 132.):
            pos, normals, uv, faces, tint = crags.headland((0., 82., 0.), np.pi/2, width, 1.36, ground)
            height = pos[:, 1] + 82. - ground(pos[:, [2, 0]]*[1., -1.])
            edge = (abs(pos[:, 0]) >= .919*width) | (abs(pos[:, 2]) >= .519*width)
            self.assertTrue(np.all(height[edge] < -1.))
            self.assertGreater(float(height.max()), .11*width)
            self.assertGreater(np.ptp(pos[height > 0., 0]), 1.19*width)
            self.assertTrue(np.isfinite(uv).all() and np.isfinite(tint).all())
            self.assertTrue(np.all((tint >= 0.) & (tint <= 1.)))
            self.assertTrue(np.all(normals[:, 1] > 0.))
            np.testing.assert_allclose(np.linalg.norm(normals, axis=1), 1., atol=1e-5)
            p, q, r = pos[faces].transpose(1, 0, 2)
            self.assertTrue(np.all(np.cross(q-p, r-p)[:, 1] > 0.))

            # All visible faces must keep the same UV orientation. A
            # folded chart reverses tangent-space relief on steep ribs.
            a, b, c = uv[faces].transpose(1, 0, 2)
            uv_area = np.linalg.det(np.stack([b-a, c-a], axis=2))
            self.assertTrue(np.all(uv_area[height[faces].max(axis=1) > 0.] > 0.))

    def test_headland_chart_follows_uneven_uphill_travel(self):
        def bed(xz):
            x, z = xz.T
            return 120. + (1.4 + .56*np.sin(z/46.))*x + 4.*np.sin(z/17.)

        pos, _, uv, tri, _ = crags.headland((0., 120., 0.), np.pi/2, 132., 1.48, bed, sea=29.)
        a, b, c = uv[tri].transpose(1, 0, 2)
        p, q, r = pos[tri].transpose(1, 0, 2)
        chart = np.stack((b-a, c-a), axis=1)
        self.assertTrue(np.all(np.linalg.det(chart) > 0.))
        # Measure the ratio of long to short axes of a round texel on
        # exposed triangles. The full-width average distorts over 12%.
        world = np.stack((q-p, r-p), axis=1)
        axes = np.linalg.svd(np.linalg.inv(chart) @ world, compute_uv=False)
        clearance = pos[:, 1]+120.-bed(pos[:, [2, 0]]*[1., -1.])
        exposed = clearance[tri].mean(axis=1) > 0.
        self.assertLess(np.mean(axes[exposed, 0] > 4.*axes[exposed, 1]), .10)

    def test_headland_bench_erosion_tracks_sea_and_retains_joint_detail(self):
        def wall(p):
            return 82. + 1.07*p[:, 0] + np.sin(.23*p[:, 1])

        # Move the entire coast by a non-integral bed pitch. The same
        # ledges should survive the move relative to the water line.
        origin = (0., 82., 0.)
        local = crags.headland(origin, np.pi/2., 78., 1.36, wall, sea=29.)
        lifted = crags.headland((0., 119., 0.), np.pi/2., 78., 1.36,
                                lambda p: wall(p)+37., sea=66.)
        np.testing.assert_allclose(local[0], lifted[0], atol=1e-8)
        np.testing.assert_allclose(local[4], lifted[4], atol=1e-6)
        positions, _, _, faces, _ = local
        # No collapsed or near-zero-area slivers on a steep face.
        a, b, c = positions[faces].transpose(1, 0, 2)
        edges = ((b-a)**2 + (c-b)**2 + (a-c)**2).sum(axis=1)
        shape = 2*np.sqrt(3)*np.linalg.norm(np.cross(b-a,c-a), axis=1)/edges
        self.assertGreater(float(np.quantile(shape, .01)), .2)

        # A long split keeps the same flanks across successive beds.
        # Compare transverse gradients 8 rows apart on the exposed wall,
        # subtracting the underlying hillside from both sections.
        n = int(np.sqrt(len(faces)//2)) + 1
        grid = positions[:n*n]
        rock = (grid[:, 1]+82.-wall(grid[:, [2, 0]]*[1., -1.])).reshape(n, n)
        gradient = np.diff(rock, axis=1)
        high = np.minimum(rock[:, 1:], rock[:, :-1]) > 4.
        mask = high[:-8] & high[8:]
        self.assertGreater(np.corrcoef(gradient[:-8][mask], gradient[8:][mask])[0, 1], .75)

    def test_headland_cover_uses_both_diagonals_and_the_highest_bed(self):
        def ground(xz):
            return 65. + .8*xz[:, 0] + np.sin(.23*xz[:, 1])

        cover = crags.HeadlandCover()
        yaw = -.74
        origin = np.array([4., 65., 12.])
        mesh = crags.headland(origin, yaw, 51., 1.41, ground)
        pos, _, _, faces, _ = mesh
        cover.add(origin, yaw, pos, faces)
        # Compare actual triangle interiors, including split corners.
        center = pos[faces].mean(axis=1)
        c, s = np.cos(yaw), np.sin(yaw)
        xz = center[:, ::2] @ np.array([[c, -s], [s, c]]) + origin[::2]
        np.testing.assert_allclose(cover.height_at(xz), center[:, 1]+65., atol=1e-6)
        self.assertTrue(np.isneginf(cover.height_at(np.array([[1000., 800.]]))[0]))
        cover.add(origin + [0., 6., 0.], yaw, pos, faces)
        np.testing.assert_allclose(cover.height_at(xz), center[:, 1]+71., atol=1e-6)
        floor = cover.height_at(origin[None, ::2])[0]
        anchor = [4., floor-1., 12.]
        stone = np.array([[-.1, 0., 0.], [.1, 0., 0.], [0., .6, 0.]])
        self.assertTrue(cover.buried(stone, anchor, [1., 1., 1.], [0., 0., 0., 1.]))
        self.assertFalse(cover.buried(stone, anchor, [1., 2., 1.], [0., 0., 0., 1.]))

    def test_beach_block_crest_must_clear_the_rim_and_terrain_together(self):
        cover = crags.HeadlandCover()
        # One vertex clears the rock and the other clears the ground.
        # Neither clears both after seating the open rim on the slope.
        pos = np.array([[-1., 1., -1.], [1., 1., -1.], [-1., 1., 1.], [1., 1., 1.]])
        cover.add((0., 0., 0.), 0., pos, np.array([[0, 2, 1], [1, 2, 3]]))
        stone = np.array([[0., .63, 0.], [1.01, .13, 0.]])
        def hidden(x):
            return cover.buried(stone, (x, 0., 0.), (1., 1., 1.), (0., 0., 0., 1.),
                                bed_sample=lambda p: np.zeros(len(p)))
        self.assertTrue(hidden(0.))
        self.assertFalse(hidden(15.))
        stone[1, 1] = .15
        self.assertFalse(hidden(0.))

    def test_scree_follows_the_cliff_contact_and_leaves_open_sand(self):
        height = np.full((256, 256), 31., dtype="f")
        cover = crags.HeadlandCover()
        grid = np.array([[-.1, 0., -.1], [-.1, 0., .1], [.1, 0., 0.]])
        def place(route=self.route):
            bars = shingle.Shingle()
            bars.fans = [(grid, None)]
            dunes.cliff_scree(cover, bars, height, route, 0., 29.)
            return bars.instances

        with patch.object(sys, "path", [str(TOOLS)]+sys.path):
            self.assertFalse(place())
            origin = (3000., 31., -340.)
            pos, _, _, faces, _ = crags.headland(
                origin, -.2, 60., 1.15, lambda p: np.full(len(p), 31.))
            cover.add(origin, -.2, pos, faces)
            bars = place()
            self.assertGreater(len(bars), 5)
            json.dumps(bars, allow_nan=False)  # glTF transforms must be JSON numbers.
            self.assertEqual(len(bars), len(set(b[1] for b in bars)))
            centers = np.array([b[2] for b in bars])
            self.assertTrue((cover.height_at(centers[:, ::2]) < centers[:, 1]+.01).all())
            cover.add(origin, -.2, pos, faces)
            self.assertEqual(place(), bars)
            self.assertFalse(place(route=dict(self.route, lateral=[3000.]*3)))

    def test_scanned_sand_keeps_scale_and_mean_wind_relief(self):
        size = 128
        tile = np.full((size, size), 130, dtype="u1")
        color = np.broadcast_to(np.array([161, 130, 94], dtype="u1"), tile.shape+(3,))
        normal = np.full((*tile.shape, 2), 128, dtype="u1")
        inputs = color, normal, tile, tile+60, tile+75
        root = Path("sand")

        def maps(folder, width, repeat):
            rng = np.random.default_rng(repeat)
            jitter = rng.uniform(-12., 12., tile.shape).astype("f")
            return (color + jitter[..., None], normal + jitter[..., None],
                    tile + jitter, tile - jitter, tile + jitter)
        with patch.object(sys, "path", [str(TOOLS)]+sys.path), \
                patch.object(island_materials, "turf_layer", side_effect=maps) as sample:
            baked = island_materials.sand_minerals(root, *inputs)
            self.assertEqual([x.args for x in sample.call_args_list],
                             [(root/"crest", size, 4), (root/"lag", size, 3), (root/"fines", size, 13)])
            for old, new, again in zip(inputs, baked, island_materials.sand_minerals(root, *inputs)):
                np.testing.assert_array_equal(new, again)
                self.assertEqual(new.dtype, np.uint8)
                self.assertEqual(new.shape, old.shape)
                self.assertGreater(float(new.astype(float).std(axis=(0, 1)).min()), 1.)
            self.assertLess(abs(float(baked[2].mean())-130.), 1.)
            self.assertLess(float(np.max(np.linalg.norm(baked[1].astype(float)-127.5, axis=2))), 121.)

    def test_strand_spacing_prefers_wider_rocks_without_erasing_neighbors(self):
        sites = np.array([[0., 0.], [.9, 0.], [1.8, 0.], [20., 4.], [20., 4.]])
        sizes = np.array([2.2, 2., 2., .55, .55])
        self.assertEqual(dunes.separated_sites(sites, sizes, .5).tolist(),
                         [True, False, True, True, False])
        self.assertEqual(dunes.separated_sites(sites[::-1], sizes[::-1], .5).tolist(),
                         [True, False, True, False, True])
        self.assertEqual(dunes.separated_sites(sites[:0], sizes[:0], .5).size, 0)

    def test_wave_cut_blocks_stay_at_exposed_toes_and_off_the_run(self):
        height = np.full((256, 256), 31., dtype="f")
        cover = crags.HeadlandCover()

        def place(route=self.route, bed=height):
            return list(dunes.cliff_debris(cover, bed, route, 0., 29.))

        with patch.object(sys, "path", [str(TOOLS)]+sys.path):
            self.assertFalse(place())
            origin = (3000., 31., -340.)
            pos, _, _, faces, _ = crags.headland(
                origin, -.2, 60., 1.15, lambda p: np.full(len(p), 31.))
            cover.add(origin, -.2, pos, faces)
            rows = place()
            self.assertGreater(len(rows), 20)
            points = np.array([s[1:] for s in rows])
            self.assertTrue(all(s[0] == "beachblock" for s in rows))
            self.assertTrue(dunes.separated_sites(points[:, [0, 2]], points[:, 4], .49).all())
            self.assertTrue((cover.height_at(points[:, [0, 2]]) < points[:, 1]+.08).all())
            self.assertTrue(np.all((points[:, 4] >= .55) & (points[:, 4] <= 3.9)))
            cover.add(origin, -.2, pos, faces)
            self.assertEqual(place(), rows)
            self.assertFalse(place(route=dict(self.route, lateral=[3000.]*3)))
            self.assertFalse(place(bed=height-12.))
            self.assertFalse(place(bed=height+24.))
            stones = [("a", "granite", 2.), ("b", "Aset_rock_volcanic_X", 2.)]
            picks = dunes.beach_variants(rows, np.zeros_like(height), 29., (stones, [], []))
            self.assertEqual(len(picks), len(rows))
            self.assertTrue(all(v[0][1] == "b" for v in picks.values()))

    def test_clear_air_follows_lake_sections_only(self):
        from island_waters import COURSES, lake_air
        zones = lake_air()
        self.assertEqual(len(zones), 9)
        self.assertEqual({row["center"][1] for row in zones}, {494, 386, 358})
        self.assertEqual(lake_air([COURSES[0][:5]]), [])
        for row in zones:
            self.assertTrue(all(radius > 0. for radius in row["radii"]))
            self.assertTrue(0. < row["aerialScale"] < row["fogScale"] < 1.)

    def test_scarps_follow_grade_and_leave_gaps(self):
        # A steep artificial wall pointing east, with a second outlet to
        # the north. Every spur should be stable on its own.
        x = (np.arange(512, dtype="f")+.5)*(40000./512.)-20000.
        height = np.broadcast_to(850. + 1.17*(x-3000.), (512, 512))
        water = np.zeros_like(height)
        anchors = [(3000., 0., 90., 1.2), (3000., -750., 90., 1.2)]
        with patch.object(sys, "path", [str(TOOLS)]+sys.path):
            def sites(h, w, a=anchors, route=self.route):
                return list(island.lake_scarps(h, w, route, anchors=a))
            rows = sites(height, water)
            self.assertEqual(len(rows), 10)
            json.dumps(rows)
            self.assertEqual(rows[5:], sites(height, water, anchors[1:]))
            self.assertTrue(all(abs(s[4]-np.pi/2)<.28 for s in rows))
            self.assertTrue(all(rows[i][1] < rows[0][1] for i in [2, 3, 4]))
            self.assertFalse(sites(height*0.+840., water))
            self.assertFalse(sites(height, water+20000.))
            self.assertFalse(sites(height, water, route=dict(self.route, lateral=[3000.]*3)))
            stem = ("wood", 3002., 850., 1., 0., 1., 1.)
            self.assertEqual(list(island.clear_rock_footprints([stem, *rows])), rows)

    def test_windward_headlands_face_the_sea_and_keep_runout_clear(self):
        x = (np.arange(512, dtype="f")+.5)*(40000./512.)-20000.
        height = np.broadcast_to(96. + .85*(x-3000.), (512, 512))
        ocean = dunes.exterior_sea(height, 29.)
        anchors = [(3000., 0., 105., 1.2), (3000., -750., 90., 1.2)]

        def sites(bed=height, water=ocean, a=anchors, route=self.route):
            return list(dunes.headland_sites(bed, water, route, .0, 29., anchors=a))

        with patch.object(sys, "path", [str(TOOLS)]+sys.path):
            rows = sites()
            self.assertEqual(len(rows), 8)
            self.assertEqual(rows[1::2], sites(a=anchors[1:]))
            self.assertTrue(all(abs(s[4]-np.pi/2)<.33 for s in rows))
            self.assertTrue(all(s[2] > 29. and s[1] < 3000. for s in rows[2:]))
            self.assertFalse(sites(water=np.zeros_like(ocean)))
            self.assertFalse(sites(bed=np.full_like(height, 60.)))
            self.assertFalse(sites(bed=height-100.))
            self.assertFalse(sites(route=dict(self.route, lateral=[3000.]*3)))
            self.assertFalse(sites(a=[]))

    def test_scoured_dune_outcrops_need_open_sand_across_their_shoulders(self):
        x = (np.arange(512, dtype="f")+.5)*(40000./512.)-20000.
        height = np.broadcast_to(78. + .43*(x-3000.), (512, 512))
        grass = np.zeros_like(height, dtype='u1')
        sand = np.full_like(grass, 255)
        anchors = [(3000., 0., 120., 1.4), (3000., -750., 95., 1.23)]

        def sites(bed=height, a=anchors, route=self.route):
            return list(dunes.dune_beds(bed, sand, grass, route, .0, 29., anchors=a))

        with patch.object(sys, "path", [str(TOOLS)]+sys.path):
            rows = sites()
            self.assertEqual(len(rows), 2)
            self.assertEqual(rows[1:], sites(a=anchors[1:]))
            self.assertTrue(all(s[0] == "headland" and abs(s[4]-np.pi/2)<.01 for s in rows))
            json.dumps(rows)
            self.assertFalse(sites(bed=height-60.))
            self.assertFalse(sites(bed=np.full_like(height, 65.)))
            self.assertFalse(sites(route=dict(self.route, lateral=[3000.]*3)))
            self.assertFalse(sites(a=[]))
            # The centre remains dry and clear. The exposed lip crosses
            # a canopy cell or a wet strip. Only the other site may stay.
            grass[257:] = 255
            self.assertEqual(sites(), rows[1:])
            grass.fill(0)
            sand[257:] = 0
            self.assertEqual(sites(), rows[1:])

    def test_erosion_transfers_gullies_and_protects_corridors(self):
        z, x = np.indices((384, 384), dtype="f")
        height = 28.+x*1.6+.5*z
        height[:32] = 29.
        protected = np.zeros_like(height)
        protected[124:137] = 1.
        route = dict(origin=[0., 0., 1000.], lateral=[0., 0.], spacing=2000., length=2000.)
        with tempfile.TemporaryDirectory() as work, patch.object(sys, "path", [str(TOOLS)]+sys.path):
            seed, result = [Path(work)/name for name in ("seed.png", "result.png")]
            erosion.export_seed(seed, height)
            erosion.export_seed(result, height-36.+21.*np.sin(x/6.)*np.cos(z/11.))
            original = height.copy()
            delta = erosion.transfer(height, seed, result, protected, route, 29.,
                                     region=(0., 0., 1600.), span=3840.)
            np.testing.assert_equal(height, original+delta)
            self.assertLess(float(delta.min()), -2.)
            self.assertGreater(float(delta.max()), 2.)
            self.assertLessEqual(np.abs(delta).max(), 14.)
            self.assertEqual(np.abs(delta[123:138]).max(), 0.)
            self.assertEqual(np.abs(delta[110:270, 183:203]).max(), 0.)
            self.assertEqual(np.abs(delta[np.hypot(x-191.5, z-191.5) > 160.]).max(), 0.)
            self.assertEqual(np.abs(delta[:32]).max(), 0.)
            with self.assertRaisesRegex(ValueError, "seed differs"):
                erosion.transfer(height, seed, result, protected, route, 29.)
            erosion.export_seed(result, original[:, ::-1])
            with self.assertRaisesRegex(ValueError, "extent"):
                erosion.transfer(original, seed, result, protected, route, 29.)
            cv2.imwrite(str(result), np.zeros_like(original, dtype="u1"))
            with self.assertRaisesRegex(ValueError, "16-bit"):
                erosion.transfer(original, seed, result, protected, route, 29.)

    def test_erosion_regions_share_one_feather_and_never_repeat_the_cut(self):
        z, x = np.indices((384, 384), dtype="f")
        terrain = 150.+x+.6*z
        route = dict(origin=[5000., 0., 1000.], lateral=[0., 0.], spacing=2000., length=2000.)
        with tempfile.TemporaryDirectory() as work, patch.object(sys, "path", [str(TOOLS)]+sys.path):
            seed, result = [Path(work)/name for name in ("seed.png", "result.png")]
            erosion.export_seed(seed, terrain)
            erosion.export_seed(result, terrain+14.*np.sin(x/6.)*np.cos(z/11.))

            def cut(region):
                return erosion.transfer(terrain.copy(), seed, result, None, route, 29.,
                                        region=region, span=3840.)

            a, b = (-460., 0., 510.), (460., 0., 510.)
            merged = cut([a, b])
            np.testing.assert_array_equal(merged, cut([b, a, b]))
            np.testing.assert_array_equal(cut(a), cut([a]))
            self.assertGreater(float(np.max(abs(merged[:, :180]))), 1.)
            self.assertGreater(float(np.max(abs(merged[:, 204:]))), 1.)
            # The centre lies near both circular edges but deep inside the union.
            np.testing.assert_array_equal(merged[190:194, 190:194], cut(None)[190:194, 190:194])
            self.assertEqual(float(np.max(abs(merged[:130]))), 0.)
            np.testing.assert_array_equal(cut([(3500., 400., 10.)]), np.zeros_like(terrain))
            for bad in ([], (4., 1.), [a, (0., np.nan, 40.)], [a, (0., 0., -1.)]):
                with self.assertRaisesRegex(ValueError, "erosion region"):
                    cut(bad)

    def test_dry_root_filter_keeps_wet_stones_and_checks_each_plant(self):
        import struct
        ribbon = b"TRV1" + struct.pack("<Iff8f", 2, 1., 1., 0., 56., 1., 2., 10., 46., 1., 2.)
        sites = [(k, x, 98., 1., 0., 1., 1.) for k,x in
                 (("fern", 2.), ("cobble", 2.), ("grass", 6.), ("rush", 6.24), ("grass", 9.))]
        with patch.object(sys, "path", [str(TOOLS)]+sys.path):
            out = island.dry_roots(sites, np.full((32,32), 50., dtype="f"), ribbon, 0., 29.)
        self.assertEqual(out, [sites[1], sites[3], sites[4]])

    def test_reference_card_height_pose_and_silhouette(self):
        mask = scale.silhouette()
        self.assertTrue(np.all(mask.max(axis=1) >= 128))
        self.assertEqual(mask[-1, mask.shape[1]//2], 0)
        self.assertEqual(mask[:, [0, -1]].max(), 0)
        self.assertEqual(scale.HEIGHT, 1.78)
        self.assertEqual(scale.WIDTH/scale.HEIGHT, mask.shape[1]/mask.shape[0])
        record = {"footXZ": [5., 8.], "cameraXZ": [10., 8.]}
        (p, angle), = scale.placements([record], lambda xz: .1*xz[:, 1]+39.2)
        self.assertAlmostEqual(angle, np.pi/2.)
        np.testing.assert_allclose(p, [5., 40., 8.])
        (p, angle), = scale.placements([record], lambda xz: .3*xz[:, 0]+.26*xz[:, 1])
        np.testing.assert_allclose(p, [5., 3.58, 8.])
        self.assertAlmostEqual(angle, np.radians(75.))
        for rows in ([], [dict(record, footXZ=[10., 8.])], [dict(record, cameraXZ=[np.nan, 0.])],
                     [dict(record, footXZ=[-20001., 0.])], [{}]):
            with self.assertRaises(ValueError):
                scale.placements(rows, lambda xz: np.zeros(len(xz)))
        with self.assertRaisesRegex(ValueError, "flatter"):
            scale.placements([record], lambda xz: xz[:, 1])

    def test_reference_card_on_a_finished_floor(self):
        record = {"footXZ": [5., 8.], "cameraXZ": [10., 8.], "footY": 35.32}
        p, q = scale.placements(
            [dict(record, footY=np.float64(35.32)), {"footXZ": [4., 7.], "cameraXZ": [4., 12.]}],
            lambda xz: np.full(len(xz), 31.))
        np.testing.assert_allclose(p[0], [5., 35.32, 8.])
        self.assertAlmostEqual(p[1], np.pi/2.)
        np.testing.assert_allclose(q[0], [4., 31., 7.])
        for bad in (None, True, "15", np.nan, np.inf):
            with self.assertRaisesRegex(ValueError, "footY"):
                scale.placements([dict(record, footY=bad)], None)
        with tempfile.TemporaryDirectory() as folder, patch.object(sys, "path", [str(TOOLS)]+sys.path):
            out = Path(folder)
            with patch.object(scale.subprocess, "run"):
                scale.stage(out, out, [record], [])
            model = out/"content/models/ScaleReference/ScaleReference.gltf"
            doc = json.loads(model.read_text(encoding="utf-8"))
            self.assertAlmostEqual(doc["nodes"][0]["translation"][1], 35.32)

    def test_reference_card_exports_as_unlit_and_shadow_free(self):
        with tempfile.TemporaryDirectory() as folder, patch.object(sys, "path", [str(TOOLS)]+sys.path):
            out = Path(folder)
            (out/"terrain").mkdir()
            (out/"terrain/world.effects").write_text("{}", encoding="utf-8")
            lines = []
            with patch("forest_descent.load_height", return_value=np.full((64,64), 100., dtype="f")), \
                    patch.object(scale.subprocess, "run"):
                scale.stage(out, out, [{"footXZ": [5., 8.], "cameraXZ": [10., 8.]}], lines)
            self.assertEqual(len(lines), 1)
            model = out/"content/models/ScaleReference/ScaleReference.gltf"
            doc = json.loads(model.read_text(encoding="utf-8"))
            mat, = doc["materials"]
            self.assertEqual(mat["alphaMode"], "MASK")
            self.assertIn("KHR_materials_unlit", mat["extensions"])
            self.assertFalse(mat["extensions"]["SMVK_materials_shadows"]["castShadow"])
            self.assertFalse(mat["extensions"]["SMVK_materials_contactShadows"]["receive"])
            pos = doc["accessors"][doc["meshes"][0]["primitives"][0]["attributes"]["POSITION"]]
            self.assertAlmostEqual(pos["max"][1]-pos["min"][1], 1.78)
            self.assertEqual(pos["count"], 4)
            self.assertAlmostEqual(doc["nodes"][0]["translation"][1], 100.)
            rgba = cv2.imread(str(model.with_name("Human.png")), cv2.IMREAD_UNCHANGED)
            np.testing.assert_equal(rgba[:, :, 3], scale.silhouette())
            np.testing.assert_equal(rgba[312, 256], [0, 0, 0, 255])

    def test_camp_requires_an_explicit_large_clearing(self):
        points = [[-16, 20, 0], [0, 20, 0], [16, 20, 0]]
        route = [dict(width=5, points=points)]
        pad = dict(center=[0, 20, 0], radius=9.5)
        self.assertEqual(roads.Roads(route, [pad]).camps, [])
        for radius, heading in [(9., 53), (9.5, np.inf), (12., np.nan)]:
            with self.assertRaisesRegex(ValueError, "camp"):
                roads.Roads(route, [dict(pad, radius=radius, campYawDeg=heading)])
        built = roads.Roads(route, [dict(pad, campYawDeg=-123.)])
        self.assertEqual(len(built.pads), 1)
        self.assertAlmostEqual(built.camps[0][1], np.deg2rad(-123.))

    def test_rest_stop_faces_the_outlook_with_clear_walking_space(self):
        track = dict(width=3., points=[[0, 40, -30], [0, 40, 0]])
        pad = dict(center=[0, 40, 0], radius=3.8, view=[-16., 45.])
        self.assertFalse(roads.Roads([track], [pad]).rests)
        pad["restStop"] = True
        center, yaw = roads.Roads([track], [pad]).rests[0]
        np.testing.assert_allclose(camp.axes(yaw)[2, ::2], camp.unit(np.asarray(pad["view"])))
        for v in (dict(radius=3.), dict(campYawDeg=2.), dict(restStop="false")):
            with self.assertRaisesRegex(ValueError, "rest stop"):
                roads.Roads([track], [dict(pad, **v)])
        site = camp.Site(lambda x, z: .012*x-.019*z)
        site.rest_stop()
        for key, p, n, uv, tri in site.batches():
            self.assertTrue(np.isfinite(uv).all())
            self.assertLess(np.linalg.norm(p[:, ::2], axis=1).max(), 3.8, key)
            self.assertGreater(np.abs(p[:, 0]).min(), 1., key)
            np.testing.assert_allclose(np.linalg.norm(n, axis=1), 1.)
            a, b, c = p[tri].transpose(1, 0, 2)
            self.assertTrue((np.sum(np.cross(b-a, c-a)*n[tri].mean(axis=1), axis=1) > 0).all(), key)

    def test_camp_contacts_sample_rotated_terrain(self):
        center = np.array([45., 32., 121.])
        yaw = np.deg2rad(-123.)

        def plane(h, xz, bumps, sea):
            q = xz.reshape(-1, 2)-center[::2]
            return center[1] + .17*q[:, 0]-.08*q[:, 1]

        with patch.object(camp, "near_ground", side_effect=plane):
            sample = camp.ground_sampler(None, center, yaw, .48, 29.)
        x, z = np.array([-4.72, .6, 6.29]), np.array([-.68, -.42, .67])
        expected = np.stack((x, z), 1)@camp.axes(yaw)[::2, ::2]@[.17, -.08]
        np.testing.assert_allclose(sample(x, z), expected, atol=1e-8)

    def test_camp_winding_footprint_and_travelled_lane(self):
        def generate():
            site = camp.Site(lambda x, z: .025*x-.03*z)
            site.build()
            return list(site.batches())

        batches = generate()
        self.assertGreater(len(batches), 1)
        for (key, p, n, uv, tri), again in zip(batches, generate()):
            self.assertEqual(key, again[0])
            np.testing.assert_equal(p, again[1])
            self.assertTrue(np.isfinite(uv).all())
            self.assertEqual(len(uv), len(p))
            self.assertLess(np.linalg.norm(p[:, ::2], axis=1).max(), 9.5)
            # No triangle crosses the central 3.6 m of the trail.
            self.assertTrue(np.all((p[tri, 0].min(axis=1) > 1.8) | (p[tri, 0].max(axis=1) < -1.8)), key)
            np.testing.assert_allclose(np.linalg.norm(n, axis=1), 1.)
            self.assertTrue(0 <= tri.min() <= tri.max() < len(p))
            a, b, c = p[tri].transpose(1, 0, 2)
            self.assertTrue((np.sum(np.cross(b-a, c-a)*n[tri].mean(axis=1), axis=1) > 0).all(), key)

    def test_trail_camp_wear_and_habitat(self):
        track = dict(width=4., points=[[120., 64., -80.], [120., 64., 80.]])
        pad = dict(center=[120., 64., 0.], radius=9.5)
        plain = roads.Roads([track], [pad])
        dressed = roads.Roads([track], [dict(pad, campYawDeg=0.)])
        coords = np.array([[120., 0.], [116., -.5], [124.65, 1.], [113., -6.]])
        clear, grades, before = plain.query(coords, 12.)
        gap, surface, after = dressed.query(coords, 12.)
        np.testing.assert_equal(gap, clear)
        np.testing.assert_equal(surface, grades)
        self.assertTrue(np.all(after[:3, 0] < .32))
        self.assertGreater(after[3, 0], before[3, 0]+.1)
        h = np.full((128, 128), 64., dtype="f")
        plants = {"roadtuft", "brushwood", "roadrock", "roadheath"}

        def growth(network=dressed, sea=29., sand=0., snow=1800., route=self.route):
            return list(island_wayside.camp_sites(network, h, h*0, h*0+sand, 0., sea, None,
                                                   snow, route, plants))

        rows = growth()
        self.assertEqual(rows, growth())
        self.assertEqual(set(r[0] for r in rows), plants | {"roadbar"})
        for key, x, _, z, yaw, size, stretch in rows:
            self.assertGreater(abs(x-120.), 2.19)
            if key != "roadbar":
                self.assertFalse(-7.57 < x-120. < -1.99 and -3.22 < z < 2.92)
                self.assertFalse(3.45 < x-120. < 6.72 and -.56 < z < 2.1)
        self.assertFalse(growth(network=plain))
        self.assertFalse(growth(sea=65.))
        self.assertFalse(growth(sand=200.))
        self.assertFalse(growth(snow=150.))
        self.assertFalse(growth(route=dict(self.route, lateral=[120., 120., 120.])))

    def test_road_spline_hits_controls_and_avoids_the_run(self):
        points = [[-16, 20, 0], [0, 20, 0], [16, 20, 0]]
        sampled = roads.sample_road(points)
        np.testing.assert_allclose(sampled[::32], points)
        np.testing.assert_allclose(np.diff(sampled[:, 0]), .5)
        route = roads.Roads([dict(width=5, points=points)])
        with self.assertRaises(ValueError):
            route.verify_clearance(self.route)
        for bad in ([points[0]], points[:1]*2, [[np.nan, 0, 0], points[0]]):
            with self.assertRaises(ValueError):
                roads.sample_road(bad)
        with self.assertRaises(ValueError):
            roads.Roads([dict(width=-1, points=points)])

    def test_road_guards_match_across_a_page_boundary(self):
        # The world origin is in page 312. The neighbour starts at x=32.
        route = roads.Roads([dict(width=5, points=[[-36, 4, -2], [95, 4, 8]])])
        image = route.atlas()
        self.assertEqual(image.shape, (256, 2048, 2))

        def page(x, z):
            lo, hi = image.reshape(-1, 2)[z * roads.GRID+x]
            slot = int(lo)+256*int(hi)
            self.assertGreaterEqual(slot, roads.HEADER)
            u, v = slot % roads.COLUMNS * roads.PAGE, slot // roads.COLUMNS * roads.PAGE
            return image[v:v+roads.PAGE, u:u+roads.PAGE]

        left, right = page(312, 312), page(313, 312)
        # Even the closest texel can be half a row and half a station
        # from the trace. Quantization adds at most half a code point.
        cutoff = .5*np.hypot(64./62, .5)
        self.assertLessEqual(left[:, -2:, 0].min(), round(255*cutoff/5))
        np.testing.assert_array_equal(left[:, -2:], right[:, :2])
        np.testing.assert_array_equal(image[0, 0], [0, 0])

    def test_road_protects_shoulders_and_clears_the_pad(self):
        route = roads.Roads([dict(width=6, points=[[0, 8, 0], [96, 8, 0]])],
                            [dict(center=[96, 8, 0], radius=10)])
        gap, height, paint = route.query([[0, 0], [30, 3], [96, 0], [96, 8], [32, 54]], 16)
        np.testing.assert_allclose(paint[:2], [[0, 1], [.5, 1]])
        np.testing.assert_allclose(paint[2:4, 1], 0)
        np.testing.assert_allclose(height[:4], 8)
        self.assertLess(gap[3], 0)
        self.assertGreater(gap[-1], 0)
        f = np.full((1, 4), 255, dtype="u1")
        route.clear_trees(np.array([0, 96, 110, 150]), np.array([[0]]), f)
        np.testing.assert_array_equal(f, [[0, 0, 0, 255]])
        pieces = [('stone', 60, 8, z, 0, 5, 1) for z in [2, 6, 9]]
        self.assertEqual(route.clear_props(pieces), pieces[2:])
        h = np.zeros((2048, 2048), dtype="f")
        protected = h.copy()
        route.grade(h, protected)
        self.assertEqual(h[1024, 1024], 8.)
        self.assertEqual(h[1024, 1034], 0.)
        np.testing.assert_allclose(protected, h/8.)

    def test_sculpted_bank_preserves_road_and_drainage(self):
        points = [[-120., 62., 0.], [120., 62., 0.]]
        route = roads.Roads([dict(width=5., points=points, bankRelief=1.2)])
        h = np.full((4096, 4096), 62., dtype="f")
        protected = np.zeros_like(h)
        protected[2044, 2048] = 1.
        route.grade(h, protected)
        self.assertEqual(h[2044, 2048], 62.)
        self.assertEqual(h[2048, 2048], 62.)
        self.assertGreater(np.ptp(h[2040:2056, 2040:2056]), 4.)
        for extra in [dict(bankRelief=3.), dict(verges=[[0, 330, 14]]),
                      dict(landmarks=[["roadlog", 80, 0, 2, 1, 0]])]:
            with self.assertRaises(ValueError):
                roads.Roads([dict(width=5., points=points, **extra)])

    def test_sculpted_fills_follow_bends_and_leave_pads_and_water_clear(self):
        track = dict(width=5., points=[[-125., 64., 0.], [125., 64., 0.]])
        for bad in ([600., 30., 25., 35., 7., 0.], [50., 30., 25., 35., 42., 0.],
                    [50., 90., 25., 35., 6., 0.], [50., 30., 0., 35., 6., 0.]):
            with self.assertRaisesRegex(ValueError, "earthwork"):
                roads.Roads([dict(track, earthworks=[bad])])
        fill = [125., 34., 61., 26., 8., 0.]
        cut = [125., -34., 40., 25., -6., .3]
        site = roads.Roads([dict(track, earthworks=[fill, cut])],
                           [dict(center=[-24., 64., 34.], radius=6.)])
        h = np.full((4096,4096), 64., dtype="f")
        protected = np.zeros_like(h)
        protected[2051, 2047] = 1.
        site.grade(h, protected)
        self.assertEqual(h[2051,2047], 64.)
        self.assertEqual(h[2051,2045], 64.)
        self.assertTrue((h[2048,2040:2057] == 64.).all())
        self.assertGreater(h[2051,2049], 69.)
        self.assertEqual(protected[2051,2049], 1.)
        self.assertLess(h[2044,2048], 60.)
        h.fill(64.)
        site.grade(h, sea=61.)
        self.assertTrue(np.all(h == 64.))

    def test_tall_cut_spreads_the_grade_and_preserves_a_wet_bank(self):
        road = roads.Roads([dict(width=5., bankRelief=1.,
                                 points=[[-150., 65., 0.], [150., 65., 0.]])])
        h = np.full((4096, 4096), 95., dtype="f")
        protected = np.zeros_like(h)
        # A wet bed 34 m out and the undisturbed plateau beyond the cut.
        protected[2051, 2048] = 1.
        road.grade(h, protected)
        self.assertEqual(h[2051, 2048], 95.)
        self.assertEqual(h[2060, 2048], 95.)
        self.assertEqual(h[2048, 2048], 65.)
        # A 30 m step used to rise over the fixed first 28 m. Preserve
        # some relief and keep the first four samples walkable.
        delta = np.diff(h[2048:2052, 2049])
        self.assertTrue(np.all((delta >= 0.) & (delta < 9.)))
        self.assertGreater(h[2051, 2049], 70.)
        self.assertLess(h[2051, 2049], 85.)

    def test_road_dressing_uses_signed_offsets_and_handles_partial_clusters(self):
        route = roads.Roads([dict(width=5., points=[[-40., 64., 0.], [40., 64., 0.]],
                                  verges=[[0., 72., 9.]],
                                  landmarks=[["roadlog", 10., 4., 2., 1., .3]])])
        h = np.full((128, 128), 64., dtype="f")
        dry = np.zeros_like(h)
        with patch.object(island, "near_ground", side_effect=lambda h, p, *a: np.full(len(p), 64.)):
            rows = list(island_wayside.dress_cut(route, h, dry, dry, 0., 29., None, 2100.,
                                                 timber=True, blocks=True))
        self.assertEqual(rows[0][:4], ("roadlog", -30., 64., 4.))
        # Two clipped roadtuft candidates once shared the start point.
        self.assertEqual(len({(r[0], r[1], r[3]) for r in rows}), len(rows))
        self.assertGreater(len(rows), 100)
        self.assertTrue(all(abs(s[3]) > 2.1 for s in rows if s[0] != "roadbar"))

    def test_brush_landmarks_respect_library_and_footprint_clearance(self):
        track = dict(width=5., points=[[-40., 64., 0.], [40., 64., 0.]],
                     landmarks=[["brushwood", 14., -6., 1.4, .8, -.3],
                                ["brushwood", 18., -6., 1.1, 1., 0.]])
        h = np.full((64,64), 64., dtype="f")
        args = roads.Roads([track]), h, h*0, h*0, 0., 29., None, 2100.
        self.assertFalse(list(island_wayside.dress_cut(*args)))
        sites = list(island_wayside.dress_cut(*args, bushes=True))
        self.assertEqual(len(sites), 2)
        rock = ("roadwall", -26., 64., -6., 0., 5., .83)
        self.assertEqual(list(island.clear_rock_footprints([rock, *sites])), [rock, sites[1]])
        self.assertEqual(sites[1][:4], ("brushwood", -22., 64., -6.))

    def test_jointed_outcrop_uses_tiling_material_and_leaves_path_clear(self):
        def track(*variant):
            return roads.Roads([dict(width=4., points=[[-40., 64., 0.], [40., 64., 0.]],
                                     landmarks=[["crag", 12., -9., 7., .8, -.4, *variant],
                                                ["crag", 22., 3., 7., .8, -.4, *variant]])])
        for variant in [(), ("../bed",), ("bed.png",), ("rock", "dirt"), (2,)]:
            with self.assertRaises(ValueError):
                track(*variant)
        paths = track("jointed_rock")
        h = np.full((64, 64), 64., dtype="f")
        row, = island_wayside.dress_cut(paths, h, h*0, h*0, 0., 29., None, 2100.)
        kind, x, y, z, yaw, width, stretch = row
        family, build, key = island.landmark_variants(paths, {}, {})[kind, x, z]
        self.assertEqual((family, key), ("crag", "jointed_rock"))
        p, _, _, triangles, _ = build((x, y, z), yaw, width, stretch,
                                      lambda q: np.full(len(q), y))
        self.assertGreater(len(triangles), 100)
        self.assertGreater(p[:, 1].max(), 2.)
        self.assertLess(p[:, 1].min(), 0.)

    def test_cut_ledge_uses_local_neighbours_and_shared_material(self):
        def track(profile):
            return roads.Roads([dict(width=4., points=[[-40., 64., 0.], [40., 64., 0.]],
                                landmarks=[["crag", 12., -9., 3., .53, -.4, "gneiss", profile],
                                           ["crag", 14., -9., 2., .45, -.7, "gneiss", "slab"],
                                           ["crag", 38., -9., 2., .45, -.7, "gneiss", "crown"]])])
        for bad in (None, 42, "unsupported", ""):
            with self.assertRaisesRegex(ValueError, "fracture profile"):
                track(bad)
        variants = island.landmark_variants(track("ledge"), {}, {})
        self.assertEqual(len(variants), 3)
        self.assertEqual(list(variants), list(island.landmark_variants(track("block"), {}, {})))
        (site, (_, build, key)), _, (_, (_, isolated, _)) = variants.items()
        self.assertEqual((key, build.keywords["profile"]), ("gneiss", 1))
        self.assertEqual([n.profile for n in build.keywords["neighbors"]], [3])
        self.assertFalse(isolated.keywords["neighbors"])
        _, x, z = site
        p, _, _, faces, _ = build((x, 64., z), -.4, 3., .53, lambda q: np.full(len(q), 64.))
        self.assertGreater(len(faces), 100)
        self.assertGreater(p[:, 1].max(), .5)
        self.assertLess(p[:, 1].min(), 0.)

    def test_spray_crown_normals_preserve_cutout(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            out = root/"out"
            out.mkdir()
            model = island.Model(out/"heath.gltf", canopy=False)
            try:
                for key in ("MoorGrass", "FloweringHeath", "ForestFern"):
                    src = root/key
                    src.mkdir()
                    alpha = np.arange(256, dtype="u1").reshape(16, 16)
                    for name, pixels in (("Alpha", alpha), ("Rough", alpha),
                                         ("Diffuse", np.full((16,16,3), 105, "u1")),
                                         ("nor_gl", np.full((16,16,3), [255,128,128], "u1"))):
                        self.assertTrue(cv2.imwrite(str(src/(name+".png")), pixels))
                    index = island.material(model, root, key)
                    mat = model.doc["materials"][index]
                    trans = mat["extensions"]["SMVK_materials_translucency"]
                    self.assertEqual(trans.get("keepBackfaceNormals", False), key != "ForestFern")
                    self.assertEqual(mat["alphaMode"], "MASK")
                    packed = cv2.imread(str(out/(key+".png")), cv2.IMREAD_UNCHANGED)
                    np.testing.assert_array_equal(packed[:, :, 3], alpha)
            finally:
                model.save()

    def test_landmark_registered_rock_sheet(self):
        paths = roads.Roads([dict(width=4., points=[[-40., 64., 0.], [40., 64., 0.]],
                                landmarks=[["crag", 12., -9., 7., .8, -.4, "gneiss"]])])
        with tempfile.TemporaryDirectory() as temp:
            source = Path(temp)/"sources"
            base = source/"gneiss"
            base.mkdir(parents=True)
            out = Path(temp)/"out"
            out.mkdir()
            (base/"gneiss.rocksheet").write_text('{"periodMetres": 2}', encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "Missing registered"):
                island.landmark_variants(paths, {}, {}, source)
            images = ["gneiss.png", "gneiss_normal.png", "gneiss_arm.png"]
            for i, name in enumerate(images):
                self.assertTrue(cv2.imwrite(str(base/name), np.full((16,16,3), i+19, "u1")))
            (family, build, key), = island.landmark_variants(paths, {}, {}, source).values()
            self.assertEqual((family, key), ("crag", "gneiss"))
            self.assertEqual(build.keywords["period_metres"], 2.)
            model = island.Model(out/"test.gltf", canopy=False)
            idx = island.material(model, source, key)
            model.save()
            mat = model.doc["materials"][idx]
            self.assertIn("normalTexture", mat)
            self.assertIn("metallicRoughnessTexture", mat["pbrMetallicRoughness"])
            for name in images:
                self.assertEqual((base/name).read_bytes(), (out/name).read_bytes())

    def test_landmark_uses_named_prototype_with_stable_identity(self):
        def track(*variant):
            return roads.Roads([dict(width=5., points=[[-40., 64., 0.], [40., 64., 0.]],
                                     landmarks=[["roadwall", 12., -8., 4., .8, -.4, *variant]])])
        route = track("pale_granite")
        palette = {"roadwall": ["stone", "stone"]}
        groups = {"stone": [(Path("dark.npz"), "basalt"), (Path("pale_granite.npz"), "lichen")]}
        h = np.full((128,128), 64., dtype="f")
        dry = np.zeros_like(h)
        with patch.object(island, "near_ground", return_value=np.array([64.])):
            site, = island_wayside.dress_cut(route, h, dry, dry, 0., 29., None, 2100., blocks=True)
        kind, x, _, z, yaw, *_ = site
        self.assertAlmostEqual(yaw, -.4)
        self.assertEqual((x, z), (-28., -8.))
        key = (kind, x, z)
        selected = island.landmark_variants(route, palette, groups)
        label, group, path, material = island.prototype_at(*key, palette, groups,
                                                          variant=selected[key])
        self.assertEqual((group, path.stem, material), ("stone", "pale_granite", "lichen"))
        groups["stone"].reverse()
        self.assertEqual(island.landmark_variants(route, palette, groups), selected)
        self.assertEqual(label, island.prototype_at(*key, palette, groups)[0])
        self.assertEqual(island.landmark_variants(track(), palette, groups), {})
        with self.assertRaisesRegex(ValueError, "missing"):
            island.landmark_variants(track("missing"), palette, groups)
        with self.assertRaises(ValueError):
            track("one", "two")
        row = ["roadrock", 25., -6., 3., 1., 0.]
        named = row + ["granite"]
        for pair in ((row, named), (named, row), (named, named)):
            with self.assertRaisesRegex(ValueError, "Duplicate"):
                roads.Roads([dict(width=5., points=[[-40., 64., 0.], [40., 64., 0.]],
                                  landmarks=pair)])

    def test_gravel_follows_ruts_without_lifting_on_the_crown(self):
        track = dict(width=5., points=[[-40., 64., 0.], [40., 64., 0.]])
        xz = np.array([[0., z] for z in (-.95, 0., .95, 2.5, 12.)])
        for weight in (0., .5, 1.):
            path = roads.Roads([dict(track, wheelTracks=weight)])
            np.testing.assert_allclose(path.gravel_offset(xz), [-.068*weight, 0., -.068*weight, 0., 0.])

    def test_walking_trail_rejects_encroaching_verge_clumps(self):
        track = dict(width=2.95, points=[[-40., 64., 0.], [40., 64., 0.]], verges=[[0., 80., 8.]])
        h = np.full((128, 128), 64., dtype="f")
        dry = np.zeros_like(h)
        def run(weight):
            network = roads.Roads([dict(track, wheelTracks=weight)])
            with patch.object(island, "near_ground", side_effect=lambda h, p, *a: np.full(len(p), 64.)):
                rows = island_wayside.dress_cut(network, h, dry, dry, 0., 29., None, 2100.)
                return {(k, x, abs(z), size) for k,x,_,z,_,size,_ in rows if k in ("roadtuft", "roadheath")}
        road, foot = run(1.), run(0.)
        self.assertEqual({row[0] for row in foot}, {"roadtuft", "roadheath"})
        self.assertLess(foot, road)
        self.assertEqual(foot, {row for row in road if row[2] > 1.475 + .24*row[3] - .03})

    def test_median_grass_stays_between_ruts_and_out_of_junctions(self):
        track = dict(width=5., points=[[-40., 64., 0.], [40., 64., 0.]], verges=[[0., 80., 8.]])
        crossing = dict(width=6., points=[[2., 64., -30.], [2., 64., 30.]])
        pad = dict(center=[-21., 64., 0.], radius=6.)
        h = np.full((128,128), 64., dtype="f")
        dry = np.zeros_like(h)
        def run(weight=1., sand=dry):
            network = roads.Roads([dict(track, wheelTracks=weight), crossing], [pad])
            with patch.object(island, "near_ground", side_effect=lambda h, p, *a: np.full(len(p), 64.)):
                rows = island_wayside.dress_cut(network, h, dry, sand, 0., 29., None, 2100., median=True)
                return [(x,z) for k,x,_,z,*_ in rows if k=="roadtuft" and abs(z) < 1.]
        median = run()
        self.assertGreater(len(median), 80)
        for x,z in median:
            self.assertLess(abs(z), .21)
            self.assertGreater(abs(x-2.), 3.34)
            self.assertGreater(abs(x+21.), 6.34)
        self.assertFalse(run(0.))
        self.assertFalse(run(sand=np.full_like(h, 255.)))

    def test_painted_copses_preserve_coast_corridor_and_tile_boundaries(self):
        track = dict(width=5., points=[[-40., 64., 0.], [40., 64., 0.]])
        for bad in ([2., 2., 0., 1.], [0., 0., 30., 2.], [19986., 0., 30., .7],
                    [0., 0., np.nan, .5]):
            with self.assertRaisesRegex(ValueError, "copse"):
                roads.Roads([dict(track, copses=[bad])])
        site = roads.Roads([dict(track, copses=[
            [0., -88., 72., .85], [225., -85., 80., .7], [282., -80., 60., .6]])])
        x = np.arange(330, dtype="f")
        z = np.arange(-180, -10, dtype="f")[:, None]

        def paint(x, y, patches=site.copses):
            result = np.full((len(z), len(x)), 5, "u1")
            island.plant_copses(result, patches, x, z, y, self.route, 29.)
            return result

        tile = paint(x, 76.)
        self.assertGreater(tile[:, 225].max(), 140)
        self.assertLessEqual(tile.max(), 179)
        self.assertTrue((tile[:, :90] == 5).all())
        self.assertTrue((paint(x, 31.) == 5).all())
        self.assertTrue((paint(x, 2500.) == 5).all())
        np.testing.assert_array_equal(tile, paint(x, 76., site.copses[::-1]))
        np.testing.assert_array_equal(tile, np.hstack((paint(x[:220], 76.), paint(x[220:], 76.))))

    def test_woodland_pockets_follow_canopy_coverage_and_protect_dry_land(self):
        track = dict(width=5., points=[[-40., 64., 0.], [40., 64., 0.]])
        with self.assertRaisesRegex(ValueError, "grove"):
            roads.Roads([dict(track, groves=[[0., 0., -1.]])])
        site = roads.Roads([dict(track, groves=[[0., 18., 18.]])])
        h = np.full((128, 128), 64., dtype="f")
        area = dict(self.route, origin=[-400., 0., -400.])
        herbs = {"brushwood", "roadheath", "roadtuft", "woodfern", "oxalis", "roadlog"}
        def growth(mask, sand):
            return list(island_wayside.grove_sites(site, h, h*0+mask, h*0+sand,
                                                   0., 29., None, 2100., area, herbs))
        rows = growth(136., 10.)
        self.assertEqual(set(r[0] for r in rows), herbs)
        self.assertTrue(all(z > 3.4 and np.hypot(x, z-18.) < 18. for _, x, _, z, *_ in rows))
        self.assertFalse(growth(0., 10.))
        self.assertFalse(growth(136., 200.))
        self.assertEqual(rows, growth(136., 10.))

    def test_brushwood_sprays_share_leaf_atlas_and_follow_crown(self):
        for variant in range(8):
            v, f, peak = island_wayside.shrub_mesh(variant)
            self.assertAlmostEqual(peak, v[:, 1].max(), places=6)
            for x, y in zip((v, f, peak), island_wayside.shrub_mesh(variant)):
                np.testing.assert_array_equal(x, y)
            self.assertLess(f.max(), len(v))
            self.assertEqual(len(f) % 3, 0)
            np.testing.assert_allclose(np.linalg.norm(v[:, 3:6], axis=1), 1., atol=1e-6)
            tile = variant % 4
            uv = 2*v[:, 6:] - [tile % 2, tile // 2]
            self.assertTrue(np.all((uv > 0) & (uv < 1)))
            stem = uv[:, 1] > .93
            self.assertTrue(stem.any() and not stem.all())
            self.assertFalse(np.any(np.ptp(stem[f.reshape(-1, 3)].astype(int), axis=1)))
            wood = v[stem].reshape(-1, 6, 8)
            self.assertTrue(np.all(wood[:, :3, 1] < 0))
            self.assertTrue(np.all(wood[:, 3:, 1] > 0))
            leaves = v[~stem]
            self.assertTrue(np.all(leaves[:, 4] > 0))
            self.assertGreater(leaves[:, 1].max(), .59)

    def test_trimming_bush_tips_does_not_change_planting_height(self):
        atlas = np.zeros((512, 512), "u1")
        for x in (0, 256):
            for y in (0, 256):
                atlas[y+55:y+219, x+68:x+191] = 255
        fitter = island_wayside.CardFitter(atlas)
        for i in range(8):
            full, _, before = island_wayside.shrub_mesh(i)
            cut, indices, height = island_wayside.shrub_mesh(i, fitter)
            self.assertEqual(height, before)
            self.assertLess(indices.max(), len(cut))
            np.testing.assert_array_equal(full[2*full[:, 7]%1 > .93], cut[2*cut[:, 7]%1 > .93])
        self.assertLess(fitter.stats[1], fitter.stats[0])

    def test_thickets_avoid_roads_camp_pads_rocks_and_water(self):
        track = dict(width=5., points=[[-80., 64., 0.], [80., 64., 0.]], verges=[[0., 155., 12.]])
        pad = dict(center=[-13., 64., 9.], radius=6.)
        network = roads.Roads([track], [pad])
        h = np.full((128, 128), 64., dtype="f")
        dry = np.zeros_like(h)
        def scatter(sand=dry, level=29., bushes=True):
            with patch.object(island, "near_ground", side_effect=lambda h, p, *a: np.full(len(p), 64.)):
                rows = island_wayside.dress_cut(network, h, dry, sand, 0., level, None, 2100., bushes=bushes)
                return [r for r in rows if r[0] == "brushwood"]
        shrubs = scatter()
        self.assertGreater(len(shrubs), 60)
        for _, x, _, z, _, size, _ in shrubs:
            self.assertGreater(abs(z), 2.5+.9+.71*size)
            self.assertGreater(np.hypot(x+13., z-9.), 6.+.9+.71*size)
        self.assertFalse(scatter(sand=h*3))
        self.assertFalse(scatter(level=64.))
        self.assertFalse(scatter(bushes=False))
        rock = ("roadrock", *shrubs[0][1:5], 2., 1.)
        self.assertEqual(list(island.clear_rock_footprints([rock, shrubs[0]])), [rock])

    def test_scattered_roadside_pockets_stay_out_of_dressed_cuts(self):
        track = dict(width=5., points=[[-380., 64., 0.], [380., 64., 0.]],
                     verges=[[80., 180., 12.]])
        h = np.full((128, 128), 64., dtype="f")
        area = dict(self.route, origin=[-400., 0., -400.])
        site = roads.Roads([track], [dict(center=[16., 64., 9.], radius=6.)])
        plants = {"roadtuft", "brushwood"}
        def growth(mask=0., level=29., snow=1800., route=area):
            with patch.object(island, "near_ground", side_effect=lambda h, p, *a: np.full(len(p), 64.)):
                return list(island_wayside.thicket_sites(site, h, h*2, h*0+mask,
                                                         0., level, None, snow, route, plants))
        rows = growth()
        self.assertEqual(rows, growth())
        self.assertEqual(set(r[0] for r in rows), plants)
        for k, x, _, z, _, size, _ in rows:
            self.assertFalse(-284. < x < -216.)
            self.assertGreater(abs(z), 2.5+(.9+.71*size if k == "brushwood" else .18))
            self.assertGreater(np.hypot(x-16., z-9.), 6.)
        self.assertFalse(growth(mask=151.))
        self.assertFalse(growth(level=63.))
        self.assertFalse(growth(snow=150.))
        for _, x, _, z, _, size, _ in growth(route=self.route):
            self.assertGreater(island.route_clearance(x, z, self.route), 42.+size)

    def test_sculpted_banks_follow_habitat_and_keep_root_identity(self):
        track = dict(width=5., points=[[-380., 64., 0.], [380., 64., 0.]],
                     verges=[[40., 690., 12.]])
        h = np.full((128,128), 64., dtype="f")
        area = dict(self.route, origin=[-400., 0., -400.])
        species = {"roadrock", "brushwood", "roadtuft", "roadheath"}
        def rows(mask=0., level=29., snow=1800., crowns=72., relief=.8,
                 route=area, palette=species):
            site = roads.Roads([dict(track, bankRelief=relief)],
                               [dict(center=[16., 64., 9.], radius=6.)])
            return list(island_wayside.bank_sites(site, h, h*0+crowns, h*0+mask, 0.,
                                                   level, None, snow, route, palette))
        mat = rows()
        self.assertEqual({r[0] for r in mat}, species)
        self.assertEqual([r for r in mat if r[0] != "roadrock"], rows(palette=species-{"roadrock"}))
        self.assertFalse(rows(mask=185.))
        self.assertFalse(rows(level=63.))
        self.assertFalse(rows(snow=150.))
        self.assertFalse(rows(relief=0.))
        self.assertFalse(any(k == "roadheath" for k,*_ in rows(crowns=220.)))
        self.assertTrue(any(abs(z)>30. for _,_,_,z,*_ in mat))
        for _, x, _, z, _, size, _ in rows(route=self.route):
            self.assertGreater(abs(z), 5.49+size)
            self.assertGreater(np.hypot(x-16., z-9.), 9.+size)
            self.assertGreater(island.route_clearance(x, z, self.route), 42.+size)

    def test_moor_patches_use_their_own_uv_quadrants(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.assertFalse(island_wayside.grass_patch(root))
            folder = root / "sources/MoorGrass"
            folder.mkdir(parents=True)
            cv2.imwrite(str(folder/"Alpha.png"), np.full((256,256), 255, dtype="u1"))
            variants = island_wayside.grass_patch(root)
            self.assertEqual(len(variants), 6)
            for i, (path, key) in enumerate(variants):
                self.assertEqual(key, "MoorGrass")
                with np.load(path) as data:
                    v, f = data["vertices"], data["indices"].reshape(-1, 3)
                    np.testing.assert_allclose(data["pigment"], island_wayside.MOOR_PIGMENTS[i//2])
                np.testing.assert_allclose(np.linalg.norm(v[:, 3:6], axis=1), 1., atol=1e-6)
                self.assertTrue(np.all((v[:, 6:] > 0) & (v[:, 6:] < 1)))
                tiles = (2*v[f, 6:]).astype(int)
                self.assertFalse(np.any(np.ptp(tiles, axis=1)))
                self.assertLess(v[:, 1].min(), 0.)
                self.assertGreater(v[:, 1].max(), .2)

    def test_moor_colour_rises_above_the_mat_without_affecting_alpha(self):
        stems = np.zeros((5, 3))
        stems[:, 1] = [-.02, 0., .12, .24, .45]
        for pigment in island_wayside.MOOR_PIGMENTS:
            tint = island_wayside.moor_tint(stems, pigment)
            np.testing.assert_array_equal(tint[:, 3], 1.)
            np.testing.assert_allclose(tint[-1, :3], pigment)
            self.assertTrue(np.all(np.diff(tint[:, :3], axis=0) >= 0.))
            self.assertTrue(np.all(tint[2, :3] > 1.5*tint[0, :3]))
            self.assertTrue(np.all(tint[:, :3] <= 1.))
            upper = island_wayside.moor_tint(stems, pigment, upland=True)
            np.testing.assert_array_equal(upper[:, 3], 1.)
            self.assertTrue(np.all(upper[:, :3] <= 1.))
            self.assertLess(upper[0, 1], .4*tint[0, 1])
            self.assertGreater(upper[-1, 0], 3*upper[0, 0])

    def test_moor_pigment_tracks_ecotope_without_moving_landmarks(self):
        xz = np.random.default_rng(42).uniform(-600., 600., (512, 2))
        low = np.zeros((8, 8), "u1")
        high = np.full_like(low, 255)
        patch = island_wayside.moor_colonies
        open_land = patch(xz, low, low)
        self.assertEqual(set(open_land), {0, 1, 2})
        self.assertTrue(np.all(patch(xz, high, low) <= open_land))
        self.assertTrue(np.all(patch(xz, low, high) >= open_land))
        np.testing.assert_array_equal(patch(xz[::-1], low, low)[::-1], open_land)
        self.assertGreater((patch(xz+.05, low, low) == open_land).mean(), .92)
        choices = {"moor": [(i, "MoorGrass") for i in range(6)]}
        def pick(colony, variant=None):
            return island.prototype_at("roadtuft", 5., -20., {"roadtuft": ["moor"]},
                                       choices, colony=colony, variant=variant)
        green, dry = pick(0), pick(2)
        self.assertEqual(green[0], dry[0])
        self.assertEqual(dry[2]-green[2], 4)
        self.assertEqual(pick(0, dry[1:]), dry)

    def test_canopy_species_and_reduced_boughs_match(self):
        lines = island_trees.canopy_rules().splitlines()
        rules = [line for line in lines if line.startswith("canopy ")]
        mixes = [list(map(int, line.split()[1:])) for line in lines if line.startswith("canopyMix ")]
        self.assertEqual([row[0] for row in mixes], [3, 4, 5, 6])
        for _, tint, *weights in mixes:
            self.assertEqual(len(weights), len(rules))
            self.assertTrue(0 <= tint <= 255 and 0 < max(weights) <= 7)
            self.assertGreaterEqual(min(weights), 0)
        for form, weight in zip(island_trees.FORMS, mixes[-1][2:]):
            if form[0] in ("birch", "oak"):
                self.assertEqual(weight, 0)
        self.assertEqual(len(rules), len(island_trees.FORMS))
        self.assertLessEqual(len(rules), 8)
        for i, line in enumerate(rules):
            self.assertIn(f"Trees.geometry#mesh.{i}/prim.0", line)
            self.assertIn(f"Trees.geometry#mesh.{i+len(rules)}/prim.0", line)
            self.assertIn(f"Trees_Octahedral.geometry#mesh.{i}/prim.0", line)
        # One small fir. Both tiers must retain the same dominant sprays
        # and evergreen atlas pages, and stay planted below the terrain.
        scan = np.zeros((0,3)), np.zeros((0,3)), np.zeros((0,2)), np.zeros(0)
        close, reduced = [island_trees.Tree(6, tier, scan).grow() for tier in (False, True)]
        def leaves(tree):
            # Separate free sprays from the joined upper and lower surfaces.
            return [uv for _, _, uv, rgba, _ in tree.parts if np.all(uv[:,0] > .25) and np.any(rgba[:,1]) and rgba[0,3] > 0
                    and not np.all((uv[:,0] > .75) & (uv[:,1] < .5))]
        a, b = leaves(close), leaves(reduced)
        self.assertGreater(len(a), 300)
        np.testing.assert_allclose(np.array(a)[:, [0,2,3,5]], b, atol=1e-6)
        self.assertEqual(set((np.array(b)[:,:,0]*4).astype(int).flat), {1,2})
        self.assertGreater(np.min(np.array(b)[:,:,1]), .5)
        for tree in (close, reduced):
            self.assertLess(np.vstack([p for p, *_ in tree.parts])[:,1].min(), -.5)

    def test_broadleaf_crowns_have_shoulders_below_the_leader(self):
        # Measure the silhouette of the cheap tier before baking impostors.
        # Uniformly steep limbs used to produce an upside-down cone.
        scan = np.zeros((0,3)), np.zeros((0,3)), np.zeros((0,2)), np.zeros(0)
        for i, (kind, height, width, live, _) in enumerate(island_trees.FORMS):
            if kind not in ("oak", "birch"):
                continue
            with self.subTest(species=i):
                tree = island_trees.Tree(i, True, scan).grow()
                leaves = np.vstack([p for p, _, _, rgba, _ in tree.parts if np.any(rgba[:, 1])])
                level = (leaves[:, 1] / height - live) / (1. - live)
                spread = np.linalg.norm((leaves-tree.crown_center)[:, [0,2]], axis=1) / width
                shoulder = np.percentile(spread[(level > .25) & (level < .60)], 95)
                top = np.percentile(spread[level > .85], 95)
                self.assertGreater(shoulder, .92)
                self.assertLess(top, .91*shoulder)
                self.assertLess(np.mean(level > .87), .22)
                self.assertGreater(level.max(), .98)

    def test_canopy_bough_isolation_and_tangent_axes(self):
        alpha = np.zeros((32, 48, 3), dtype="u1")
        alpha[8:25, 4:19] = 255
        alpha[10, 19] = 52  # soft edge
        alpha[3:7, 37:43] = 255  # neighbouring sprig
        expected = alpha.copy()
        expected[:, 37:] = 0
        cell = island_trees.bough_cell
        np.testing.assert_array_equal(cell(alpha, "olzmL2", "Opacity"), expected)
        np.testing.assert_array_equal(cell(alpha, "rfee72", "Opacity"), np.rot90(expected))
        normal = np.zeros_like(alpha)
        normal[8, 15] = [230, 41, 167]
        np.testing.assert_array_equal(cell(normal, "rfee72", "Normal")[32, 8], [230, 167, 214])
        with self.assertRaises(ValueError):
            cell(alpha*0, "olzmL2", "Opacity")

    def test_canopy_card_stems_touch_the_twig_at_both_tiers(self):
        # Locate the actual stem texel on the piecewise linear card. Even
        # the off-centre, rotated stems must land at the fork in 3D.
        root = np.array([3., 1.6, -.45])
        for reduced in (False, True):
            tree = island_trees.Tree(6, reduced, None)
            tree.needle = True
            tree.crown_center, tree.crown_radii = np.zeros(3), np.ones(3)
            for tile, (_, anchor, _) in zip((1, 2, 3, 5, 6, 7), island_trees.BOUGHS):
                tree.spray(root, np.array([1., .42, -.7]), 1.53, tile, .82, root-.1)
                p, _, uv, _, indices = tree.parts[-1]
                local = uv*(4, 2)-(tile % 4, tile // 4)
                for tri in indices.reshape(-1, 3):
                    weights = np.linalg.solve(np.vstack((local[tri].T, np.ones(3))), [*anchor, 1.])
                    if weights.min() >= -1.e-8:
                        np.testing.assert_allclose(weights @ p[tri], root, atol=1.e-8)
                        break
                else:
                    self.fail(f"Stem outside tile {tile}")

    def test_limb_bark_density_and_wrap_seams(self):
        spine = np.column_stack((np.arange(5.), np.full(5, 3.), np.zeros(5)))
        for species in (0, 1):
            tree = island_trees.Tree(species, False, None)
            tree.limb(spine, [.05]*5, 5)
            self.assertEqual(len(tree.parts), 2)
            left, right = tree.parts
            for part in tree.parts:
                # Undo the 4x2 grid, gutter and pigment split. The length
                # and circumference should select the same scan area per m.
                uv = (part[2]*(4, 2)-.006)/.988
                uv[:, 0] = (uv[:, 0]-(.51 if species else 0.))/.49
                if species:
                    uv[:, 1] /= .76
                self.assertGreaterEqual(uv.min(), -1.e-7)
                self.assertLessEqual(uv.max(), 1.+1.e-7)
                du, dv = np.ptp(uv, axis=0)
                self.assertAlmostEqual(du/(.1*np.pi), dv/2.)
            for attr in (0, 1):
                np.testing.assert_array_equal(left[attr][-6:], right[attr][:6])
            self.assertEqual(sum(len(p[-1]) for p in tree.parts), 4*5*6)

    def test_root_scan_preserves_uv_seams_and_buries_outer_skirt(self):
        # The two faces share positions and smooth normals across an
        # authored UV split. OBJ rows run up, glTF rows run down.
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp)/"root.obj"
            src.write_text("v 8 4 4\nv 8 20 4\nv -1 4 18\nv 44 2 4\n"
                           "vt .72 .31\nvt .73 .52\nvt .64 .09\nvt .18 .75\nvt .25 .34\n"
                           "f 1/1 2/2 3/3\nf 1/4 4/5 2/2\n")
            p,n,uv,f = island_trees.root_scan(src)
            np.testing.assert_array_equal(f, np.arange(6))
            np.testing.assert_allclose(p[0],p[3])
            np.testing.assert_allclose(n[0],n[3])
            np.testing.assert_allclose(uv[[0,3]], [[.72,.69],[.18,.25]])
            self.assertLess(p[4,1], -1.)
            self.assertGreater(p[0,1], 1.)
            src.write_text("v 1 1 1\nf 1 1 1\n")
            with self.assertRaisesRegex(ValueError, "root scan UV"):
                island_trees.root_scan(src)

    def test_trunk_wrap_projects_only_onto_upper_scan(self):
        atlas = np.zeros((2048,1024,4), "u1")
        atlas[:1024] = [130,90,82,255]
        points = np.array([[1.,4.,0.], [0.,4.,-1.], [1.,5.,-.5]])
        uv = np.array([[.25,.25],[.27,.25],[.25,.27]])
        island_trees.root_bark([atlas], (points, None, uv, None))
        np.testing.assert_array_equal(atlas[1285,261], [130,90,82,255])
        self.assertFalse(atlas[1500:].any())
        lower = np.zeros_like(atlas)
        lower[:1024] = 255
        island_trees.root_bark([lower], (points-[0,4.,0.], None, uv, None))
        self.assertFalse(lower[1024:].any())

    def test_sculpted_snow_retains_physical_pitch_and_scan_detail(self):
        y,x = np.indices((512,512),dtype="f")
        bed = .022*np.sin(x*(2*np.pi/512)) + .019*np.cos(y*(4*np.pi/512))
        def maps(name, rgb):
            if rgb:
                a = np.empty((1024,1024,3), "u1")
                a[:] = [128,128,255] if name == 'nor_gl' else [204,202,210]
                return a
            return np.full((1024,1024), 255 if name == 'AO' else 128, 'u1')
        color, packed = island_drift.powder_maps(bed,maps)
        self.assertEqual(color.shape, (2048,2048,4))
        self.assertEqual(color.dtype, np.uint8)
        self.assertEqual(packed.shape, color.shape)
        self.assertEqual(packed.dtype, np.uint8)
        np.testing.assert_allclose((packed[::4,::4,2]/255-.5)*.16, bed, atol=.00032)
        # +U climbs at the left edge, +V climbs 3/8 of the way down.
        self.assertLess(packed[0,0,0], 127)
        self.assertLess(packed[768,0,1], 127)
        self.assertGreater(packed[0,1024,0], 128)
        self.assertLess(np.abs(packed[:,0].astype(int)-packed[:,-1]).max(), 4)
        self.assertLess(np.abs(packed[0].astype(int)-packed[-1]).max(), 4)
        with self.assertRaises(ValueError):
            island_drift.powder_maps(bed+.13, maps)

    def test_layer_overrides_require_matching_byte_pairs(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"tile.npz"
            with self.assertRaises(ValueError):
                np.savez(path, color=np.zeros((32,32,4),'u1'), relief=np.zeros((32,32,4),'u1'))
                island_materials.detail_pair(io.BytesIO(),path)
            color = np.zeros((2048,2048,4), 'u1')
            with self.assertRaises(ValueError):
                np.savez(path, color=color, relief=color[::2,::2])
                island_materials.detail_pair(io.BytesIO(),path)
            np.savez(path, color=color, relief=color)
            with patch.object(island_materials, 'mip_chain') as chain:
                self.assertEqual(island_materials.detail_pair(io.BytesIO(),path),1)
                self.assertEqual(chain.call_count,2)
                self.assertTrue(chain.call_args_list[0].kwargs['srgb'])
                self.assertFalse(chain.call_args_list[1].kwargs.get('srgb',False))

    def test_evergreen_branch_layers_have_top_and_underside(self):
        def spine(t):
            return np.array([3.8, -.6, 0.])*t + 1.8*t*(1.-t)*np.array([0., -.17, .9])
        for reduced in (False, True):
            tree = island_trees.Tree(3, reduced, None)
            tree.needle_bed(spine, 3.8, .91, .21)
            # The 3.8 m limb needs multiple overlapping cards. Verify
            # both skins on every fan, including the short terminal one.
            self.assertEqual(len(tree.parts), 6)
            last = None
            for top, bottom in zip(tree.parts[::2], tree.parts[1::2]):
                mid = top[0][1::3]
                self.assertLessEqual(np.linalg.norm(mid[-1] - mid[0]), 1.55)
                if last is not None:
                    self.assertLess(mid[0, 0], last)
                last = mid[-1, 0]
                pts, normals, uv, weights, faces = top
                base, low, st, wind, other = bottom
                np.testing.assert_array_equal(uv, st)
                np.testing.assert_array_equal(weights[:,1:], wind[:,1:])
                # Joined edges, matching wind and opposing face order. Looking
                # uphill the snow layer must never show through the lower face.
                edge = np.abs(uv[:, 0]*4 - 3.5) > .4
                np.testing.assert_allclose(weights[edge], wind[edge])
                np.testing.assert_allclose(pts[edge], base[edge], atol=1e-8)
                self.assertTrue(np.all(pts[~edge,1] > base[~edge,1]))
                self.assertLess((pts[~edge,1] - base[~edge,1]).max(), .46 * .91)
                np.testing.assert_array_equal(np.rint(weights[:,2:] * 255), np.tile([17,128],(len(pts),1)))
                self.assertTrue(np.all(normals[~edge,1] > .94))
                self.assertTrue(np.all(low[~edge,1] < -.94))
                for pos, index, sign in ((pts, faces, 1), (base, other, -1)):
                    a, b, c = pos[index].reshape(-1,3,3).transpose(1,0,2)
                    self.assertGreater((np.cross(b-a,c-a)[:,1]*sign).min(), .05)

    def test_canopy_footing_is_closed_and_rooted_across_tiers(self):
        for i in [3,4,5,6]:
            for reduced in (False,True):
                tree = island_trees.Tree(i,reduced,None)
                tree.root_drift(.71*i)
                pos,n,uv,colors,f = tree.parts[0]
                self.assertTrue(np.all(colors[:, [0,1,3]]==0.))
                self.assertTrue(np.all(uv==[-16.,0.]))
                self.assertGreater(pos[:,1].max(), .14)
                self.assertLess(pos[:,1].min(), -.13)
                tri = f.reshape(-1,3)
                edges = np.vstack([tri[:, pair] for pair in ((0,1),(1,2),(2,0))])
                self.assertEqual(set(map(tuple,edges)),set(map(tuple,edges[:,::-1])))
                a,b,c = pos[tri].transpose(1,0,2)
                fn = np.cross(b-a,c-a)
                self.assertTrue(np.all(np.sum(fn*n[tri].mean(axis=1),axis=1)>0.))
                self.assertGreater(np.sum(a*fn),0.)
                self.assertLessEqual(len(tri),180 if reduced else 370)

    def test_canopy_snow_pockets_are_solid_and_share_a_growth_anchor(self):
        def spine(t):
            return np.array([3.8, -1.6, 0.])*t + [0., 4., 0.] + t*(1.-t)*np.array([0., -1.3, .92])
        anchors = []
        costs = []
        for reduced in (False, True):
            tree = island_trees.Tree(3, reduced, None)
            tree.snow_load(spine, 3.8, .91, .21)
            self.assertGreater(len(tree.parts), 2)
            joints = []
            for p, n, uv, rgba, f in tree.parts:
                # The marker is one pair, never vertex opacity alone.
                self.assertTrue(np.all(rgba[:, 3] == 0))
                self.assertTrue(np.all((uv[:, 0] > -24) & (uv[:, 0] < -8)))
                tag = np.column_stack((uv,rgba))
                np.testing.assert_array_equal(tag, np.broadcast_to(tag[0],tag.shape))
                joints.append(tag[0])
                # The lip must have a return with no open rings.
                tri = f.reshape(-1,3)
                edges = np.stack((f, np.roll(tri, -1, axis=1).ravel()), axis=1)
                _, counts = np.unique(np.sort(edges, axis=1), axis=0, return_counts=True)
                self.assertTrue(np.all(counts == 2))
                a,b,c = p[tri].transpose(1,0,2)
                face = np.cross(b-a,c-a)
                self.assertTrue(np.all(np.sum(face*n[tri].mean(axis=1),axis=1) > 0.))
                self.assertGreater(np.sum(a*face), 0.)
                np.testing.assert_allclose(np.linalg.norm(n,axis=1),1.,atol=1.e-6)
                self.assertGreater(np.ptp(p[:,1]), .10)
            anchors.append(joints)
            costs.append(sum(len(part[-1]) for part in tree.parts))
        np.testing.assert_allclose(*anchors, atol=1.e-6)
        self.assertLess(costs[1], costs[0]//2)

    def test_scanned_needle_stems_get_coverage_and_gutters(self):
        def scan(channel):
            # One fan from the bottom right corner of the source scan.
            raster = np.zeros((1024, 1024, 3), 'u1')
            if channel == 'Opacity':
                cv2.line(raster, (979, 976), (330, 330), (255,)*3, 37)
                cv2.circle(raster, (320, 320), 210, (255,)*3, -1)
            else:
                raster[:] = (255,128,128) if channel == 'Normal' else (60,80,70)
            return raster
        color, mask, normal, rough = island_trees.needle_fan(scan, False)
        self.assertGreater(mask[988, 512], 128)
        self.assertGreater(np.mean(mask >= 128), .10)
        self.assertFalse(mask[[0,-1]].any() or mask[:,[0,-1]].any())
        self.assertTrue(np.all(color > 0))
        self.assertTrue(np.all(rough > 0))
        self.assertGreater(normal[:,:,0].mean(), 248.)
        with self.assertRaises(ValueError):
            island_trees.needle_fan(lambda channel: scan(channel)*0, False)

    def test_spherical_normals_keep_the_same_light_direction_across_tiers(self):
        scan = np.zeros((0,3)), np.zeros((0,3)), np.zeros((0,2)), np.zeros(0)
        for i in [0, 6]:  # oak, fir
            tiers = []
            for reduced in (False, True):
                tree = island_trees.Tree(i, reduced, scan).grow()
                leaves = [(p,n) for p,n,uv,rgba,_ in tree.parts if np.all(uv[:,0] > .25) and np.any(rgba[:,1]) and rgba[0,3] > 0
                          and not np.all((uv[:,0] > .75) & (uv[:,1] < .5))]
                pos, normal = map(np.vstack, zip(*leaves))
                np.testing.assert_allclose(np.linalg.norm(normal, axis=1), 1., atol=1e-6)
                self.assertGreater(np.min(np.sum((pos-tree.crown_center)*normal, axis=1)), 0.)
                self.assertLess(np.percentile(normal[:,1], 5), -.2)
                self.assertGreater(np.percentile(normal[:,1], 95), .75)
                tiers.append(normal)
            close = tiers[0].reshape(-1,6,3)[:, [0,2,3,5]].reshape(-1,3)
            np.testing.assert_allclose(close, tiers[1], atol=1e-6)

    def test_trunk_measurement_ignores_disconnected_branches(self):
        tile = np.zeros((200, 200), "u1")
        tile[:, 96:108] = 255
        tile[:, 51:77] = 255
        tile[:, 91:96] = 104
        np.testing.assert_allclose(bark.trunk_section(tile, (-2, 2)), [.04, .12])
        with self.assertRaises(ValueError):
            bark.trunk_section(tile*0, (-2, 2))

    def test_projected_leaf_detail_preserves_cutout_area_and_wood(self):
        tile = np.zeros((256, 256, 4), dtype="u1")
        tile[40:180, 51:205] = [60, 127, 43, 255]
        tile[180:236, 121:129] = [34, 52, 74, 255]
        normal = np.empty((256, 256, 3), "u1")
        normal[:] = [255, 128, 128]
        masks = np.zeros_like(tile)
        masks[40:180, 51:205] = [156, 162, 240, 255]
        args = (tile, normal, masks, np.array([9., 18.]), 3)
        rgb, tangent, surface = bark.leaf_detail(*args)
        np.testing.assert_array_equal(rgb, bark.leaf_detail(*args)[0])
        self.assertEqual(rgb.shape, (512, 512, 4))
        self.assertLess(abs((rgb[..., 3] > 104).mean() - (tile[..., 3] > 104).mean()), .028)
        self.assertTrue(np.all(rgb[385:440, 247:254] == [34, 52, 74, 255]))
        self.assertFalse(surface[385:440, 247:254, 0].any())
        self.assertFalse(rgb[:50, :, 3].any())
        self.assertGreater(tangent[130:310, 120:390, 1].std(), 12.)

    def test_trunk_seam_taper_normals_and_atlas_padding(self):
        for i in range(8):
            pos, normals, uv, indices = bark.stem([.08, .03], .17, -.5, 2., 6., i)
            rings = pos.reshape(-1, 7, 3)
            np.testing.assert_allclose(rings[:, 0], rings[:, -1], atol=1e-6)
            self.assertLess(rings[0, 0, 1], -1.)
            self.assertGreater(np.ptp(rings[1, :, 0]), np.ptp(rings[-1, :, 0]))
            self.assertTrue(np.all(uv[:, 1] > .75))
            self.assertTrue(np.all((uv[:, 0] > i/8) & (uv[:, 0] < (i+1)/8)))
            np.testing.assert_allclose(np.linalg.norm(normals, axis=1), 1., atol=1e-5)
            a, b, c = pos[indices].reshape(-1, 3, 3).transpose(1, 0, 2)
            face = np.cross(b-a, c-a)
            self.assertTrue(np.all(np.sum(face * normals[indices[::3]], axis=1) > 0))

    def test_leaf_duff_turns_all_maps_and_the_normal_basis_together(self):
        def plane(fill):
            return np.full((16, 16), fill, "f")
        rgb = np.dstack((plane(173), plane(97), plane(15)))
        normal = np.dstack((plane(143), plane(169)))
        h = plane(101)
        h[2:4, 6:8] += 57
        soil = (rgb*.5, normal*0+127.5, plane(91), plane(255), plane(96))
        maps = island_materials.leaf_duff((rgb, normal, plane(160), plane(143), h), soil)
        # A quarter turn preserves the 2x2 leaf and the 1.26 m repeat.
        # All maps must agree on the same single leaf.
        for channel in (maps[0][..., 0], maps[2], -maps[3], maps[4]):
            np.testing.assert_array_equal(channel == channel.max(), np.rot90(h) > 101)
        self.assertGreater(maps[1][8, 2, 0], 127.5)
        self.assertLess(maps[1][8, 2, 1], 127.5)

    def test_scanned_floor_dimensions_match_displacement_and_parallax(self):
        import re
        shader = (TOOLS.parent / "engine/shaders/terrain_grain.hlsli").read_text(encoding="utf-8")

        def values(name):
            line = re.search(rf"{name}\s*=\s*float4\(([^)]+)\)", shader).group(1)
            return [float(s.strip().rstrip('f')) for s in line.split(',')]

        for field in ("Period", "Depth"):
            grass, _, leaf, _ = values("Alpine" + field)
            self.assertEqual(grass, getattr(island_materials, "TURF_" + field.upper()))
            self.assertEqual(leaf, getattr(island_materials, "LEAF_" + field.upper()))
        self.assertEqual(island_materials.TURF_PERIOD / 2, 1.)
        self.assertEqual(island_materials.LEAF_PERIOD, 1.26)

    def test_root_collar_and_moss_wrap_in_the_existing_atlas(self):
        for i in range(8):
            pos, normals, _, indices = bark.stem([.08, .03], .17, -.5, 2., 6., i)
            self.assertLessEqual(len(pos)+24, 64)
            self.assertLessEqual(len(indices)//3+12, 96)
            roots = pos.reshape(-1, 7, 3)[1]
            self.assertTrue(np.all((roots[:, 1] > 0) & (roots[:, 1] < .16)))
            radii = np.linalg.norm(roots[:-1, ::2], axis=1)
            self.assertTrue(np.all(radii[::2] > 1.7*radii[1::2]))
            np.testing.assert_allclose(normals.reshape(-1, 7, 3)[:, 0],
                                       normals.reshape(-1, 7, 3)[:, -1], atol=1e-6)

        normal = np.empty((1024, 480, 3), 'u1')
        normal[:] = [255, 128, 128]
        channel = np.full((1024, 480), 215, 'u1')
        base = np.full_like(normal, 90)
        base[:, :, 0] = np.arange(480) % 256
        wood = (base, normal, channel)
        moss = (base, normal, channel//2, channel, channel)
        original = bark.root_material(wood, None, 2)
        mixed = bark.root_material(wood, moss, 2)
        for before, after in zip(original, mixed):
            np.testing.assert_array_equal(before[:500], after[:500])
            np.testing.assert_array_equal(after[:, :32], after[:, 480:])
        self.assertTrue(np.all(mixed[2][-1] < original[2][-1]))
        self.assertTrue(np.all(mixed[3][-1] < original[3][-1]))

    def test_talus_plates_follow_the_grade_more_closely_than_blocks(self):
        from scipy.spatial.transform import Rotation
        grade = np.array([-.07, .63])
        normal = np.array([-grade[0], 1., -grade[1]])
        normal /= np.linalg.norm(normal)
        for yaw in (0., 2., -2.95):
            dots = []
            for aspect in (.20, .36, .52):
                rotation = island.bed_rotation(yaw, island.talus_grade(grade, aspect))
                up = Rotation.from_quat(rotation).apply([0., 1., 0.])
                dots.append(float(up @ normal))
            self.assertGreater(dots[0], .998)
            self.assertTrue(dots[0] > dots[1] > dots[2] > normal[1])
        np.testing.assert_allclose(island.talus_grade([0., 0.], .20), [0., 0.])

    def test_grass_seats_the_referenced_roots_and_preserves_existing_sink(self):
        # A tuft whose pivot touches the bed can still be floating at its
        # downhill end. The unused vertex would mask this gap.
        v = np.array([[0., 0., 1.], [0., 0., 2.], [0., 1., 1.], [0., -1., 0.]])
        shape = v, np.array([0, 1, 2])
        rot = island.bed_rotation(np.pi/2, (0., 0.))
        def bed(p):
            return 5. - .1*p[:, 0]
        self.assertAlmostEqual(island.seat_grass(shape, (0., 5., 0.), (2., 1., 2.), rot, bed), 4.78)
        self.assertAlmostEqual(island.seat_grass(shape, (0., 4.7, 0.), (2., 1., 2.), rot, bed), 4.7)

    def test_tilted_logs_and_stumps_keep_ground_contact(self):
        rotation = island.bed_rotation(0., (.25, 0.))
        def bed(p):
            return 15.+p[:, 0]*.25

        v = np.array([[-.6, 0., 0.], [.6, .35, 0.], [0., .1, 0.]])
        for y in (11., 19.):
            settled = island.settle_prop(v, (0., y, 0.), (2., 2., 2.), rotation, bed)
            from scipy.spatial.transform import Rotation
            p = Rotation.from_quat(rotation).apply(v*2)
            offset = p[:, 1]+settled-bed(p[:, ::2])
            self.assertLessEqual(offset.min(), -.159)
            self.assertGreaterEqual(offset.max(), .159)
        stable = island.settle_prop(v, (0., 14.7, 0.), (2., 2., 2.), rotation, bed)
        self.assertAlmostEqual(stable, 14.7)
        thin = np.array([[0., 0., 0.], [0., .1, 0.]])
        self.assertAlmostEqual(island.settle_prop(thin, (0., 16., 0.), (1., 1., 1.),
                                                  [0, 0, 0, 1], bed), 14.95)

    def test_windthrow_uses_closed_woods_and_keeps_existing_sites(self):
        forest = np.zeros((64, 64), "f")
        forest[30:44, 17:26] = 170
        sand = np.zeros_like(forest)
        def place(timber):
            return set(island.scatter(np.full_like(forest, 450), forest, self.route, False,
                                      sand=sand, snow_line=1650, timber=timber))
        existing = place(())
        extra = place(island.TIMBER)
        self.assertLess(existing, extra)
        self.assertEqual({*island.TIMBER, "woodfern"}, {r[0] for r in extra-existing})
        self.assertEqual(place({"twig"}), existing | {r for r in extra if r[0] == "twig"})
        stumps = [r for r in extra if r[0] == "snag"]
        for fern in (r for r in extra-existing if r[0] == "woodfern"):
            self.assertTrue(any(.28*s[5] < np.hypot(s[1]-fern[1], s[3]-fern[3]) < 5
                                for s in stumps))
        sand.fill(255.)
        self.assertFalse(any(r[0] in island.TIMBER for r in place(island.TIMBER)))

    def test_wind_deposits_avoid_course_woodland_water_and_steep_rock(self):
        source = np.full((160,160), 43., "f")
        source[:, :12] = 30.
        source[:, -18:] += 7*np.arange(18)
        clear = np.zeros_like(source)
        clear[:18] = 1.
        sand = np.full((320,320), 255, "u1")
        sand[-44:] = 0
        trees = np.zeros_like(sand)
        trees[44:90] = 128
        def form():
            height = source.copy()
            dunes.sculpt(height, sand, trees, clear, self.route, 29., span=1600.)
            return height-source
        delta = form()
        np.testing.assert_array_equal(delta, form())
        self.assertGreater(delta.max(), 2.5)
        self.assertLess(delta.min(), -.25)
        for area in (delta[:18], delta[22:45], delta[-22:], delta[:, :12],
                     delta[:, -17:], delta[:80, 71:89]):
            self.assertFalse(area.any())

    def test_swash_profile_excludes_lakes_routes_woods_and_hard_shores(self):
        # A long beach with an isolated, below-tide basin inland.
        n = 160
        source = np.full((n, n), 44., "f")
        source[:15] = np.arange(15)[:, None]*3.+13.
        source[88:97, 89:101] = 27.
        sand = np.full_like(source, 255, dtype="u1")
        shade = np.zeros_like(sand)
        sand[:, :14] = 0
        shade[:, 15:26] = 100
        clear = np.zeros_like(source)
        clear[:, 32:43] = 1.
        ocean = dunes.exterior_sea(source, 29.)
        coast = dunes.coast_crossings(source, ocean, 29.)
        np.testing.assert_array_equal(coast[:, 0], np.arange(n))
        np.testing.assert_allclose(coast[:, 1], 5.+1./3.)

        def form():
            bed = source.copy()
            dunes.foreshore(bed, sand, shade, clear, self.route, 29., span=1600.)
            np.testing.assert_array_equal(bed <= 29., source <= 29.)
            return source-bed
        cut = form()
        self.assertGreater(float(cut[7, 120:].mean()), 1.)
        self.assertGreaterEqual(float(cut.min()), 0.)
        self.assertLessEqual(float(cut.max()), 8.5)
        for area in (cut[:6], cut[15:], cut[:, :14], cut[:, 15:26], cut[:, 32:43], cut[:, 67:93]):
            self.assertFalse(area.any())
        np.testing.assert_array_equal(cut, form())
        # No exterior sea means there is no wave-cut profile.
        source[:6] = 35.
        self.assertFalse(form().any())

    def test_strand_only_places_wrack_at_sea_and_rock_in_open_sand(self):
        field = np.full((256,256), 30.2, "f")
        field[:, :10] = 28.
        field[132:, 18:175] = 49.
        field[72:82, 195:212] = 28.  # landlocked
        sand = np.full_like(field, 255., dtype="u1")
        canopy = np.zeros_like(sand)
        def sites():
            return list(dunes.strand_sites(field, sand, canopy, self.route, 0., 29.,
                                           wood=True, rocks=True))
        rows = sites()
        self.assertEqual({row[0] for row in rows}, {"wrack", "shelf"})
        for kind, x, y, z, _, size, _ in rows:
            if kind == "wrack":
                self.assertLess(x, -17500.)
            self.assertGreater(island.route_clearance(x, z, self.route), 90.+size)
        canopy[:, :64] = 180
        self.assertEqual([r for r in sites() if r[1] > 0], [r for r in rows if r[1] > 0])
        sand.fill(0)
        self.assertEqual(sites(), [])

    def test_pavement_preserves_parent_rocks_and_rejects_wet_or_shaded_sand(self):
        field = np.full((96, 96), 63., "f")
        sand = np.full_like(field, 224, dtype="u1")
        canopy = np.zeros_like(sand)

        def place(extra):
            return list(dunes.strand_sites(field, sand, canopy, self.route, .1, 29.,
                                           wood=False, rocks=True, pavement=extra))

        before, after = place(False), place(True)
        self.assertEqual(before, [row for row in after if row[0] == "shelf"])
        fragments = [row for row in after if row[0] == "pavement"]
        self.assertTrue(fragments)
        self.assertEqual(len(fragments), len({(r[1], r[3]) for r in fragments}))
        for _, x, y, z, _, size, stretch in fragments:
            self.assertGreater(island.route_clearance(x, z, self.route), 90.+size)
            self.assertGreater(y, 31.35)
            self.assertLess(stretch, 1.)
        canopy.fill(255)
        self.assertFalse(place(True))
        canopy.fill(0)
        field.fill(30.)
        self.assertFalse(place(True))

    def test_ripple_normals_match_wrapped_displacement(self):
        shape = (128,128)
        _, n, h, rough = island_materials.wind_ripples(
            np.full((*shape,3), 165, "u1"), np.full((*shape,2), 128, "u1"),
            np.full(shape, 142, "u1"), np.full(shape, 217, "u1"))
        for k, axis in enumerate((1, 0)):
            gradient = np.roll(h.astype(float), -1, axis)-np.roll(h, 1, axis)
            self.assertLess(np.corrcoef(gradient.ravel(), n[:,:,k].ravel())[0,1], -.93)
        self.assertGreater(np.ptp(rough), 12)
        # A visible wind crest and a hollow fit within the 75 mm POM range.
        self.assertGreater(np.ptp(h)*.075/255., .025)
        self.assertGreater(h.min(), 0)
        self.assertLess(h.max(), 255)

    def test_strand_clears_canopy_without_repainting_route_or_holes(self):
        image = np.full((2, 3, 4), [0, 132, 255, 17], dtype="u1")
        x = np.array([0., 500., 700.])
        z = np.array([[-10.], [-80.]])
        result = island.lowland_mask(image, x, z, np.full((2, 3), 49.), self.route)
        np.testing.assert_array_equal(result[:, 0], image[:, 0])
        np.testing.assert_array_equal(result[:, 1:, 1], 0)
        np.testing.assert_array_equal(result[:, :, 3], 17)

    def test_plant_eligibility_follows_final_cell_and_snow_line(self):
        def generate(level, dry):
            f = np.full((32, 32), level, dtype="f")
            return list(island.scatter(f, np.full_like(f, 140), self.route,
                                       sand=np.full_like(f, dry), snow_line=1650))
        meadow = generate(400, 0)
        self.assertEqual(meadow, generate(400, 0))
        self.assertTrue({"shrub", "moraine", "woodfern"} <= {item[0] for item in meadow})
        for _, x, _, z, _, size, _ in meadow:
            self.assertGreater(island.route_clearance(x, z, self.route), 42 + size)
        for level, dry in [(400, 255), (1250, 0)]:
            kinds = {item[0] for item in generate(level, dry)}
            self.assertTrue(kinds.isdisjoint({"shrub", "fern", "grass", "woodfern"}))

    def test_close_plant_bed_uses_rendered_diagonal_and_bump_height(self):
        field = np.zeros((4096, 4096), dtype="f")
        field[2048:, 2048:] = 100
        step = 1000/128
        xz = np.array([[.25, .25], [.75, .75], [.5, .5]])*step
        samples = island.near_ground(field, xz, 0, 0)
        # 25,50,50,100 at grid corners. The diagonal is flat at 50.
        np.testing.assert_allclose(samples, [37.5, 75, 50])
        p = np.array([[0, 0], [4, 2], [-19000, 14000]])
        bump = island.bump_field(p)
        np.testing.assert_allclose(bump, [.723220, .888756, .753007], atol=.000002)
        field.fill(80.)
        np.testing.assert_allclose(island.near_ground(field, p, .48, 29), 80+.48*bump)
        np.testing.assert_array_equal(island.near_ground(field, p, .48, 80), [80]*3)

    def test_stems_avoid_larger_rock_even_if_smaller_stone_is_closer(self):
        def site(kind, x, size):
            return kind, x, 501., 12., 0., size, 1.

        small = site("moraine", 0., .65)
        large = site("moraine", 2.5, 4.)
        fern = site("woodfern", .75, .91)
        stump = site("wood", 4.5, 2.)
        sorrel = site("oxalis", -.50, .33)
        sites = [fern, small, stump, large, sorrel]
        self.assertEqual(list(island.clear_rock_footprints(sites)), [small, large, sorrel])
        self.assertEqual(list(island.clear_rock_footprints([fern])), [fern])

    def test_ground_herbs_require_shade_and_non_sandy_soil(self):
        def kinds(level, canopy, sand):
            f = np.full((32, 32), level, dtype="f")
            return {row[0] for row in island.scatter(
                f, np.full_like(f, canopy), self.route, False, sand=np.full_like(f, sand),
                snow_line=1650, oxalis=True)}
        self.assertIn("oxalis", kinds(420, 160, 94))
        for args in ((420, 0, 0), (930, 160, 94), (420, 160, 150)):
            self.assertNotIn("oxalis", kinds(*args))

    def test_painting_one_grove_does_not_move_distant_plants(self):
        canopy = np.zeros((128, 128), dtype="f")
        canopy[44:49, 40:48] = 170
        canopy[74:82, 88:94] = 175

        def place():
            return set(island.scatter(np.full_like(canopy, 450), canopy, self.route, False,
                                      sand=np.zeros_like(canopy), snow_line=1650, oxalis=True))

        before = place()
        canopy[44:49, 40:48] = 0
        after = place()
        self.assertTrue(any(r[1] < 0 for r in before))
        self.assertTrue(any(r[1] > 0 for r in after))
        self.assertEqual({r for r in before if r[1] > 0}, after)

    def test_variant_and_label_survive_reordering_and_insertion(self):
        palette = {"bank": ["granite", "basalt"]}
        groups = {"granite": [("g1", "rock"), ("g2", "rock")], "basalt": [("b", "cliff")]}
        def at(x):
            return island.prototype_at("bank", x, 300.25, palette, groups)
        first = {x: at(x) for x in range(-9, 10)}
        self.assertEqual(len({entry[0] for entry in first.values()}), len(first))
        self.assertEqual({entry[1] for entry in first.values()}, set(groups))
        again = {x: at(x) for x in range(19, -10, -1)}
        self.assertEqual(first, {x: again[x] for x in first})

    def test_inland_gravel_bar_respects_lake_level_sand_and_snow(self):
        # A horizontal lake 3 km long, well to the east of the rolling course.
        course = ((4100., 0., 350., 150.), (7100., 0., 350., 150.))
        axis = (np.arange(512, dtype=float)+.5)*(40000./512)-20000
        bed = np.broadcast_to((350. + .32*(abs(axis)-150.))[:, None], (512, 512)).copy()
        levels = np.full((32, 32), round((350+512)*65535/5120), dtype="u2")

        def place(dry, line):
            with patch.object(island, "COURSES", (course,)):
                return list(island.bank_scatter(bed, levels, np.full((16,16), dry),
                                                self.route, line, 0, 29., tall_grass=True))

        rows = place(0, 1550.)
        self.assertTrue({"cobble", "driftwood", "bankgrass"} <= {r[0] for r in rows})
        self.assertEqual(rows, place(0, 1550.))
        # A local edit removes a section of beach on both sides. All
        # later sites must retain their exact offsets, angles and sizes.
        bed[:, 312:320] += 120
        raised = place(0, 1550.)
        bed[:, 312:320] -= 120
        self.assertNotEqual(rows, raised)
        self.assertEqual([r for r in rows if r[1] > 5400], [r for r in raised if r[1] > 5400])
        waterline = float(levels[0, 0]) * (5120./65535.) - 512.
        for kind, _, h, z, _, size, _ in rows:
            if kind == "bankgrass":
                self.assertGreater(h - waterline, .84)
                self.assertLess(h - waterline, 4.8)
            self.assertLess(abs(abs(z)-150.), 16.)
            self.assertLess(size, 4.)
        for args in ((255, 1550.), (0, 900.)):
            self.assertNotIn("bankgrass", {r[0] for r in place(*args)})

    def test_rapid_outcrops_exclude_bank_plants_and_keep_lowland_water_open(self):
        # A sloping channel with two exposed bars. Water heights here are
        # encoded exactly as in the placement atlas.
        course = ((4100., 0., 850., 150.), (6100., 0., 350., 150.))
        axis = (np.arange(512, dtype=float)+.5)*(40000./512)-20000
        level = np.clip(850. - .25*(axis-4100.), 50., 1100.)
        bed = level[None, :] + .20*(abs(axis[:, None])-86.)
        levels = np.broadcast_to(np.round((level+512)*65535/5120), bed.shape).astype("u2")
        sand = np.zeros((16,16), "u1")
        with patch.object(island, "COURSES", (course,)):
            ledges = list(island.ledge_scatter(bed, levels, self.route, 0., 29.))
            self.assertGreater(len(ledges), 20)
            self.assertEqual(ledges, list(island.ledge_scatter(bed, levels, self.route, 0., 29.)))
            for kind, x, h, z, _, size, rise in ledges:
                self.assertEqual(kind, "ledge")
                self.assertGreater(size, 5.)
                self.assertLessEqual(size, 22.)
                self.assertGreaterEqual(rise, .26)
                self.assertLessEqual(rise, .53)
                self.assertGreater(h - (850. - .25*(x-4100.)), -.048*size-.05)
            rapid = list(island.rapid_scatter(bed, levels, self.route, 0., 29.))
            self.assertTrue(len(rapid) > 40)
            self.assertEqual(rapid, list(island.rapid_scatter(bed, levels, self.route, 0., 29.)))
            bank = list(island.bank_scatter(bed, levels, sand, self.route, 2000., 0., 29.,
                                            tall_grass=True, flotsam=True))
            self.assertEqual({row[0] for row in bank}, {"cobble"})
        for kind, x, h, z, _, size, _ in rapid:
            self.assertEqual(kind, "rapid")
            self.assertLessEqual(size, 11.6)
            self.assertGreater(h - (850. - .25*(x-4100.)), -.31*size-.05)
        flat = ((4100., 0., 350., 150.), (6100., 0., 350., 150.))
        with patch.object(island, "COURSES", (flat,)):
            self.assertEqual(list(island.rapid_scatter(bed, levels, self.route, 0., 29.)), [])
            self.assertEqual(list(island.ledge_scatter(bed, levels, self.route, 0., 29.)), [])

    def test_scanned_pebbles_follow_top_surface_and_keep_maps_registered(self):
        # The lower layer is intentionally submitted after the upper one.
        v = np.array([[-1, 0, -1], [1, 0, -1], [0, 0, 1],
                      [-1, 1, -1], [1, 1, -1], [0, 1, 1]], dtype="f")
        stamp = island_materials.stone_stamp(v, np.array([3, 4, 5, 0, 1, 2]))
        self.assertEqual(stamp[40, 40], 1.)
        self.assertFalse(stamp[0].any())
        with self.assertRaises(ValueError):
            island_materials.stone_stamp(v[:3], np.array([0, 1, 2]))
        tint = island.waterworn_stone(v)
        self.assertLess(float(tint[0, 0]), float(tint[-1, 0]))
        self.assertTrue((tint[:, 3] == 1.).all())
        tile = np.full((256, 256), 128, "u1")
        maps = (np.repeat(tile[:, :, None], 3, axis=2), np.repeat(tile[:, :, None], 2, axis=2),
                tile, tile, tile)
        test = island_materials.gravel_caps([stamp], *maps)
        for before, after in zip(maps, test):
            self.assertEqual(before.shape, after.shape)
            self.assertEqual(before.dtype, after.dtype)
            self.assertTrue((before == 128).all())
            self.assertFalse(np.array_equal(before, after))
        _, n, height, rough, cavity = test
        self.assertLess(float(rough[height > 170].mean()), 100.)
        self.assertTrue((cavity < 125).any())
        self.assertLess(np.linalg.norm(n.astype("f")-127.5, axis=2).max(), 121.)

        dry = island_materials.gravel_caps([stamp], *maps, bed="pasture")
        self.assertLess((dry[2] > 140).sum(), (height > 140).sum())
        self.assertGreater((dry[2] > 140).sum(), 0)
        self.assertGreater(dry[3].min(), rough.min())
        raised = np.full_like(tile, 182)
        pads = island_materials.gravel_caps([stamp], *maps[:2], raised, tile, tile, bed="pasture")
        np.testing.assert_array_equal(pads[2], raised)
        crests = island_materials.gravel_caps([stamp], *maps[:2], raised, tile, tile, bed="dune")
        np.testing.assert_array_equal(crests[2], raised)
        hollows = np.full_like(tile, 96)
        lag = island_materials.gravel_caps([stamp], *maps[:2], hollows, tile, tile, bed="dune")
        self.assertGreater((lag[2] > 110).sum(), 0)

        # Minute fragments straddling a high ripple become buried on
        # the high side, including those wrapping around the tile edges.
        ridged = hollows.copy()
        ridged[:, ::3] = 184
        maps2 = (*maps[:2], ridged, tile, tile)
        ridge = island_materials.gravel_caps([stamp], *maps2, bed="dune")
        # Ambient shading extends past the edge, mineral colour does not.
        tint_range = np.ptp(ridge[0], axis=2)
        self.assertEqual(tint_range[:, ::3].max(), 0)
        self.assertGreater(tint_range[:, 1::3].max(), 0)
        repeat = island_materials.gravel_caps([stamp], *maps2, bed="dune")
        for a, b in zip(ridge, repeat):
            np.testing.assert_array_equal(a, b)

    def test_wet_bank_uses_seated_rim_and_shares_upper_lichen(self):
        class Model:
            doc = {"meshes": [{"name": "granite", "primitives": [{
                "attributes": {"POSITION": 4, "NORMAL": 5, "TEXCOORD_0": 6, "COLOR_0": 7},
                "indices": 8, "material": 9}]}]}
            colors = []

            def accessor(self, data):
                self.colors.append(data)
                return 10

        model = Model()
        shape = np.array([[0., 0., 0.], [0., .6, .2], [0., 1., .3]], "f")
        rim = np.array([[0., 1.], [1., 1.], [1., 2.], [0., 2.]])
        feet = [({"mesh": 0}, rim+[i, 0.], shape) for i in [0., 2., 4., 6.]]
        rules = {"bank": set()}
        # The first two rims mostly touch water. One dipping corner of
        # the third must stay dry. The last lies on the coast.
        def water(data, p, sea):
            return np.where(p[:, 0] < 6., 150., sea)

        def bed(p):
            x, z = p.T
            edge = ((x < 4.) & ((x % 2. == 0.) | (z == 1.))) | ((x == 4.) & (z == 1.))
            return np.where(x < 6., np.where(edge, 150.25, 151.), 29.1)

        with patch("island_waters.water_at", side_effect=water) as query:
            island.damp_bank_feet(model, feet, rules, b"", bed, 29.)
            query.assert_called_once()
        self.assertEqual([node["mesh"] for node, *_ in feet], [1, 1, 0, 0])
        self.assertEqual(rules["bank"], {0, 1})
        original, damp = [m["primitives"][0] for m in model.doc["meshes"]]
        self.assertEqual(original["attributes"]["COLOR_0"], 7)
        self.assertEqual(damp, dict(original, attributes=dict(original["attributes"], COLOR_0=10)))
        wet, = model.colors
        dry = island.bank_contact_tint(shape)
        self.assertTrue((wet[:2, :3] < dry[:2, :3]).all())
        np.testing.assert_array_equal(wet[-1], dry[-1])
        np.testing.assert_array_equal(wet[:, 3], dry[:, 3])

    def test_spray_distinguishes_dry_rock_and_reuses_all_three_maps(self):
        import island_waters
        def instance(x, y):
            return dict(mesh=0, translation=[x, y, 0.], scale=[10., 4., 10.],
                        rotation=[0., 0., 0., 1.])
        dry, foot, flank = instance(0., 102.), instance(0., 100.5), instance(0., 101.8)
        response = dict(baseColorTexture=dict(index=7), metallicRoughnessTexture=dict(index=8),
                        metallicFactor=0, roughnessFactor=1.)
        doc = dict(materials=[dict(name="granite", normalTexture=dict(index=9), pbrMetallicRoughness=response)],
                   meshes=[dict(name="shelf", primitives=[dict(indices=0, material=0, attributes=dict(POSITION=1))])])
        # Only the tilted edge of the last rock reaches the spray.
        flank["rotation"] = [0., 0., .5, np.sqrt(.75)]
        rules = {"ledge": {0}}
        placement = [("ledge", n) for n in (dry, foot, flank)]
        with patch.object(island_waters, "water_at", side_effect=lambda _, q, sea: np.full(len(q), 100.)):
            island.spray_materials(doc, placement, rules, b"", 29.)
        self.assertEqual([n["mesh"] for _, n in placement], [0, 1, 1])
        self.assertEqual(rules["ledge"], {0, 1})
        original, wet = doc["materials"]
        self.assertEqual(original["pbrMetallicRoughness"]["roughnessFactor"], 1.)
        self.assertLess(wet["pbrMetallicRoughness"]["roughnessFactor"], 1.)
        self.assertEqual(original["normalTexture"], wet["normalTexture"])
        for attr in ("baseColorTexture", "metallicRoughnessTexture"):
            self.assertEqual(response[attr], wet["pbrMetallicRoughness"][attr])
        self.assertEqual(doc["meshes"][1]["primitives"][0]["attributes"], dict(POSITION=1))
        self.assertEqual(doc["meshes"][1]["primitives"][0]["material"], 1)

    def test_wet_only_stones_drop_unused_dry_mesh_per_placement_rule(self):
        doc = dict(meshes=[dict(name="granite", primitives=[dict(material=0)])],
                   materials=[dict(name="stone", pbrMetallicRoughness={})])
        placement = [("lakeshard", dict(mesh=0)), ("shoal", dict(mesh=0)),
                     ("lakeshard", dict(mesh=0))]
        rules = {"lakeshard": {0, 7}, "shoal": {0}}
        with patch.object(island, "splash_zone", return_value=[True, False, True]):
            island.spray_materials(doc, placement, rules, b"", 29.)
        self.assertEqual(rules, {"lakeshard": {1, 7}, "shoal": {0}})
        self.assertEqual([n["mesh"] for _, n in placement], [1, 0, 1])

    def test_native_shelf_upgrades_one_scan_in_place_and_preserves_its_uvs(self):
        with tempfile.TemporaryDirectory() as work:
            library = Path(work)
            prototypes = library/"prototypes/ledge"
            (prototypes/"painted").mkdir(parents=True)
            a, b = "Aset_rock_granite_M_ab", "Aset_rock_granite_M_abc"
            for name in (a, b):
                (prototypes/(name+"_LOD3-0.npz")).touch()
            original = island.ledge_prototypes(library, "basalt")
            better = prototypes/"painted"/(b+"_LOD0-0.npz")
            better.touch()
            with self.assertRaisesRegex(ValueError, "Incomplete river shelf"):
                island.ledge_prototypes(library, "basalt")
            maps = library/"sources"/b
            maps.mkdir(parents=True)
            for channel in ("Diffuse", "nor_gl", "Rough"):
                (maps/(channel+".png")).touch()
            self.assertEqual(island.ledge_prototypes(library, "basalt"), [original[0], (better, b)])
            v = np.ones((3, 8), "f")
            v[:, 1] = [0., .18, .4]
            v[:, 6:] = [[.1, .2], [.17, .9], [.69, .02]]
            projected = v.copy()
            uv = v[:, 6:].copy()
            native = island.finish_ledge(v, native=True)
            island.finish_ledge(projected, native=False)
            np.testing.assert_array_equal(v[:, 6:], uv)
            np.testing.assert_allclose(projected[:, 6:], uv*2.35)
            np.testing.assert_array_equal(v[:, :6], projected[:, :6])
            self.assertGreater(native[2, 0], native[0, 0])

    def test_ledge_atlas_uses_the_matching_tangent_vectors(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            key = "Aset_rock_granite_M_a_8K"
            def channel(name, bgr):
                image = np.full((16, 16, 3), bgr, dtype="u1")
                self.assertTrue(cv2.imwrite(str(folder/(name+".jpg")), image))
            channel(key+"_Albedo", (85, 90, 100))
            channel(key+"_Roughness", (155, 155, 155))
            channel("Other_Normal_LOD0", (200, 80, 60))
            with self.assertRaisesRegex(ValueError, "Missing LOD0"):
                island_wayside.material_from_scan(folder, folder, atlas=key)
            channel(key+"_Normal_LOD0", (200, 168, 60))
            resize = cv2.resize
            with patch.object(cv2, "resize", side_effect=lambda a, size, **kw: resize(a, (8, 8) if size else None, **kw)):
                island_wayside.material_from_scan(folder, folder, atlas=key)
            self.assertEqual(cv2.imread(str(folder/"Rough.png")).shape[:2], (4, 4))
            # Stored BGR has positive tangent Y and negative tangent X.
            normals = cv2.imread(str(folder/"nor_gl.png")).astype("f")/127.5-1.
            np.testing.assert_allclose(np.linalg.norm(normals, axis=2), 1., atol=.008)
            self.assertGreater(float(normals[:, :, 1].min()), .31)
            self.assertLess(float(normals[:, :, 2].max()), -.52)

    def test_scanned_cobbles_preserve_scale_and_have_complete_maps(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            bank = root / "prototypes/wash/painted"
            bank.mkdir(parents=True)
            self.assertEqual(island.wash_stones(root), [])
            key = "Aset_rock_granite_S_small"
            mesh = bank / (key + "_LOD0-0.npz")
            np.savez(mesh, extentMetres=np.float32(.27))
            with self.assertRaisesRegex(ValueError, "Incomplete cobble"):
                island.wash_stones(root)
            atlas = root / "sources" / key
            atlas.mkdir(parents=True)
            for layer in ("Diffuse.png", "nor_gl.png", "Rough.png"):
                (atlas / layer).touch()
            stones = island.wash_stones(root)
            self.assertEqual(stones[0][:2], (mesh, key))
            variant, size = island.cobble_variant(stones, -125., 3., 1.8)
            self.assertAlmostEqual(size, 1.86*.27)
            self.assertEqual(variant, ("wash", mesh, key))
            np.savez(mesh, extentMetres=np.float32(np.nan))
            with self.assertRaisesRegex(ValueError, "Bad cobble extent"):
                island.wash_stones(root)

    def test_different_sizes_use_different_cobbles_without_advancing_a_stream(self):
        scans = [(Path(name), name, width) for name, width in
                 (("pebble", .24), ("chipped", .65), ("polished", .72), ("dark", .79))]
        def pick(x):
            return island.cobble_variant(scans, x, 12., 1.4)
        picks = [pick(i) for i in range(60)]
        self.assertEqual(picks[::-1], [pick(i) for i in range(59, -1, -1)])
        self.assertEqual({variant[2] for variant, _ in picks}, {"chipped", "polished", "dark"})
        self.assertTrue(all(.64*1.4 <= size <= 1.4 for _, size in picks))

    def test_cobble_stager_keeps_the_native_atlas_and_limits_texture_size(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            store = root / "scans/chip"
            store.mkdir(parents=True)
            prefix = "Aset_rock_granite_S_chip"
            mesh = root / (prefix + "_LOD0-0.npz")
            np.savez(mesh, extentMetres=np.float32(.36))
            (store / (prefix + "_8K_Albedo.jpg")).touch()
            with patch.object(island_wayside, "material_from_scan") as stage:
                island_wayside.stage_river_rocks(root, root/"scans", root, kind="wash")
                stage.assert_called_once_with(store, root/"sources"/prefix, atlas=prefix+"_8K", side=1024)
            self.assertEqual(mesh.read_bytes(), (root/"prototypes/wash/painted"/mesh.name).read_bytes())
            for size in ("M", "X"):
                name = prefix.replace("_S_", f"_{size}_")
                (root / (name+"_LOD0-0.npz")).write_bytes(mesh.read_bytes())
                (store / (name+"_8K_Albedo.jpg")).touch()
            with patch.object(island_wayside, "material_from_scan") as stage:
                island_wayside.stage_river_rocks(root, root/"scans", root, kind="bank")
                self.assertEqual(stage.call_count, 3)
                for size, limit in (("S", 1024), ("M", 1024), ("X", 2048)):
                    name = prefix.replace("_S_", f"_{size}_")
                    stage.assert_any_call(store, root/"sources"/name, atlas=name+"_8K", side=limit)
            self.assertEqual(mesh.read_bytes(), (root/"prototypes/bank/painted"/mesh.name).read_bytes())

    def test_strand_folds_a_thin_cut_into_the_sand_without_stretching_the_crown(self):
        # A long exposed wall, four triangles around a raised centre.
        v = np.ones((5, 8), "f")
        v[:, :3] = [[-.5, 0., 0.], [.5, 0., 0.], [.5, .36, 0.], [-.5, .36, 0.], [0., .18, .16]]
        v[:, 3:6] = [0., 0., 1.]
        v[:, 6:] = v[:, :2]
        uv = v[:, 6:].copy()
        ids = np.asarray([0,1,4, 1,2,4, 2,3,4, 3,0,4], dtype="u4")
        island.shape_strand(v, ids)
        np.testing.assert_array_equal(v[:, 6:], uv)
        np.testing.assert_allclose(np.linalg.norm(v[:, 3:6], axis=1), 1., atol=1e-5)
        self.assertAlmostEqual(float(np.ptp(v[:, 0])), 1., places=5)
        self.assertGreater(float(v[4, 1]), .13)
        self.assertLess(float(v[4, 1]), .23)
        self.assertLess(float(v[:4, 1].max()), -.22)

    def test_strand_scans_respect_the_soil_and_source_extent(self):
        rocks = [("small", "granite", 1.24), ("medium", "basalt", 2.92)]
        wood = [("log", "bark", 1.96)]
        walls = [("wall", "igneous", 19.6)]
        sand = np.zeros((128,128), dtype="u1")
        sand[:, 64:] = 245
        sites = [("coast", 800., 34., 1., 0., 18., 1.),
                 ("shingle", -800., 38., 1., 0., 4.4, 1.),
                 ("shingle", 800., 38., 1., 0., 4.4, 1.),
                 ("wrack", 1200., 31., 3., 0., 3.6, 1.),
                 ("coast", 2100., 41., 3., 0., 1.35, 1.),
                 ("shingle", 2100., 171., 3., 0., 2.35, 1.),
                 ("shrub", 1600., 45., 2., 0., 2., 1.)]
        scans = rocks, wood, walls
        variants = dunes.beach_variants(sites, sand, 29., scans)
        self.assertEqual(variants, dunes.beach_variants(reversed(sites), sand, 29., scans))
        self.assertEqual(len(variants), 4)
        self.assertEqual(variants["coast", 800., 1.], (("strandrib", "wall", "igneous"), 18.))
        self.assertEqual(variants["shingle", 800., 1.], (("tidestone", "medium", "basalt"), 4.4))
        self.assertEqual(variants["wrack", 1200., 3.], (("jetsam", "log", "bark"), 1.76*1.96))
        self.assertEqual(variants["coast", 2100., 3.], (("tidestone", "small", "granite"), 1.35))
        self.assertFalse(dunes.beach_variants(sites, sand, 29., ([], [], [])))
        no_rib = dunes.beach_variants(sites, sand, 29., (rocks, [], []))
        self.assertEqual(no_rib["coast", 800., 1.][1], 1.76*2.92)

    def test_scan_dimensions_correct_units_and_check_normalised_shape(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            mesh = folder / "Aset_rock_granite_X_wall_LOD0-0.npz"
            output = folder / "corrected.npz"
            vertices = np.array([[0, 0, 0], [1., .49, .145]], dtype="f")
            np.savez(mesh, extentMetres=np.float32(19.6), vertices=vertices)
            label = folder / "wall.json"

            def calibrate(key="wall", length="7.72m"):
                fields = dict(length=length, height="3.78m", width="1.12m")
                label.write_text(json.dumps({"id": key, "meta": [{"key": k, "value": v}
                                      for k, v in fields.items()]}), encoding="utf-8")
                island_wayside.measured_prototype(mesh, output, folder)

            calibrate()
            with np.load(output) as data:
                self.assertAlmostEqual(float(data["extentMetres"]), 7.72, places=5)
                np.testing.assert_array_equal(data["vertices"], vertices)
            with self.assertRaisesRegex(ValueError, "Wrong measurement"):
                calibrate(key="other")
            for length in ("15m", "nanm", "-7m", "7.72"):
                with self.assertRaises(ValueError):
                    calibrate(length=length)

    def test_strand_timber_has_separate_albedo_and_shared_relief(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            model = island.Model(root / "timber.gltf", canopy=False)
            try:
                base = model.material("oak", "inland.png", False)
                mat = model.doc["materials"][base]
                mat["normalTexture"] = {"index": model.texture("bark.png")}
                mat["pbrMetallicRoughness"].update(roughnessFactor=.94,
                    metallicRoughnessTexture={"index": model.texture("rough.png")})
                src = np.array([[[0, 0, 0], [18, 116, 87], [75, 96, 123]]], dtype="u1")
                self.assertTrue(cv2.imwrite(str(root / "inland.png"), src))
                strand = island.strand_timber(model, base)
                beach = model.doc["materials"][strand]
                self.assertEqual(len(model.doc["images"]), 4)
                self.assertEqual(mat["normalTexture"], beach["normalTexture"])
                self.assertEqual(mat["pbrMetallicRoughness"]["baseColorTexture"]["index"], 0)
                for key in ("metallicRoughnessTexture", "roughnessFactor"):
                    self.assertEqual(mat["pbrMetallicRoughness"][key], beach["pbrMetallicRoughness"][key])
                np.testing.assert_array_equal(src, cv2.imread(str(root / "inland.png")))
                washed = cv2.imread(str(root / "oak_strand.png"))
                self.assertEqual(int(washed[0, 0].sum()), 0)
                self.assertGreater(int(washed[0, 1, 2]), int(washed[0, 1, 1]))
                self.assertGreater(float(washed.mean()), float(src.mean()))
            finally:
                model.blob.close()

    def test_shore_stager_preserves_the_timber_and_rock_uv_sets(self):
        with tempfile.TemporaryDirectory() as work:
            root = Path(work)
            store = root / "scans/sea"
            store.mkdir(parents=True)
            sizes = {"Aset_wood": 2048, "Aset_rock_volcanic_M_reef": 1024}
            for name in sizes:
                np.savez(root/(name+"_LOD0-0.npz"), extentMetres=np.float32(1.67),
                         vertices=np.eye(3, dtype="f"), indices=np.arange(3, dtype="u4"))
                (store / (name+"_8K_Albedo.jpg")).touch()
            with patch.object(island_wayside, "material_from_scan") as stage:
                island_wayside.stage_river_rocks(root, root/"scans", root, kind="strand")
                self.assertEqual(stage.call_count, len(sizes))
                for name, side in sizes.items():
                    stage.assert_any_call(store, root/"sources"/name, atlas=name+"_8K", side=side)
                    mesh = root / (name+"_LOD0-0.npz")
                    self.assertEqual(mesh.read_bytes(), (root/"prototypes/strand/painted"/mesh.name).read_bytes())

            # A recook from a different version must not silently expose old pieces.
            stale = root / "prototypes/strand/painted/Aset_rock_volcanic_M_reef_LOD0-1.npz"
            stale.write_bytes(b"prior piece")
            with self.assertRaisesRegex(ValueError, "Stale pieces"):
                island_wayside.stage_river_rocks(root, root/"scans", root, kind="strand")
            self.assertEqual(stale.read_bytes(), b"prior piece")

    def test_strand_split_measures_stones_separately_and_preserves_uv_corners(self):
        # Two tetrahedra with a full seam along each edge and a tiny loose shard.
        tri = np.array([0, 1, 2, 0, 2, 3, 0, 3, 1, 1, 3, 2])
        points = np.vstack([np.zeros((1, 3)), np.eye(3)])[tri]
        v = np.ones((27, 8), "f")
        v[:, :3] = np.vstack([points*.25, points*.5+[.5, 0., 0.], points[:3]*.001+.33])
        v[:, 7] = np.arange(len(v))/32.
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            mesh = folder/"Aset_rock_volcanic_X_trial_LOD0-0.npz"
            np.savez(mesh, extentMetres=np.float32(2.), vertices=v, indices=np.arange(len(v), dtype="u4"))
            island_wayside.split_shore_scan(mesh, folder)
            parts = sorted(folder.glob("*.npz"))
            self.assertEqual(len(parts), 2)
            for i, piece in enumerate(parts):
                with np.load(piece) as data:
                    self.assertAlmostEqual(float(data["extentMetres"]), .5*(i+1))
                    vertices = data["vertices"][data["indices"]]
                    np.testing.assert_array_equal(vertices[:, 3:], v[i*12:i*12+12, 3:])
                    np.testing.assert_array_equal(vertices[:, :3], points-[.5, 0., .5])

    def test_bank_scan_uses_its_own_lod0_normal_or_a_derived_fallback(self):
        with tempfile.TemporaryDirectory() as work:
            folder = Path(work)
            key = "Aset_rock_volcanic_L_trial_8K"
            albedo = folder/(key+"_Albedo.jpg")
            def channel(name, bgr):
                image = np.full((16, 16, 3), bgr, dtype="u1")
                self.assertTrue(cv2.imwrite(str(folder/(name+".jpg")), image))
            channel(key+"_Albedo", (120, 115, 115))
            channel(key+"_Normal_LOD1", (220, 32, 127))
            channel("Aset_rock_volcanic_L_trial_2K_Normal_LOD0", (220, 32, 127))
            channel("Other_Roughness", (0, 0, 0))
            resize = cv2.resize
            with patch.object(cv2, "resize", side_effect=lambda a, size, **kw: resize(a, (8, 8) if size else None, **kw)):
                island_wayside.wayside_material(albedo, folder)
                normal = cv2.imread(str(folder/"nor_gl.png"))
                self.assertLessEqual(abs(float(normal[:, :, 1].mean())-127.5), 1.)
                self.assertGreater(float(cv2.imread(str(folder/"Rough.png")).mean()), 180.)
                channel(key+"_Normal_LOD0", (220, 196, 127))
                channel(key+"_Roughness", (120, 120, 120))
                island_wayside.wayside_material(albedo, folder)
            self.assertGreater(float(cv2.imread(str(folder/"nor_gl.png"))[:, :, 1].min()), 180.)
            self.assertAlmostEqual(float(cv2.imread(str(folder/"Rough.png")).mean()), 120., delta=1.)

    def test_bedrock_continues_below_the_rim_and_preserves_the_top_and_uv_seams(self):
        y = np.linspace(0., .4, 101, dtype="f")
        v = np.ones((len(y)+1, 8), "f")
        v[:-1, 1] = y
        v[-1, 1] = y[30]
        v[-1, 7] = 0.
        v[:, 3:6] /= np.sqrt(3.)
        initial = v.copy()
        island.deepen_ledge(v)
        np.testing.assert_array_equal(v[:, [0,2,6,7]], initial[:, [0,2,6,7]])
        np.testing.assert_allclose(v[55:-1], initial[55:-1], atol=1e-6)
        np.testing.assert_allclose(v[-1, :6], v[30, :6])
        self.assertTrue(np.all(np.diff(v[:-1, 1]) > 0.))
        self.assertLess(float(v[10, 1]), -.35)
        np.testing.assert_allclose(np.linalg.norm(v[:, 3:6], axis=1), 1., atol=1.e-6)
        self.assertLess(v[27, 4], initial[27, 4])

    def test_scan_atlases_follow_steep_banks_without_moving_lake_or_road_sites(self):
        course = np.array([[0, 0, 183, 65], [200, 0, 94, 65], [400, 0, 50, 65],
                           [700, 0, 50, 65], [880, 0, 50, 65]], float)
        sites = [("bank", 72., 144., 62., 0., 8., 1.), ("bank", 82., 160., 67., 0., 3., 1.),
                 ("bank", 696., 50., 65., 0., 14., 1.), ("roadrock", 49., 150., 65., 0., 7., 1.),
                 ("bank", 63., 180., 240., 0., 13., 1.)]
        scans = {"roadslab": [(Path("a"), "lichen_rock")],
                 "roadwall": [(Path("b"), "Aset_rock_volcanic_M_abc")]}
        with patch.object(island, "channel", return_value=course):
            variants = island.rapid_bank_variants(sites, scans, courses=[course])
            self.assertEqual(variants, {("bank", 72., 62.): ("spill", *scans["roadwall"][0])})
            self.assertEqual(variants, island.rapid_bank_variants(sites[::-1], scans, courses=[course]))
            self.assertEqual(island.rapid_bank_variants(sites, {}, courses=[course]), {})
            key = "Aset_rock_volcanic_L_small"
            palette = {"bank": ["basalt"]}
            scans["basalt"] = [(Path(key+"_LOD4-0.npz"), "cliff_side")]
            scans["bankscan"] = [(Path("other"), key+"_other")]
            self.assertEqual(variants, island.rapid_bank_variants(sites, scans, [course], palette=palette))
            scans["bankscan"].append((Path(key+"_LOD0-0.npz"), key))
            paired = island.rapid_bank_variants(sites, scans, [course], palette=palette)
            self.assertEqual(paired, {**variants, ("bank", 82., 67.): ("spill", *scans["bankscan"][1])})

    def test_fast_inlet_uses_local_intrusive_rock_for_the_small_sandstone_slots(self):
        channel = np.array([[0., 0., 200., 60.], [200., 0., 120., 60.], [700., 0., 120., 60.]])
        sites = [("bank", float(x), 165., 62., 0., 2.8, 1.) for x in range(40, 100, 4)]
        sites += [("bank", 630., 124., 62., 0., 2.8, 1.)]
        red = "Aset_rock_sandstone_M_warm"
        grey = [(Path(name), "Aset_rock_granite_M_"+name) for name in ("dark", "light")]
        paired = (Path(red+"_LOD0-0.npz"), red)
        scans = {"sandstone": [(Path(red+"_LOD4-0.npz"), "placeholder")],
                 "bankscan": [paired], "ledge": [*grey, (Path("old"), "marine_basalt")]}

        def place(rows):
            with patch.object(island, "channel", return_value=channel):
                return island.rapid_bank_variants(rows, scans, [channel], palette={"bank": ["sandstone"]})

        selected = place(sites)
        self.assertEqual(len(selected), len(sites)-1)
        self.assertNotIn(("bank", 630., 62.), selected)
        self.assertEqual(set(selected.values()), {("spill", *item) for item in grey})
        scans["ledge"].reverse()
        self.assertEqual(selected, place(sites[::-1]))
        del scans["bankscan"]
        self.assertEqual(selected, place(sites))
        scans["bankscan"] = [paired]
        del scans["ledge"]
        self.assertEqual(set(place(sites).values()), {("spill", *paired)})

    def test_rapid_spurs_follow_exposed_upper_banks_without_claiming_wetlands(self):
        along = np.arange(4100., 5100., 3.5)
        shore = np.column_stack((along, np.zeros_like(along)))
        up = np.tile([0., 1.], (len(shore), 1))
        keys = np.arange(len(shore), dtype="u4")
        axis = (np.arange(128)+.5)*(40000./128)-20000.
        mask = np.zeros((128, 128), "u1")
        kinds = {"spill", "bankheath", "brushwood"}

        def place(grade=.71, sand=mask, density=mask, order=slice(None), features=kinds):
            bed = np.broadcast_to(533. + grade*axis[:, None], mask.shape)
            return list(island.rapid_spurs(shore[order], up[order], keys[order], bed, b"TRV1",
                                            density, sand, self.route, 0., 29., features))

        rows = place()
        self.assertEqual({row[0] for row in rows}, kinds)
        import json
        self.assertEqual(json.loads(json.dumps(rows, allow_nan=False)), list(map(list, rows)))
        self.assertTrue(all(y > 543. and size > 0. for _, _, y, _, _, size, _ in rows))
        self.assertEqual(sorted(rows), sorted(place(order=slice(None, None, -1))))
        self.assertEqual(place(features={"spill"}), [row for row in rows if row[0] == "spill"])
        self.assertEqual(place(grade=.05), [])
        self.assertEqual(place(sand=mask+255), [])
        self.assertEqual(place(density=mask+255), [])
        self.assertEqual(place(density=None), [])
        with patch("island_waters.water_at", side_effect=lambda data, p, sea: np.full(len(p), 605.)):
            self.assertEqual(place(), [])

    def test_ravine_priority_ties_follow_site_keys_then_positions(self):
        points = np.array([[0., 0.], [1., 0.], [4., 1.], [4., 2.], [9., 7.], [10., 7.]])
        keys = np.array([3, 5, 6, 6, 2, 8])
        priority = np.array([.5, .5, .8, .8, .6, .9])
        active = np.array([True, True, True, True, True, False])
        for order in [slice(None), slice(None, None, -1), [1, 4, 3, 2, 0, 5]]:
            ids = island.spaced_sites(points[order], active[order], priority[order], keys[order], 1.1)
            self.assertEqual(sorted(map(tuple, points[order][ids])), [(1., 0.), (4., 2.), (9., 7.)])
        self.assertEqual(active.sum(), 5)

    def test_ravine_crown_and_uv_seams_survive_rolling_the_rim_down(self):
        # Four open sides, with the same corner on two UV islands.
        v = np.array([[-.5, .31, -.25], [-.5, .27, .25], [.5, .29, .25],
                      [.5, .26, -.25], [0., .39, 0.], [-.5, .31, -.25]])
        v = np.column_stack((v, np.tile((0., 1., 0.), (6, 1)), np.arange(12).reshape(6, 2)))
        start = v.copy()
        triangles = np.array([0, 1, 4, 1, 2, 4, 2, 3, 4, 3, 5, 4])
        island.turn_outcrop_edges(v, triangles)
        np.testing.assert_array_equal(v[4], start[4])
        np.testing.assert_array_equal(v[0, :3], v[5, :3])
        np.testing.assert_array_equal(v[:, 6:], start[:, 6:])
        np.testing.assert_allclose(np.linalg.norm(v[:, 3:6], axis=1), 1.)
        self.assertLess(rock.rim_samples(v, triangles)[:, 1].max(), .06)
        q = island.bed_rotation(.25, [.6, .4])
        height = lambda p: .6*p[:, 0] + .4*p[:, 1]
        y = island.seat_ledge(rock.rim_samples(v, triangles), (0., -.2, 0.), (3., 2., 3.), q, height)
        from scipy.spatial.transform import Rotation
        p = Rotation.from_quat(q).apply(v[:, :3]*[3., 2., 3.])
        exposed = p[:, 1]+y-height(p[:, ::2])
        self.assertGreater(exposed[4], .2)
        self.assertLessEqual(exposed[:4].max(), -.21999)

    def test_bank_pockets_use_the_contact_perimeter_and_dry_ground(self):
        points = np.arange(16) * (np.pi / 8.)
        ring = 4.*np.column_stack((np.cos(points), np.sin(points)))
        origins = np.column_stack((np.arange(4300., 4840., 18.), np.zeros(30)))
        contacts = [(j, origin + ring) for j, origin in enumerate(origins)]
        mask = np.zeros((128,128), dtype="u1")
        height = np.full(mask.shape, 460.)
        kinds = {"rivergrass", "bankheath", "slopebar"}

        def place(segments=contacts, cover=kinds, occupied=(), sand=mask, trees=mask):
            return list(island.rock_pockets(segments, occupied, height, trees, sand, b"TRV1",
                                            self.route, 0., 29., cover))

        rows = place()
        self.assertEqual({row[0] for row in rows}, kinds)
        from scipy.spatial import cKDTree
        distance, _ = cKDTree(origins).query([r[1:4:2] for r in rows])
        self.assertGreater(distance.min(), 4.)
        self.assertLess(distance.max(), 5.6)
        self.assertEqual(sorted(place(contacts[::-1])), sorted(rows))
        self.assertEqual(place(cover={"bankheath"}), [r for r in rows if r[0] == "bankheath"])
        self.assertEqual(place(segments=[]), [])
        # Filtering occupied sites may leave space for a different local maximum.
        filled = place(occupied=rows)
        existing = cKDTree([r[1:4:2] for r in rows])
        self.assertTrue(all(existing.query(r[1:4:2])[0] > .43 for r in filled))
        self.assertFalse(set(rows) & set(filled))
        self.assertEqual(place(sand=mask+255), [])
        self.assertEqual(place(trees=mask+255), [])
        with patch("island_waters.water_at", side_effect=lambda data, p, sea: np.full(len(p), 458.)):
            self.assertEqual(place(), [])

    def test_ravine_shelves_keep_broken_rock_in_open_steep_terrain(self):
        import json
        along = np.arange(4600., 5320., 4.)
        shore = np.column_stack((along, np.zeros_like(along)))
        up = np.tile([0., 1.], (len(shore), 1))
        keys = np.arange(len(shore), dtype="u4")
        axis = (np.arange(128)+.5)*(40000./128)-20000.
        mask = np.zeros((128, 128), "u1")
        kinds = {"rib", "taluschip", "bankheath", "rivergrass", "brushwood"}

        def place(grade=.71, sand=mask, density=mask, order=slice(None), features=kinds):
            bed = np.broadcast_to(533. + grade*axis[:, None], mask.shape)
            return list(island.ravine_shelves(shore[order], up[order], keys[order], bed, b"TRV1",
                                              density, sand, self.route, 0., 29., features))

        rows = place()
        self.assertEqual({row[0] for row in rows}, kinds)
        self.assertEqual(json.loads(json.dumps(rows, allow_nan=False)), list(map(list, rows)))
        self.assertEqual(sorted(rows), sorted(place(order=slice(None, None, -1))))
        ribs = place(features={"rib"})
        self.assertEqual(ribs, [row for row in rows if row[0] == "rib"])
        from scipy.spatial import cKDTree
        self.assertFalse(cKDTree([row[1:4:2] for row in ribs]).query_pairs(7.199))
        self.assertTrue(all(2.45 <= size <= 5.81 for _, _, _, _, _, size, _ in ribs))
        self.assertEqual(place(grade=.12), [])
        self.assertEqual(place(sand=mask+255), [])
        self.assertEqual(place(density=mask+255), [])
        self.assertEqual(place(features=kinds-{"rib"}), [])
        with patch("island_waters.water_at", side_effect=lambda data, p, sea: np.full(len(p), 605.)):
            self.assertEqual(place(), [])

    def test_open_bank_wall_becomes_a_seated_outcrop_with_the_same_uvs(self):
        # A low ridge scanned from the side. The last vertex duplicates
        # the first across a UV seam. The source opening faces backward.
        vertices = np.array([[-.5, 0., 0.], [.5, 0., 0.], [.5, .64, 0.],
                             [-.5, .64, 0.], [0., .32, .14], [-.5, 0., 0.]])
        uv = np.arange(12, dtype=float).reshape(-1, 2)/12.
        v = np.column_stack((vertices, np.tile([0., 0., 1.], (6, 1)), uv))
        triangles = np.array([0, 1, 4, 1, 2, 4, 2, 3, 4, 3, 5, 4])
        island.align_bank_scan(v, triangles)
        np.testing.assert_array_equal(v[:, 6:], uv)
        np.testing.assert_allclose(v[0, :6], v[5, :6])
        np.testing.assert_allclose(v[:, 3:6], np.tile([0., 1., 0.], (6, 1)), atol=1.e-6)
        self.assertAlmostEqual(v[4, 1], .42)
        self.assertTrue(np.all(rock.rim_samples(v, triangles)[:, 1] < -.14))
        closed = v.copy()
        island.align_bank_scan(closed, np.r_[triangles, 0, 3, 1, 3, 2, 1])
        np.testing.assert_array_equal(closed, v)

    def test_partial_ledge_seats_only_the_open_scan_boundary(self):
        # The split UV seam across the centre is not an open cut.
        v = np.array([[-1., 0., -1.], [1., 0., -1.], [-1., 0., 1.],
                      [-1., 0., 1.], [1., 0., -1.], [1., 0., 1.]])
        rim = rock.rim_samples(v, np.arange(6))
        self.assertTrue(np.all(np.max(abs(rim[:, ::2]), axis=1) == 1.))
        def bed(q):
            # A cleft centred on just one edge, away from either corner.
            return np.where((q[:, 0] == 3.) & (q[:, 1] == 2.), 3., 4.)
        q = [0., 0., 0., 1.]
        scale = np.array([2., .7, 2.])
        self.assertAlmostEqual(island.seat_ledge(rim, (3., 3.9, 0.), scale, q, bed), 2.78)
        self.assertEqual(island.seat_ledge(rim, (3., 2.2, 0.), scale, q, bed), 2.2)
        closed = rock.rim_samples(v, np.tile(np.arange(6), 2))
        self.assertEqual(island.seat_ledge(closed, (3., 3.9, 0.), scale, q, bed), 3.9)

    def test_river_shelf_follows_bed_and_sinks_into_its_perimeter(self):
        from island_crags import river_shelf
        from island_rock import rim_samples

        yaw, width = -.48, 34.
        c, s = np.cos(yaw), np.sin(yaw)
        axes = np.array([[c, -s], [s, c]])
        origin = np.array([-6400., 641., -2750.])

        def bed(q):
            return 641. + .17*(q[:, 0]+6400.) + .42*(q[:, 1]+2750.)

        def water(q):
            return 639. + .17*(q[:, 0]+6400.)

        def xz(v):
            return v[:, ::2] @ axes + origin[::2]

        v, normals, uv, tri, tint = river_shelf(origin, yaw, width, bed, water)
        rim = rim_samples(v, tri.ravel())
        self.assertGreater(len(rim), 40)
        self.assertLess((rim[:, 1] + origin[1] - bed(xz(rim))).max(), -.6)
        height = bed(xz(v))
        lift = v[:, 1] + origin[1] - height
        wet = height <= water(xz(v))
        self.assertTrue(wet.any())
        self.assertLess(lift[wet].max(), -.6)
        self.assertGreater((lift > .4).mean(), .2)
        self.assertLess(lift.max(), 2.4)
        self.assertTrue(np.all(normals[:, 1] > 0.))
        np.testing.assert_allclose(np.linalg.norm(normals, axis=1), 1., atol=1e-5)
        self.assertTrue(np.isfinite(uv).all() and np.isfinite(tint).all())

    def test_inlet_steps_follow_the_exposed_rib_between_two_streams(self):
        import struct
        from island_waters import water_at

        course = ((4100., 0., 660., 145.), (5100., 0., 410., 145.),
                  (5800., 0., 410., 300.))
        axis = (np.arange(2048, dtype="f")+.5)*(40000./2048)-20000
        level = np.maximum(410., 660.-.25*(axis-4100.))
        ribbon = b"TRV1" + struct.pack("<Iff", 3, 3.4, .57) + b"".join(
            struct.pack("<ffff", x, h, z, 2*w+120.) for x, z, h, w in course)
        shore = .39*(abs(axis)-147.)
        rib = 7.-.55*abs(abs(axis)-107.)
        kinds = {"ledge", "rapid", "spill"}

        def place(profile, features=kinds):
            bed = level[None, :] + profile[:, None]
            return list(island.rapid_margin(bed, ribbon, np.zeros((32, 32), "u1"),
                                            self.route, 0., 29., features=features, courses=(course,)))

        self.assertEqual(place(shore), [])
        self.assertEqual(place(shore, {"riverbed"}), [])
        beds = place(np.maximum(shore, rib + 3.), {"riverbed"})
        self.assertEqual({np.sign(r[3]) for r in beds}, {-1., 1.})
        for i, row in enumerate(beds):
            self.assertEqual(row[0], "riverbed")
            self.assertGreater(row[2]-water_at(ribbon, [row[1:4:2]], 29.)[0], 3.2)
            for other in beds[:i]:
                gap = np.linalg.norm(np.subtract(row[1:4:2], other[1:4:2]))
                self.assertGreaterEqual(gap, .49*(row[5]+other[5]))
        profile = np.maximum(shore, rib)
        rows = place(profile)
        json.dumps(rows, allow_nan=False)  # glTF instance transforms
        self.assertEqual({r[0] for r in rows}, kinds)
        ledges = [r for r in rows if r[0] == "ledge"]
        self.assertEqual(place(profile, {"ledge"}), ledges)
        self.assertEqual({np.sign(r[3]) for r in ledges}, {-1., 1.})
        surface = water_at(ribbon, [(r[1], r[3]) for r in ledges], 29.)
        for r, h in zip(ledges, surface):
            self.assertGreaterEqual(r[2]-h, .62)
            self.assertLess(abs(r[3]), 127.)
        self.assertEqual(place(np.where(axis < 0., shore, profile)), [r for r in rows if r[3] > 0.])

    def test_inlet_stones_follow_both_banks_and_plants_stay_above_the_rapids(self):
        import struct
        from island_waters import water_at

        course = ((4100., 0., 660., 128.), (5100., 0., 410., 128.),
                  (5800., 0., 410., 255.))
        axis = (np.arange(512, dtype=float)+.5)*(40000./512)-20000
        level = np.maximum(410., 660.-.25*(axis-4100.))
        bed = level[None, :] + .33*(abs(axis[:, None])-106.)
        ribbon = b"TRV1" + struct.pack("<Iff", 3, 3.4, .57) + b"".join(
            struct.pack("<ffff", x, h, z, 2*w) for x, z, h, w in course)
        kinds = {"riverbar", "lakeshard", "lakeblock", "brushwood", "rivergrass", "bankheath", "plantain"}

        def place(features=kinds, sand=0, surface=ribbon):
            return list(island.rapid_margin(bed, surface, np.full((32,32), sand, "u1"),
                                            self.route, 0., 29., features=features, courses=(course,)))

        rows = place()
        self.assertEqual({r[0] for r in rows}, kinds)
        self.assertEqual({np.sign(r[3]) for r in rows}, {-1., 1.})
        self.assertEqual(place(sand=255), [])
        self.assertEqual(place(surface=b"TRV1"), [])
        self.assertEqual(place({"riverbar"}), [r for r in rows if r[0] == "riverbar"])
        grasses = place({"rivergrass"})
        self.assertEqual(grasses, [r for r in rows if r[0] == "rivergrass"])
        clearance = np.array([r[2] for r in grasses]) - water_at(ribbon, [r[1:4:2] for r in grasses], 29.)
        self.assertGreaterEqual(clearance.min(), 1.85)
        self.assertGreater(clearance.max(), 5.)
        self.assertLess(clearance.max(), 14.)
        heath = place({"bankheath"})
        self.assertEqual(heath, [r for r in rows if r[0] == "bankheath"])
        roots = np.array([r[1:4:2] for r in heath])
        gap = np.array([r[2] for r in heath]) - water_at(ribbon, roots, 29.)
        self.assertGreaterEqual(gap.min(), 1.85)
        self.assertLess(gap.max(), 5.3)
        from scipy.spatial import cKDTree
        self.assertFalse(cKDTree(roots).query_pairs(.189))
        self.assertTrue(all(r[1] < 5100. for r in rows))
        wet = water_at(ribbon, [(r[1], r[3]) for r in rows], 29.)
        for r, w in zip(rows, wet):
            if r[0] in island.FOLIAGE:
                self.assertGreaterEqual(r[2]-w, 1.68)
        self.assertTrue(any(r[2] < w for r, w in zip(rows, wet)))
        bed[:, axis < 4450.] += 200.
        self.assertEqual([r for r in rows if r[1] > 4600.], [r for r in place() if r[1] > 4600.])

    def test_lake_margin_tracks_wet_edges_and_is_stable_across_local_edits(self):
        course = ((4100., 0., 350., 150.), (7100., 0., 350., 150.))
        axis = (np.arange(512, dtype=float)+.5)*(40000./512)-20000
        bed = np.broadcast_to((350. + .32*(abs(axis)-150.))[:, None], (512, 512)).copy()
        levels = np.full((32, 32), round((350+512)*65535/5120), dtype="u2")
        kinds = {"lakeblock", "lakeshard", "lakewood", "rush", "lakebar", "banktuft", "plantain", "laketuft"}

        def place(features=kinds, sand=0, water=levels):
            return list(island.lake_margin(bed, water, np.full_like(levels, sand), self.route,
                                           0., 29., features=features, courses=(course,)))

        rows = place()
        self.assertEqual({r[0] for r in rows}, kinds)
        self.assertEqual({np.sign(r[3]) for r in rows}, {-1., 1.})
        self.assertEqual(place(water=np.zeros_like(levels)), [])
        self.assertEqual(place({"rush", "banktuft", "plantain", "laketuft"}, sand=255), [])
        self.assertEqual([r for r in rows if r[0] == "lakeblock"], place({"lakeblock"}))
        for kind, _, y, _, _, _, _ in rows:
            if kind == "rush":
                self.assertGreater(y, 350.)
                self.assertLess(y, 351.5)
            if kind == "laketuft":
                self.assertGreater(y, 350.8)
                self.assertLess(y, 355.25)
        self.assertTrue(any(r[0] == "lakeshard" and r[2] < 350. for r in rows))
        bed[:, axis < 5000.] = 400.
        edited = place()
        self.assertLess(len(edited), len(rows))
        self.assertEqual([r for r in rows if r[1] > 6000.], [r for r in edited if r[1] > 6000.])

    def test_loose_gravel_collects_downstream_only_on_running_water(self):
        import struct
        points = np.random.default_rng(42).normal(size=(480, 3))
        bed = np.full((256, 256), 340., dtype="f")
        rocks = [dict(name=f"lakeshard_{k:016x}", scale=[1.2]*3, translation=[8210., 339.8, 1400.+k*3.])
                 for k in range(7)]
        def place(locations, gradient, sand=0):
            ribbon = b"TRV1" + struct.pack("<Iff8f", 2, 1., 1., 8200., 339.+gradient, 1410., 40.,
                                          8220., 339.-gradient, 1410., 40.)
            patches = shingle.Shingle()
            patches.deposit(locations, [src], ribbon, bed, np.full(bed.shape, sand, "u1"),
                            0., 29., self.route)
            for xz, _ in patches.fans:
                self.assertGreater(np.ptp(xz[:, 0]), np.ptp(xz[:, 2]))
            return {k: (source, pos, size, rotation) for source, k, pos, size, rotation in patches.instances}

        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp)/"stone.npz"
            np.savez(src, vertices=points)
            forward = place(rocks, 2.)
            self.assertTrue(forward)
            self.assertEqual(forward, place(rocks[::-1], 2.))
            backward = place(rocks, -2.)
            self.assertEqual(set(forward), set(backward))
            for key, (_, pos, _, _) in forward.items():
                self.assertGreater(pos[0], 8210.)
                self.assertLess(backward[key][1][0], 8210.)
                self.assertAlmostEqual(pos[1], 340.)
            self.assertFalse(place(rocks, 0.))
            self.assertFalse(place(rocks, 2., sand=255))
            self.assertFalse(place([dict(rocks[0], translation=[8210., 340., 1390.5])], 2.))

    def test_inlet_gravel_keeps_the_scan_crown_and_buries_the_base(self):
        points = np.random.default_rng(42).normal(size=(480, 3))
        _, shape = shingle.fan([shingle.pebble(points)], 16)
        p, n, uv, faces = shape
        before = p.copy()
        (v, normals, coords, idx), tint = shingle.river_stones(*shape)
        # Match by face corner since the texture projection can split vertices.
        change = v[idx] - p[faces]
        np.testing.assert_array_equal(before, p)
        np.testing.assert_array_equal(change[..., ::2], 0.)
        np.testing.assert_array_equal(change[..., 1][p[faces, 1] >= 0.], 0.)
        self.assertLess(float(change[..., 1].min()), -.16)
        self.assertLessEqual(float(change[..., 1].max()), 0.)
        self.assertTrue(np.isfinite(coords).all())
        self.assertTrue(np.all((tint[:, :3] > 0) & (tint[:, :3] < .5)))
        self.assertGreater(float(np.ptp(tint[:, 0])), .18)
        np.testing.assert_array_equal(tint[:, 3], 1.)
        np.testing.assert_array_equal(normals[idx], n[faces])

    def test_dry_scree_reuses_the_stream_hull_with_a_distinct_neutral_tint(self):
        points = np.random.default_rng(42).normal(size=(480, 3))
        _, shape = shingle.fan([shingle.pebble(points)], 16)
        wet, blue = shingle.river_stones(*shape)
        dry, grey = shingle.river_stones(*shape, dry=True)
        for before, after in zip(wet, dry):
            np.testing.assert_array_equal(before, after)
        np.testing.assert_array_equal(grey[:, 3], 1.)
        self.assertTrue(np.all(blue[:, 0] < blue[:, 2]))
        self.assertTrue(np.all(grey[:, 0] > grey[:, 2]))
        self.assertTrue(np.all(grey[:, :3] > blue[:, :3]))
        self.assertLess(float(np.max(grey[:, :3])), 1.)
        self.assertGreater(float(np.ptp(grey[:, 0])), .18)

    def test_scanned_bars_are_closed_and_rest_on_the_ground(self):
        points = np.random.default_rng(117).normal(size=(800, 3))
        v, tri = shingle.pebble(points)
        self.assertLessEqual(len(tri), 44)
        self.assertLessEqual(v[:, 1].max(), .300001)
        a, b, c = v[tri].transpose(1, 0, 2)
        self.assertTrue(np.all((np.cross(b-a, c-a)*a).sum(axis=1) > 0.))
        edges = np.vstack((tri[:, [0, 1]], tri[:, [1, 2]], tri[:, [2, 0]]))
        self.assertTrue(np.all(np.unique(np.sort(edges, axis=1), axis=0, return_counts=True)[1] == 2))
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp)/"stone.npz"
            np.savez(src, vertices=points)
            bars = shingle.Shingle(gravel=[src])
        field = np.full((256,256), 340., dtype="f")
        for sand in (255, 0):
            bars.place(0, "bar", np.array([8200.,1400.]), .96, .31, field,
                       np.full(field.shape, sand, "u1"), 0., 29., self.route)
        self.assertEqual(len(bars.instances), 1)
        self.assertAlmostEqual(bars.instances[0][2][1], 340.)
        self.assertEqual(bars.count, len(bars.fans[0][0]))
        bars.place(0, "rut", np.array([8200.,1400.]), .96, .31, field,
                   np.zeros(field.shape, "u1"), 0., 29., self.route,
                   bed_offset=lambda p: -.068 + .07*(p[:, 0]-8200.))
        self.assertEqual(len(bars.instances), 2)
        _, _, center, size, quat = bars.instances[-1]
        from scipy.spatial.transform import Rotation
        chips = Rotation.from_quat(quat).apply(bars.fans[0][0]*size) + center
        np.testing.assert_allclose(chips[:, 1], 340.-.068+.07*(chips[:, 0]-8200.), atol=1.e-6, rtol=0.)

    def test_shoal_fans_stay_local_submerged_or_on_wet_shelf(self):
        course = ((4100., 0., 350., 150.), (7100., 0., 350., 150.))
        axis = (np.arange(512, dtype=float)+.5)*(40000./512)-20000
        bed = np.broadcast_to((350. + .32*(abs(axis)-150.))[:, None], (512, 512)).copy()
        levels = np.full((32, 32), round((350+512)*65535/5120), dtype="u2")

        def place(extra, flotsam=False):
            with patch.object(island, "COURSES", (course,)):
                return list(island.bank_scatter(bed, levels, np.zeros_like(levels), self.route,
                                                1550., 0., 29., tall_grass=True, shoals=extra, flotsam=flotsam))

        rows = place(True)
        self.assertEqual([r for r in rows if r[0] != "shoal"], place(False))
        water = float(levels[0, 0]) * (5120./65535.) - 512.
        with_wood = place(True, True)
        self.assertEqual([r for r in with_wood if r[0] != "washwood"], rows)
        wood = [r for r in with_wood if r[0] == "washwood"]
        self.assertTrue(wood)
        for _, _, y, _, _, _, _ in wood:
            self.assertGreater(y-water, .24)
            self.assertLess(y-water, 1.33)
        stones = [r for r in rows if r[0] == "shoal"]
        self.assertGreater(len(stones), 40)
        self.assertTrue(any(r[2] < water for r in stones))
        for _, _, y, _, _, size, _ in stones:
            self.assertGreater(y-water, -.52*size)
            self.assertLess(y-water, .84)
        bed[:, 312:320] += 120
        raised = place(True)
        self.assertEqual([r for r in rows if r[1] > 5400], [r for r in raised if r[1] > 5400])

    def test_crooked_branch_rests_on_thin_side_and_retains_winding(self):
        source = np.zeros((6, 8), "f")
        # A V-shaped fork in the vertical plane with two sloped limbs.
        source[:, :3] = [[-.5, 0, 0], [0, .45, 0], [.5, 0, 0],
                         [-.5, .07, 0], [0, .52, 0], [.5, .07, 0]]
        source[:, 5] = 1.
        ids = np.array([0, 1, 3, 3, 1, 4, 1, 2, 4, 4, 2, 5])
        v, tri = island.rest_branch(source, ids)
        self.assertAlmostEqual(np.ptp(v[:, 0]), 1.)
        self.assertLess(np.ptp(v[:, 1]), .01)
        a, b, c = v[tri, :3].reshape(-1, 3, 3).transpose(1, 0, 2)
        self.assertTrue(np.all(np.sum(np.cross(b-a, c-a)*v[tri[::3], 3:6], axis=1) > 0))

    def test_meadow_hills_preserve_sand_forest_water_and_graded_ground(self):
        bed = np.full((192, 192), 38., "f")
        forest = np.zeros_like(bed, dtype="u1")
        sand = np.zeros_like(forest)
        protected = np.zeros_like(bed)
        forest[:32] = 184
        sand[:, :32] = 150
        protected[70:80, :] = 1.
        bed[:, 155:] = 28.
        bed[160:, 50:78] = 1380.
        original = bed.copy()
        meadows.sculpt(bed, sand, forest, protected, self.route, 29., span=1920.)
        x, z = np.meshgrid(np.arange(-955, 960, 10), np.arange(-955, 960, 10))
        excluded = ((forest > 0) | (sand > 0) | (protected > 0) | (original != 38.) |
                    (island.route_clearance(x, z, self.route) <= 112.))
        np.testing.assert_array_equal(bed[excluded], original[excluded])
        self.assertGreater(float(bed[~excluded].std()), .7)
        self.assertLess(float(np.max(np.abs(np.diff(bed-original, axis=0)))), 4.)
        again = original.copy()
        meadows.sculpt(again, sand, forest, protected, self.route, 29., span=1920.)
        np.testing.assert_array_equal(bed, again)

    def test_tors_follow_prominent_crests_and_leave_routes_and_water_open(self):
        bed = np.full((160, 160), 58., "f")
        ground = np.zeros_like(bed, dtype="u1")
        level = np.zeros_like(bed, dtype="u2")

        def place(network=None):
            return list(meadows.outcrops(bed, ground, ground, self.route, 0., 29., level, network))

        self.assertEqual(place(), [])
        z, x = np.indices(bed.shape)
        bed += 14.*np.exp(-.4*((x-58)**2+(z-86)**2))
        group = place()
        self.assertGreaterEqual(len(group), 3)
        self.assertEqual(group, place())
        self.assertTrue(all(k == "tor" and width > 4 and 0 < aspect < 2
                            for k, _, _, _, _, width, aspect in group))
        _, u, y, v, *_ = group[0]
        self.assertFalse(place(roads.Roads([dict(width=5., points=[[u-40.,y,v], [u+40.,y,v]])])))
        level.fill(65535)
        self.assertFalse(place())

    def test_tor_scans_vary_locally_and_do_not_reshuffle_with_distant_edits(self):
        scans = {"roadwall": [(i, 1.) for i in range(4)], "roadspire": [(4, .8)]}
        sites = [("tor", float(i * 8), 42., 0., 0., 20. - i, 1.3) for i in range(5)]
        chosen = meadows.stone_variants(sites, scans)
        self.assertEqual({v[1] for v in chosen.values()}, set(range(5)))
        other = ("tor", 202., 42., 0., 0., 30., .7)
        more = meadows.stone_variants([other, *reversed(sites)], scans)
        self.assertEqual(more.pop(("tor", 202., 0.))[0], "roadwall")
        self.assertEqual(more, chosen)
        # A partial scan library keeps the widest crown piece first.
        one = meadows.stone_variants(sites, {"roadwall": [(7, 1.)]})
        self.assertEqual(list(one), [("tor", 0., 0.)])
        self.assertEqual(meadows.stone_variants(sites, {}), {})

    def test_granite_fragments_keep_the_host_scan_and_vary_within_a_group(self):
        rocks = [("erratic", 0., 40., 0., .3, 2., 1.)]
        rocks += [("turfchip", x, 40., 0., .3, width, 1.) for x, width in ((1.2,.9), (2.,.7), (-1.,.6))]
        scans = {"erratic": [(str(i), "lichen") for i in range(4)]}
        choices = {"erratic": ["erratic"], "turfchip": ["erratic"]}
        overrides = dunes.turf_variants(rocks, scans)
        self.assertEqual(overrides, dunes.turf_variants(reversed(rocks), scans))
        self.assertTrue(all(k[0] == "turfchip" for k in overrides))
        names = {island.prototype_at(kind, x, z, choices, scans, variant=overrides.get((kind, x, z)))[2]
                 for kind, x, _, z, *_ in rocks}
        self.assertEqual(len(names), 4)
        self.assertFalse(dunes.turf_variants(rocks, {"erratic": [("only", "lichen")]}))
        self.assertFalse(dunes.turf_variants([], scans))

    def test_coastal_turf_is_local_and_respects_biomes_and_roads(self):
        bed = np.full((48, 48), 38., "f")
        sand = np.full(bed.shape, 65, "u1")
        forest = np.zeros_like(sand)
        water = np.zeros_like(sand, dtype="u2")

        def place(network=None):
            return list(dunes.pasture_sites(bed, sand, forest, self.route, 0., 29., water, network))

        full = place()
        self.assertEqual(full, place())
        self.assertEqual({s[0] for s in full}, {"erratic", "roadtuft", "roadheath", "turfchip"})
        hosts = np.array([(s[1],s[3]) for s in full if s[0] == "erratic"])
        chips = np.array([(s[1],s[3]) for s in full if s[0] == "turfchip"])
        from scipy.spatial import cKDTree
        self.assertLess(cKDTree(hosts).query(chips)[0].max(), 3.25)
        self.assertTrue(all(.34 < s[5] < 1.30 for s in full if s[0] == "turfchip"))
        _, x, y, z, *_ = next(s for s in full if s[0]=="erratic" and abs(s[1]) < 9500.)
        path = roads.Roads([dict(width=5., points=[[x-20.,y,z], [x+20.,y,z]])])
        clear = place(path)
        self.assertLess(len(clear), len(full))
        self.assertTrue(set(clear).issubset(full))
        self.assertTrue(all(np.hypot(s[1]-x, s[3]-z) > 9.+s[5] for s in clear))
        sand[:24] = 224
        forest[:, :24] = 195
        water[35:] = round((38.+512.)*65535/5120)
        remaining = place()
        self.assertTrue(remaining and set(remaining).issubset(full))
        self.assertTrue(all(s[1] > 0 and 0 < s[3] < 11*40000/48 for s in remaining))
        water.fill(65535)
        self.assertFalse(place())
        water.fill(0)
        bed.fill(175.)
        self.assertFalse(place())

    def test_meadow_stones_obey_ecotopes_and_flooded_banks(self):
        height = np.full((96, 96), 90., "f")
        levels = np.zeros_like(height, dtype="u2")
        sand = np.zeros_like(height, dtype="u1")
        density = np.zeros_like(sand)

        def scatter():
            return list(island.meadow_stone(height, levels, sand, density,
                                            self.route, 1550., 0., 29.))

        all_sites = scatter()
        self.assertTrue(all_sites)
        # Repainting distant sites must leave untouched rocks fixed.
        sand[:48, :] = 160
        density[:, 48:] = 220
        levels[64:, :] = round((90.+512.)*65535/5120)
        dry = scatter()
        self.assertTrue(dry)
        self.assertLess(len(dry), len(all_sites))
        self.assertTrue(set(dry).issubset(all_sites))
        for kind, x, y, z, _, size, _ in dry:
            self.assertEqual(kind, "erratic")
            self.assertLess(x, 0)
            self.assertGreater(z, 0)
            self.assertLess(z, 16*40000/96)
            self.assertGreater(island.route_clearance(x, z, self.route), 42.+size)
        levels.fill(65535)
        self.assertFalse(scatter())

    def test_root_stain_follows_soil_and_keeps_bark_opaque(self):
        stems = np.zeros((3, 8), "f")
        stems[:, 1] = [.15, .15, 1.]
        stems[:, 4] = [1., -1., 0.]
        color = island.mossy_base(stems, .25)
        np.testing.assert_array_equal(color[:, 3], 1.)
        np.testing.assert_array_equal(color[2], 1.)
        self.assertTrue(np.all(color[:2, :3] < .6))
        self.assertGreater(color[0, 1], color[0, 0])
        self.assertEqual(color[1, 1], color[1, 0])

    def test_log_rotates_bark_and_normals_together(self):
        source = np.array([[-.1, 0, .15, -1, 0, 0, .2, .5],
                           [.1, 1, -.15, 1, 0, 0, .3, .8]], dtype="f")
        log = island.fallen_log(source)
        np.testing.assert_array_equal(log[:, 0], [-.5, .5])
        np.testing.assert_allclose(log[:, 1], [.2, 0])
        np.testing.assert_array_equal(log[:, 4], [1, -1])
        np.testing.assert_array_equal(log[:, 6:], source[:, 6:])
        np.testing.assert_array_equal(source[:, 1], [0, 1])

    def test_snow_sits_on_shelves_and_leaves_walls_bare(self):
        positions = np.zeros((3, 3))
        normals = np.array([[0, 1, 0], [1, 0, 0], [0, -1, 0]])
        np.testing.assert_array_equal(rime.frost_weight(positions, normals, 0), [1, 0, 0])

    def test_vertical_scan_back_is_closed_across_uv_seams(self):
        # Two separate triangles sharing positions but with different UVs.
        points = np.array([[0., 0, 0], [1., 0, 0], [1., 1, 0], [0., 1, 0]])
        front = points[[0, 1, 2, 0, 2, 3]]
        uv = np.array([[0, 0], [.45, 0], [.45, 1], [.55, 0], [1, 1], [.55, 1]])
        scan = np.column_stack([front, np.tile([0, 0, 1], (6, 1)), uv])
        indices = np.arange(6, dtype="u4")
        atlas, coverage = rime.rasterize(scan, indices, 32)
        self.assertTrue(.39 < coverage.mean() < .5)
        self.assertTrue(np.all(np.isfinite(atlas)))
        self.assertTrue(np.all(atlas[:, 9] == 1))
        v, triangles = rime.backing(scan, indices)
        _, vertex = np.unique(v[:, :3], return_inverse=True, axis=0)
        tri = vertex.ravel()[triangles.reshape(-1, 3)]
        edges = np.vstack([tri[:, pair] for pair in ((0, 1), (1, 2), (2, 0))])
        self.assertTrue(all(i != j for i, j in edges))
        self.assertEqual(len(set(map(tuple, edges))), len(edges))
        self.assertEqual(set(map(tuple, edges)), set(map(tuple, edges[:, ::-1])))
        self.assertGreater(v[0, 5], 0)
        self.assertLess(v[6, 5], 0)
        np.testing.assert_array_equal(v[6:, 6:], scan[:, 6:])

    def test_repeating_rock_tile_fits_slanted_and_mirrored_uv_islands(self):
        points = np.array([[0., 0., 0.], [1., 0., 0.], [0., 3., 4.], [1., 3., 4.]])
        triangles = np.array([[0, 1, 2], [1, 3, 2]])
        # Two disconnected rectangles, one unwrapped with opposite handedness.
        pos = np.vstack((points, points+[2., 0., 0.]))
        faces = np.vstack((triangles, triangles+4))
        uv = pos[:, :2].copy()
        uv[:, 1] /= 3.
        uv[4:, 0] *= -1.
        old = uv.copy()
        result, separate = rime.fit_rock_tile(pos, faces, uv, repeats=6.)
        self.assertFalse(separate.any())
        np.testing.assert_array_equal(old, uv)
        a, b, c = result[faces].transpose(1, 0, 2)
        det = np.linalg.det(np.stack([b-a, c-a], axis=1))
        np.testing.assert_allclose(det, [180., 180., -180., -180.], rtol=.001)
        np.testing.assert_allclose(np.linalg.norm(result[[1, 2]]-result[0], axis=1),
                                   [6., 30.], rtol=.001)
        # A collapsed source face is ignored rather than entering the solve.
        flat = np.array([[2, 2, 3]])
        fallback, separate = rime.fit_rock_tile(pos, flat, uv)
        self.assertFalse(separate.any())
        np.testing.assert_array_equal(fallback, uv)

    def test_short_ridge_tapers_both_ends_without_moving_the_crest_or_losing_seams(self):
        points = np.array([[x, y, 0.] for y in [0., 1.] for x in [-1., 0., 1.]])
        scan = np.column_stack([points, np.tile([0., 0., 1.], (6, 1)), points[:, :2]])
        indices = np.array([0, 1, 3, 3, 1, 4, 1, 2, 4, 4, 2, 5], "u4")
        wall, original = rime.backing(scan, indices, rooted=True)
        rib, faces = rime.backing(scan, indices, rooted=True, taper=True)
        np.testing.assert_array_equal(faces, original)
        np.testing.assert_array_equal(wall[:, [0, 2, 6, 7]], rib[:, [0, 2, 6, 7]])
        np.testing.assert_array_equal(wall[[4, 10], 1], rib[[4, 10], 1])
        ends = [3, 5, 9, 11]
        self.assertTrue(np.all(rib[ends, 1] < wall[ends, 1]))
        self.assertEqual(rib[:, 1].min(), 0.)
        np.testing.assert_allclose(np.linalg.norm(rib[:, 3:6], axis=1), 1., atol=1.e-6)

    def test_cliff_retains_colour_and_has_non_degenerate_uvs_on_the_return(self):
        points = np.array([[0., 0, 0], [1., 0, 0], [1., 1, 0], [0., 1, 0]])
        uv = points[:, :2]
        scan = np.column_stack([points, np.tile([0., 0., 1.], (4, 1)), uv])
        indices = np.array([0, 1, 2, 0, 2, 3], "u4")
        atlas = np.full((16, 16, 3), [80, 90, 112], "u1")
        atlas[:, 8:] = [55, 60, 85]
        v, faces, tint = island.cliff_surface(scan, indices, atlas)
        self.assertEqual(len(v), len(tint))
        self.assertGreater(tint[0, 0], tint[1, 0])
        self.assertGreater(tint[0, 0], tint[0, 2])
        self.assertTrue(np.all(tint[:, 3] == 1.))
        self.assertTrue(np.all(np.ptp(v[:4, 6:8], axis=0) > 20.))
        a, b, c = v[faces.reshape(-1, 3), 6:8].transpose(1, 0, 2)
        self.assertTrue(np.all(abs(np.linalg.det(np.stack([b-a, c-a], axis=1))) > 1.e-6))
        plain, _, tint = island.cliff_surface(scan, indices, None)
        np.testing.assert_array_equal(plain[:4, 6:8], uv)
        self.assertIsNone(tint)

    def test_strata_channels_share_extent_and_roughness_is_green(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            for kind, value in (("Albedo", (98, 71, 63)), ("Normal", (255, 128, 128)),
                                ("Roughness", 154), ("AO", 226)):
                pixels = np.full((16, 16, 3), value, "u1")
                self.assertTrue(cv2.imwrite(str(path / f"sample_{kind}.jpg"), pixels))
            _, n, arm = island_materials.strata_material(path, path, size=8)
            self.assertEqual(cv2.imread(str(path / n)).shape, (8, 8, 3))
            np.testing.assert_array_equal(cv2.imread(str(path / arm))[0, 0], [0, 154, 226])
            cv2.imwrite(str(path / "sample_AO.jpg"), pixels[:8, :8])
            with self.assertRaisesRegex(ValueError, "extent"):
                island_materials.strata_material(path, path, size=8)

    def test_cliff_supports_only_under_exposed_shoulders(self):
        rim = np.array([[-28., -12.], [28., -12.], [28., 12.], [-28., 12.]])
        self.assertFalse(list(island.cliff_supports(rim, rim, 114.)))
        edge = np.vstack((rim, [41., 0.]))
        blocks = list(island.cliff_supports(rim, edge, 114.))
        self.assertEqual(len(blocks), 1)
        p, direction, width = blocks[0]
        self.assertTrue(28. < p[0] < 41.)
        self.assertGreater(width, 13.)
        np.testing.assert_allclose(direction, [1., 0.])
        offset = np.array([15847., -6942.])
        translated = list(island.cliff_supports(rim+offset, edge+offset, 114.))
        np.testing.assert_allclose(translated[0][0], p+offset)

    def test_rockfall_uses_parent_seed_and_stays_above_water_outside_loose_snow(self):
        angles = np.arange(16)*np.pi/8
        rim = np.column_stack((np.cos(angles), np.sin(angles)))*16
        parent = (5482, rim+[260, 12], 118.)
        near_track = (54, rim*.25, 75.)
        ground = np.full((32, 32), 108., "f")
        flooded = np.full((32, 32), round((121.+512.)*(65535./5120.)), "u2")

        def place(parents, levels=None, snow=1000.):
            return list(island.rockfall(parents, ground, levels, self.route, 0., 29., snow))

        debris = place([parent])
        self.assertEqual(len(debris), 20)
        self.assertEqual(place([near_track, parent]), debris)
        self.assertTrue(all(y == 108. and row[2] == y for row, y in debris))
        sizes = [row[5] for row, _ in debris]
        self.assertGreater(max(sizes), 10*min(sizes))
        self.assertFalse(place([parent], levels=flooded))
        self.assertFalse(place([parent], snow=650.))
        self.assertFalse(place([]))

    def test_alpine_rocks_follow_grade_independently_of_yaw(self):
        from scipy.spatial.transform import Rotation
        grade = np.array([.73, -.2])
        uphill = np.array([grade[0], 0., grade[1]])
        expected = np.array([0., 1., 0.])-.77*uphill
        for angle in (0, 1.3, -2.54):
            q = island.bed_rotation(angle, grade)
            self.assertAlmostEqual(np.linalg.norm(q), 1)
            np.testing.assert_allclose(Rotation.from_quat(q).apply([0, 1, 0]),
                                       expected/np.linalg.norm(expected))

    def test_surf_variants_keep_inland_identity_and_position_keys(self):
        palette = {"coast": ["basalt"], "bank": ["basalt"]}
        groups = {"basalt": [("base", "stone")], "surf": [("wave", "wet")]}
        chosen = set()
        for x in range(64):
            def at(family, surf):
                return island.prototype_at(family, x, 12., palette, groups, surf=surf)
            self.assertEqual(at("bank", False), at("bank", True))
            self.assertEqual(at("coast", False)[0], at("coast", True)[0])
            self.assertEqual(at("coast", False)[2], "base")
            chosen.add(at("coast", True)[2])
        self.assertEqual(chosen, {"base", "wave"})

    def test_stone_shell_closes_cut_sides_but_leaves_buried_bases(self):
        points = np.array([[0., 0, 0], [1., 0, 0], [1., 1, 0], [0., 1, 0]])
        # Split UVs must not count as an open edge.
        front = points[[0, 1, 2, 0, 2, 3]]
        shell, faces = rock.rock_shell(front, np.arange(6))
        self.assertEqual(len(shell), 8)
        self.assertGreater(np.ptp(shell[:, 2]), .05)
        edges = np.vstack([faces[:, pair] for pair in ((0, 1), (1, 2), (2, 0))])
        self.assertEqual(len(set(map(tuple, edges))), len(edges))
        self.assertEqual(set(map(tuple, edges)), set(map(tuple, edges[:, ::-1])))
        self.assertIsNone(rock.rock_shell(shell, faces))
        cap = np.array([[0., 0, 0], [1., 0, 0], [0., 0, 1], [.3, 1, .3]])
        self.assertIsNone(rock.rock_shell(cap, np.array([0, 3, 1, 1, 3, 2, 2, 3, 0])))

    def test_loose_voxel_fragments_are_removed_and_indices_remapped(self):
        pos = np.arange(21).reshape(-1, 3)
        faces = np.array([[1, 2, 4], [0, 3, 5], [5, 6, 0]])
        vertices, normals, triangles = rock.main_component(pos, -pos, faces)
        np.testing.assert_array_equal(vertices, pos[[0, 3, 5, 6]])
        np.testing.assert_array_equal(normals, -vertices)
        np.testing.assert_array_equal(triangles, [[0, 1, 2], [2, 3, 0]])

    def test_spall_follows_the_snow_line_and_preserves_course_buffer(self):
        terrain = np.full((32, 32), 3850.)
        sites = [("nunatak", 55., 3850., z, .1, 12., 1.) for z in range(-800, -50, 25)]
        def place(line):
            return list(island.alpine_groups(sites, terrain, self.route, line, 0, 29))
        for line in (0, 3950):
            self.assertEqual(place(line), sites)
        rocks = place(1650.)
        self.assertIn("spall", [r[0] for r in rocks])
        for family, x, _, z, _, size, _ in rocks:
            self.assertGreater(island.route_clearance(x, z, self.route), 42 + size)

    def test_snow_shoulders_leave_the_course_and_wet_cells_open(self):
        height = np.full((32, 32), 1870.)
        canopy = np.zeros_like(height)

        def rows(line=1650., cover=canopy, levels=None):
            return list(island.snow_shoulders(height, cover, self.route, line, 0, 29, levels))

        self.assertFalse(rows(0))
        self.assertFalse(rows(1850))
        self.assertFalse(rows(cover=canopy+160.))
        self.assertFalse(rows(levels=np.full(height.shape, 33000, dtype=np.uint16)))
        rocks = rows()
        self.assertEqual(rocks, rows())
        self.assertEqual({r[0] for r in rocks}, {"rime", "spall"})
        self.assertEqual({np.sign(r[1]) for r in rocks}, {-1., 1.})
        for _, x, y, z, _, size, _ in rocks:
            self.assertGreater(island.route_clearance(x, z, self.route), 42.+size)
            self.assertAlmostEqual(y, 1870.)

    def test_frost_scree_preserves_parents_and_excludes_run(self):
        terrain = np.full((32, 32), 3850.)
        parents = [("rime", 50., 3850., z, .1, 21., 1.) for z in range(-800, -50, 25)]

        def extras(sites, line, bed=terrain):
            rows = list(island.frost_scree(sites, bed, self.route, line, 0, 29))
            self.assertEqual(rows[:len(sites)], sites)
            return rows[len(sites):]

        for line in (0., 3700.):
            self.assertFalse(extras(parents, line))
        self.assertFalse(extras(parents, 1650., np.full_like(terrain, 1630.)))
        fragments = extras(parents, 1650.)
        self.assertEqual(fragments, extras(parents[:10], 1650.) + extras(parents[10:], 1650.))
        self.assertEqual({row[0] for row in fragments}, {"frostchip", "frostledge"})
        for _, x, y, z, _, size, _ in fragments:
            self.assertGreater(island.route_clearance(x, z, self.route), 42.+size)
            self.assertLessEqual(size, 3.1)
            self.assertAlmostEqual(y, 3850.)

    def test_contact_rim_follows_slopes_and_is_closed(self):
        vertices = np.array([[x, y, z] for y in (0., 1.) for x, z in
                             ((-.5, -.5), (.5, -.5), (.5, .5), (-.5, .5))])
        triangles = np.array([[a, (a+1)%4, a+4, a+4, (a+1)%4, (a+1)%4+4]
                              for a in range(4)])
        section = skirts.footprint(vertices, triangles)
        heights = np.arange(64*64, dtype="f").reshape(64, 64)
        self.assertIsNone(skirts.make_skirt(heights, section, (0, 0), .54, 11.99))
        self.assertIsNone(skirts.make_skirt(heights, section*.1, (0, 0), .54, 60))
        pos, normal, uv, faces = skirts.make_skirt(heights, section, (0, 0), .54, 18)
        n = len(section)
        # Three duplicate vertices allow a full texture repeat at the seam.
        self.assertEqual((len(pos), len(faces)), (3*n+3, 4*n))
        self.assertTrue(np.all(pos[2*n:3*n, 1] < skirts.terrain_y(heights, pos[2*n:3*n, ::2])))
        self.assertTrue(np.all(normal[:, 1] > 0))
        np.testing.assert_allclose(np.linalg.norm(normal, axis=1), 1)
        self.assertTrue(np.isfinite(uv).all())
        self.assertTrue(any(n-1 in face and 3*n in face for face in faces))
        np.testing.assert_array_equal(pos[-3:], pos[:3*n:n])
        np.testing.assert_array_equal(normal[-3:], normal[:3*n:n])
        delta = uv[-3:] - uv[:3*n:n]
        self.assertGreater(delta[0, 0], 0.)
        np.testing.assert_allclose(delta[:, 0], round(delta[0, 0]))
        np.testing.assert_array_equal(delta[:, 1], 0.)

    def test_contact_on_a_banked_cut_uses_the_instance_rotation_once(self):
        from scipy.spatial.transform import Rotation
        points = np.array([[x*r, y, z*r] for y, r in [(0., .41), (1., .5)]
                           for x, z in ((-1,-1),(1,-1),(1,1),(-1,1))])
        triangles = np.array([[a,(a+1)%4,a+4,a+4,(a+1)%4,(a+1)%4+4] for a in range(4)])
        quat = island.bed_rotation(.73, (.42, -.15))
        def rim(verts, stretch, angle, rotation=None):
            contacts = skirts.RockSkirts()
            return contacts.add(None, (verts, triangles), (0.,93.,0.), angle, 24., stretch,
                                lambda xz: 100. + .42*xz.reshape(-1,2)[:,0], rotation=rotation)
        oriented = Rotation.from_quat(quat).apply(points*[1., .85, 1.])
        expected = rim(oriented, 1., 0.)
        self.assertIsNotNone(expected)
        np.testing.assert_allclose(rim(points,.85,.73,quat), expected, atol=1e-5)

    def test_skirt_requires_real_contact_after_rotation_and_stretch(self):
        points = np.array([[x*r, y, z*r] for y, r in [(0., .2), (1., .5)]
                           for x, z in ((-1,-1),(1,-1),(1,1),(-1,1))])
        triangles = np.array([[a,(a+1)%4,a+4,a+4,(a+1)%4,(a+1)%4+4] for a in range(4)])
        contacts = skirts.RockSkirts()

        def sample(xz):
            q = xz.reshape(-1, 2)
            return 100. + .04*q[:, 0]

        def add(y, scale, stretch):
            contacts.add(None, (points, triangles), (0.,y,0.), .52, scale, stretch, sample)

        add(101., 24., 1.)   # The tall edge never touches the terrain.
        add(52., 24., 1.)    # Completely buried.
        add(92., 11., 1.)    # Narrow rock.
        add(98., 24., 2.)    # The buried part is smaller than the crown.
        self.assertFalse(contacts.tiles)
        add(82., 24., 1.25)
        pos, normal, uv, faces = contacts.tiles[(20,20)][0]
        self.assertTrue(np.isfinite(uv).all())
        n = len(pos)//3 - 1
        rim = pos[2*n:3*n]
        self.assertTrue(np.all(rim[:,1] < sample(rim[:, ::2])))

    def test_long_cliff_apron_has_no_vertical_lip_or_stretched_uvs(self):
        # A long narrow footprint used to produce a near-vertical wall
        # at either end because the rim followed rays from the centre.
        section = np.array([[-.5,-.05],[.45,-.05],[.5,-.05],[.5,.05],[-.5,.05]])
        y = np.indices((1024,1024), dtype="f")[0]*21.
        pos, normal, uv, faces = skirts.make_skirt(y, section, (0.,0.), .64, 144.)
        n = len(pos)//3 - 1
        self.assertGreater(n, len(section))
        rim = pos[n:2*n]
        lip = rim[:, 1] - skirts.terrain_y(y, rim[:, ::2])
        self.assertLessEqual(lip.max(), .641)
        a,b,c = pos[faces].transpose(1,0,2)
        geom = np.cross(b-a,c-a)
        self.assertGreater(geom[:,1].min(), 0.)
        a,b,c = uv[faces].transpose(1,0,2)
        u,v = b-a,c-a
        areas = np.abs(u[:,0]*v[:,1]-u[:,1]*v[:,0])
        self.assertGreater(areas.min(), 0.)
        self.assertLess((np.linalg.norm(geom,axis=1)/areas).max(), 44.)

    def test_sky_access_limits_ambient_in_valleys_without_wrapping_the_world(self):
        h = np.zeros((51, 79), dtype="f")
        np.testing.assert_array_equal(island_materials.valley_visibility(h, 2.), 1.)
        h[:, :4] = 15.
        access = island_materials.valley_visibility(h, 2.)
        self.assertLess(access[20, 4], access[20, 16])
        self.assertEqual(access[20, -1], 1.)
        self.assertEqual(access[20, 3], 1.)

    def test_shingle_survives_slope_and_respects_the_final_soil_mask(self):
        rng = np.random.default_rng(42)
        p = rng.normal(size=(500, 3))
        p *= .5 / np.linalg.norm(p, axis=1, keepdims=True)
        p[:, 1] += .5
        indices = shingle.ConvexHull(p).simplices
        flat = skirts.footprint(p, indices, level=.24)
        tilted = skirts.footprint(p, indices, level=.24, grade=(.5, 0.))
        self.assertGreater(tilted[:, 0].mean(), flat[:, 0].mean()+.06)

        def colony(x=200., sand=0, h=34.):
            deposit = shingle.Shingle(None)
            shapes = list(shingle.fracture(p))
            deposit.fans = [shingle.fan(shapes, i) for i in range(4)]
            deposit.add(184, p, indices, (x, 30., 0.), .6, 10.,
                        np.full((32, 32), h, "f"), np.full((32, 32), sand, "u1"),
                        0., 29., self.route)
            return deposit

        first = colony()
        self.assertGreater(first.count, 10)
        self.assertEqual(first.instances, colony().instances)
        self.assertLessEqual(len(first.instances), 7)
        self.assertEqual(colony(x=0.).count, 0)
        self.assertEqual(colony(sand=215).count, 0)
        self.assertEqual(colony(h=28.99).count, 0)
        for centers, (v, n, uv, faces) in first.fans:
            np.testing.assert_array_equal(centers[:, 1], 0.)
            self.assertLessEqual(v[:, 1].max(), .65*.30*1.23)
            self.assertTrue(np.isfinite(uv).all())
            np.testing.assert_allclose(np.linalg.norm(n, axis=1), 1.)
            self.assertLess(v[:, 1].min(), 0.)
            self.assertGreater(v[:, 1].max(), 0.)
            # Export may split UV seams, but keeps every triangle, normal
            # and winding, with a non-degenerate projection on steep sides.
            xyz, nn, st, tris = shingle.unwrap(v, n, uv, faces)
            np.testing.assert_array_equal(xyz[tris], v[faces])
            np.testing.assert_array_equal(nn[tris], n[faces])
            a, b, c = st[tris].transpose(1, 0, 2)
            u, w = b-a, c-a
            self.assertTrue(np.all(np.abs(u[:, 0]*w[:, 1]-u[:, 1]*w[:, 0]) > 1.e-12))
            # Each stone must be closed and have consistent winding.
            edges = np.vstack([faces[:, pair] for pair in ((0, 1), (1, 2), (2, 0))])
            self.assertEqual(set(map(tuple, edges)), set(map(tuple, edges[:, ::-1])))

    def test_strand_stones_are_closed_without_thin_faces(self):
        mesh = island_materials.beach_pair(3)
        p = np.array(mesh["positions"])
        faces = np.array(mesh["indices"]).reshape(-1,3)
        self.assertEqual(len(faces),32)
        self.assertLessEqual(np.abs(p).max(),1.)
        for stone in range(2):
            ring = p[stone*10:stone*10+10]
            self.assertTrue(np.all(ring[:5,1]<0.))
            self.assertTrue(np.all(ring[5:,1]>0.))
            tri = faces[stone*16:stone*16+16]-10*stone
            self.assertTrue(((tri>=0)&(tri<10)).all())
            edges = np.vstack([tri[:, pair] for pair in ((0,1),(1,2),(2,0))])
            self.assertEqual(set(map(tuple,edges)),set(map(tuple,edges[:,::-1])))
            a,b,c = ring[tri].transpose(1,0,2)
            fn = np.cross(b-a,c-a)
            self.assertTrue(((fn*(a-ring.mean(axis=0))).sum(axis=1)>0).all())
            lengths = ((a-b)**2+(b-c)**2+(c-a)**2).sum(axis=1)
            quality = 2*np.sqrt(3)*np.linalg.norm(fn,axis=1)/lengths
            self.assertGreater(quality.min(),.70)

    def test_stranded_logs_and_upper_stones_follow_outer_sand(self):
        side = 512
        x = (np.arange(side)+.5)*(40000./side)-20000.
        height = np.broadcast_to(29.+.135*(x-3000.), (side,side)).copy()
        dry = np.full(height.shape, 255, 'u1')
        empty = dry*0
        ocean = dunes.exterior_sea(height,29.)
        def sweep(mask=dry, trees=empty, water=ocean, route=self.route):
            return list(dunes.storm_line(height, mask, trees, water, route, 0., 29.,
                                         [(3000.,-430.,90.,1.), (3000.,-730.,80.,1.)]))
        a = sweep()
        self.assertEqual(a,sweep())
        json.dumps(a,allow_nan=False)
        self.assertEqual({s[0] for s in a},{"beachblock","wrack"})
        for kind,x,y,z,yaw,size,stretch in a:
            self.assertGreater(y,31.)
            self.assertLess(y,39.)
            self.assertAlmostEqual(y,29.+.135*(x-3000.),places=5)
            if kind=="wrack":
                self.assertLess(size,5.)
                self.assertLess(y,33.4)
        self.assertFalse(sweep(mask=empty))
        self.assertFalse(sweep(trees=dry))
        self.assertFalse(sweep(water=empty))
        protected = dict(self.route,lateral=[3020.]*3,origin=[3020.,0.,500.],length=2400.)
        self.assertFalse(sweep(route=protected))

    def test_beach_override_preserved_on_restage(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root/"effects").mkdir()
            (root/"world.effects").write_text('{"procedurals":[]}')
            (root/"scree.procedural.meta").write_text("guid=scree")
            (root/"scree.procedural").write_text(json.dumps({"nodes":[
                {"type":"GpuMeshInstances", "mesh":{"terrainMaterial":3}}]}))
            template = TOOLS/"procedurals/beach_stones.procedural"
            guid = template.with_suffix(".procedural.meta").read_text().splitlines()[0].split("=")[1]
            beach = root/"effects"/(guid+".procedural")
            beach.write_bytes(template.read_bytes())
            grass = TOOLS/"procedurals/island_surface.procedural"
            grass_id = grass.with_suffix(".procedural.meta").read_text().splitlines()[0].split("=")[1]
            layer = root/"effects"/(grass_id+".procedural")
            layer.write_bytes(grass.read_bytes())
            for name in island_materials.EXTRA_PLANTS:
                (root/name).touch()
            island_materials.stage_scree(root, root)
            nodes = json.loads(layer.read_text())["nodes"]
            self.assertGreater(nodes[2]["values"]["heath"], 0)
            self.assertGreaterEqual(nodes[0]["values"]["value"], 3)
            self.assertLessEqual(nodes[0]["values"]["value"], 4)
            self.assertGreater(nodes[3]["values"]["meadowPockets"], .7)
            self.assertGreaterEqual(nodes[3]["values"]["cardDensity"], 3)
            self.assertLessEqual(nodes[3]["values"]["cardDensity"], 6)
            self.assertGreater(nodes[1]["values"]["value"], 1.)
            self.assertGreater(nodes[3]["values"]["width"], 1.)
            self.assertEqual(nodes[3]["values"]["siteSeed"], 1929380)
            self.assertGreaterEqual(nodes[3]["values"]["ceiling"] - 250, 1020)
            config = json.loads(beach.read_text())["nodes"][2]["values"]
            self.assertEqual(config["siteSeed"], 5846594)
            self.assertEqual(config["shoreBoost"], 28.)
            self.assertEqual(config["shapeVariation"], .68)
            nodes[0]["values"]["value"] = .17
            nodes[3]["values"]["ceiling"] = 725
            layer.write_text(json.dumps({"nodes": nodes}))
            island_materials.stage_scree(root, root)
            self.assertEqual(json.loads(layer.read_text())["nodes"], nodes)
            self.assertEqual(json.loads(beach.read_text())["nodes"][2]["mesh"]["terrainMaterial"], 3)
            beach.write_text('{"nodes":[]}')
            layer.write_text('{"nodes":[]}')
            island_materials.stage_scree(root, root)
            self.assertEqual(json.loads(layer.read_text())["nodes"], [])
            self.assertEqual(json.loads(beach.read_text())["nodes"], [])
            self.assertEqual(json.loads((root/"world.effects").read_text())["procedurals"], ["scree"])

    def test_turf_scan_repeats_and_flips_the_row_normal(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in ("Albedo", "Normal", "Roughness", "Displacement", "AO"):
                img = np.full((16, 16, 3), (255, 60, 110), "u1")
                if name == "Displacement":
                    img[::2] = 201
                self.assertTrue(cv2.imwrite(str(root / (name+".jpg")), img))
            maps = island_materials.turf_layer(root, 32, 2)
            for m in maps:
                np.testing.assert_array_equal(m[:16], m[16:])
                np.testing.assert_array_equal(m[:, :16], m[:, 16:])
            np.testing.assert_allclose(maps[1][2, 1], [110, 195], atol=2)
            self.assertGreater(maps[4].std(), 10)
            # Five repeats do not divide the texture resolution. A cropped
            # tile would introduce a sixth partial cycle at the boundary.
            img = np.full((16, 16), 32, "u1")
            img[4:11] = 192
            self.assertTrue(cv2.imwrite(str(root / "Displacement.jpg"), img))
            moss = island_materials.turf_layer(root, 64, 5)
            self.assertTrue(all(m.shape[:2] == (64, 64) for m in moss))
            column = moss[4][:, 0] > 100.
            self.assertEqual(np.count_nonzero(column & ~np.roll(column, 1)), 5)
            self.assertFalse(column[0] or column[-1])
            cv2.imwrite(str(root / "AO.jpg"), np.zeros((12, 16), "u1"))
            with self.assertRaisesRegex(ValueError, "square AO"):
                island_materials.turf_layer(root, 32, 2)

    def test_moss_pads_have_a_shared_repeatable_mask_and_avoid_hollows(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            folder = root / "carpet"
            folder.mkdir()
            for name in ("Albedo", "Normal", "Roughness", "AO", "Opacity", "Displacement"):
                image = np.full((32,32,3), (255,125,133) if name == "Normal" else 164, "u1")
                if name == "Opacity":
                    image[:] = 0
                    image[6:26,6:26] = 255
                self.assertTrue(cv2.imwrite(str(folder / (name+".jpg")), image))
            def bed():
                shape = (128,128)
                return (np.zeros((*shape,3), "f"), np.full((*shape,2), 127.5, "f"),
                        np.zeros(shape, "f"), np.zeros(shape, "f"), np.full(shape, 117., "f"))
            hill = np.full((128,128), 13., "f")
            hill[:, 40:76] = -24.
            a, b = bed(), bed()
            island_materials.moss_pads(root, a, hill)
            island_materials.moss_pads(root, b, hill)
            for x, y, base in zip(a, b, bed()):
                np.testing.assert_array_equal(x, y)
                np.testing.assert_array_equal(x[:,40:76], base[:,40:76])
            self.assertGreater(a[4].max(), 153.)
            self.assertTrue((a[4][:,0] > 117.).any())
            np.testing.assert_array_equal(a[4] > 117., a[0][..., 0] > 0.)
            cv2.imwrite(str(folder/"Normal.jpg"), np.zeros((40,40,3), "u1"))
            with self.assertRaisesRegex(ValueError, "sizes differ"):
                island_materials.moss_pads(root, bed(), hill)

    def test_meadow_flowers_keep_scanned_bed_at_seams(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"forbs.png"
            tile = np.full((128,128,3), (30,60,55), "u1")
            tile[54:74,54:74] = [202,195,248]
            self.assertTrue(cv2.imwrite(str(path), tile))
            flat = np.zeros((128,128), "f")
            coverage, pigment, rise = island_materials.field_flowers(path, 128, flat, flat)
            for field in [coverage, rise]:
                self.assertFalse(field[[0,-1], :].any())
                self.assertFalse(field[:, [0,-1]].any())
                self.assertGreater(field[64,64], field[40,40])
            self.assertTrue(((coverage >= 0.) & (coverage <= 1.)).all())
            np.testing.assert_array_equal(pigment[64,64], [248,195,202])
            self.assertTrue(cv2.imwrite(str(path), tile[:120]))
            with self.assertRaisesRegex(ValueError, "square forb"):
                island_materials.field_flowers(path, 128, flat, flat)

    def test_moss_rises_above_thatch_and_wraps_at_tile_edges(self):
        def maps():
            return [np.full((64,64)+s, v, "f")
                    for s,v in [((3,),60), ((2,),127.5), ((),180), ((),245), ((),115)]]

        hill = np.broadcast_to(np.linspace(-28., 28., 64, dtype="f"), (64,64))
        with patch.object(island_materials, "turf_layer", side_effect=lambda *args: tuple(maps())):
            a = island_materials.turf_bed(Path(), maps(), hill, hill*0)
            b = island_materials.turf_bed(Path(), maps(), np.roll(hill, 21, 1), hill*0)
        self.assertGreater(a[4][20,55] - a[4][20,8], 60.)
        self.assertGreater(a[1][20,0,0], 127.5)
        for channel, shifted in zip(a,b):
            np.testing.assert_allclose(np.roll(channel,21,1), shifted, atol=.001)

    def test_steep_turf_normals_pack_inside_the_unit_disk(self):
        def maps():
            return [np.full((32,32)+s, v, "f")
                    for s,v in [((3,),60), ((2,),238), ((),180), ((),245), ((),115)]]

        hill = np.tile([-24.,24.], (32,16)).astype("f")
        with patch.object(island_materials, "turf_layer", side_effect=lambda *args: tuple(maps())):
            xy = island_materials.turf_bed(Path(), maps(), hill, hill*0)[1]
        magnitude = np.linalg.norm(np.rint(xy)/127.5 - 1., axis=-1)
        self.assertGreater(magnitude.min(), .5)
        self.assertLess(magnitude.max(), 1.)

    def test_meadow_sprites_keep_overhanging_tips_and_center_roots(self):
        sheet = np.zeros((200, 200, 4), "u1")
        for i, x, y in ((1, 21, 12), (2, 156, 8), (3, 73, 110), (4, 117, 129)):
            sheet[y:y+57, x:x+16] = (32*i, 0, 0, 255)
        # One seed head crosses the sheet midpoint. Leave the other root
        # on that side untouched, even with bright transparent padding.
        sheet[12:19, 37:104] = (32, 0, 255, 255)
        sheet[24:31, 44:74] = (255, 255, 255, 0)
        packed = island_materials.meadow_sprites(sheet)
        for i in range(4):
            x, y = i%2*512, i//2*512
            cell = packed[y:y+512, x:x+512]
            self.assertFalse(cell[:9].any() or cell[502:].any())
            self.assertFalse(cell[:, :8].any() or cell[:, -8:].any())
            roots = cell[487:502, :, 3].sum(axis=0)
            self.assertGreater(roots.sum(), 4.)
            self.assertAlmostEqual(float(np.average(np.arange(512)+.5, weights=roots)), 256., delta=1.)
            self.assertAlmostEqual(float(cell[..., 2].max()), (32*(i+1)/255.)**2.2, places=5)
            self.assertEqual(float(cell[..., 0].max()), float(i == 0))
        for bad in (sheet[:, :, :3], sheet.astype("f"), None):
            with self.assertRaisesRegex(ValueError, "RGBA meadow"):
                island_materials.meadow_sprites(bad)
        sheet[100:, 100:] = 0
        with self.assertRaisesRegex(ValueError, "each quadrant"):
            island_materials.meadow_sprites(sheet)
        sheet[130:160, 10:40] = 255
        with self.assertRaisesRegex(ValueError, "Overlapping"):
            island_materials.meadow_sprites(sheet)

    def test_grass_coverage_threshold_changes_only_selected_alpha_mips(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / "tufts.png"
            atlas = np.full((1024, 1024, 4), 170, "u1")
            atlas[..., 3] = 0
            # Different periods exercise the first mip and the smaller
            # levels. An already matching level should remain untouched.
            atlas[:512, ::3, 3] = 255
            atlas[512:, ::4, 3] = 255
            self.assertTrue(cv2.imwrite(str(path), atlas))

            def cook(minimum):
                out = io.BytesIO()
                island_materials.grass_mips(out, path, min_cell=minimum)
                return np.frombuffer(out.getvalue(), "u1").reshape(-1, 4)

            regular, corrected = cook(0), cook(64)
            np.testing.assert_array_equal(regular[:, :3], corrected[:, :3])
            offset = 0
            for n in (1024, 512, 256, 128, 64, 32, 16, 8, 4, 2, 1):
                level = slice(offset, offset+n*n)
                changed = np.any(regular[level, 3] != corrected[level, 3])
                self.assertEqual(changed, 64 <= n//2 < 512, n)
                offset += n*n
            with self.assertRaises(ValueError):
                cook(-1)
            with self.assertRaises(ValueError):
                cook(513)

    def test_grass_partial_coverage_survives_byte_rounding(self):
        mask = np.array([[40, 116], [40, 116]], dtype="f") / 255.
        result = island_materials.coverage_tile(mask, .25, .5, 256)
        self.assertEqual(int(result[0, 1]), 128)
        self.assertEqual(int(island_materials.coverage_tile(mask*0, .1).sum()), 0)

    def test_reed_root_gather_keeps_stems_and_neighbouring_cells(self):
        sheet = np.zeros((1024, 1024, 4), dtype="f")
        for x in (199, 256, 321):
            sheet[80:504, x-2:x+3] = [.15, .31, .06, .55]
        sheet[512:, 512:] = 1.  # a full-width strip
        original = sheet.copy()
        island_materials.gather_reed_roots(sheet)
        np.testing.assert_array_equal(sheet[:338], original[:338])
        np.testing.assert_array_equal(sheet[512:], original[512:])
        np.testing.assert_array_equal(sheet[:, 512:], original[:, 512:])
        np.testing.assert_array_equal(sheet[:, 256], original[:, 256])
        np.testing.assert_array_equal(sheet[465, [219, 256, 296]], original[465, [199, 256, 321]])
        self.assertFalse(sheet[465, [199, 321]].any())
        self.assertFalse(sheet[504:512].any())

    def test_complete_habitat_set_keeps_cells_disjoint_and_covered(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            self.assertEqual(island_materials.plant_grid(root), 2)
            cells = ("tufts.png", *island_materials.EXTRA_PLANTS)
            for i, name in enumerate(cells):
                image = np.zeros((1024, 1024, 4), "u1")
                # Narrow grasses next to broad leaves need different gains.
                image[:, :, i % 3] = 255
                image[:, ::1 + i, 3] = 255
                self.assertTrue(cv2.imwrite(str(root / name), image))
                if i == 1:
                    with self.assertRaisesRegex(ValueError, "Incomplete plant"):
                        island_materials.plant_grid(root)
            self.assertEqual(island_materials.plant_grid(root), 4)
            out = io.BytesIO()
            island_materials.grass_mips(out, root / cells[0])
            self.assertEqual(out.tell(), 4 * sum(4**i for i in range(12)))
            data = out.getbuffer()
            for size in (2048, 1024, 512):
                raw = np.frombuffer(data, "u1", size*size*4).reshape(size, size, 4)
                for i in range(4):
                    y, x = i // 2 * size//2, i % 2 * size//2
                    self.assertEqual(raw[y, x, 2-i%3], 255)
                    self.assertGreaterEqual(raw[y, x, 3], 96)
                data = data[size*size*4:]

    def test_meadow_thatch_uses_seed_heads_and_keeps_flower_and_shared_roots(self):
        scans = np.zeros((1024, 1024, 4), dtype="f")
        sprites = np.zeros_like(scans)
        for y in (0, 512):
            for x in (0, 512):
                scans[y+68:y+506, x+253:x+259] = [.6, .7, .2, .8]
                sprites[y+80:y+501, x+246:x+267] = [.35, .29, .11, .38]
        sprites[290:498, 660:872] = [.21, .3, .11, .4]
        sprites[60:100, 328:378] = [.98, .93, .78, 1.]
        sprites[572:612, 625:675] = [.66, .32, .21, .7]
        prior, source = scans.copy(), sprites.copy()
        result = island_materials.meadow_thatch(scans, sprites)
        np.testing.assert_array_equal(prior, scans)
        np.testing.assert_array_equal(source, sprites)
        np.testing.assert_array_equal(result[512:, :512], scans[512:, :512])
        self.assertTrue(np.all(result[:, :, :3] <= result[:, :, 3:]+1.e-6))
        for y, x in ((0, 0), (512, 512), (0, 512)):
            alpha = result[y:y+512, x:x+512, 3]
            self.assertFalse(alpha[:5].any() or alpha[-5:].any())
            self.assertFalse(alpha[:, :5].any() or alpha[:, -5:].any())
            self.assertGreater((alpha[479] >= .38).sum(), 50)
            self.assertTrue(alpha[495:502, 256].min() >= .38)
        self.assertGreater((result[:185, 282:500, 3] >= .38).sum(), 220)
        self.assertGreater((result[512:700, 530:740, 3] >= .38).sum(), 220)
        with self.assertRaisesRegex(ValueError, "meadow cells"):
            island_materials.meadow_thatch(scans[:20], sprites)

    def test_meadow_fescue_tapers_and_obeys_cell_threshold(self):
        pasture = np.zeros((1024, 1024, 4), dtype="f")
        for y in (0, 512):
            for x in (0, 512):
                # Alternating translucent and opaque stems make the
                # corrected and ordinary coverage diverge when filtered.
                pasture[y+95:y+506, x+135:x+267:3] = [.15, .12, .08, .85]
                pasture[y+236:y+506, x+201:x+219] = [.21, .22, .09, 1.]
        before = pasture.copy()
        fan = island_materials.meadow_fescue(pasture)
        np.testing.assert_array_equal(pasture, before)
        self.assertEqual(fan.shape, (512, 512, 4))
        self.assertTrue(np.all(np.isfinite(fan)))
        self.assertGreater((fan[455:496, 212:300, 3] >= .38).sum(), 200)
        self.assertGreater((fan[:256, :, 3] >= .38).sum(), 150)
        self.assertFalse(fan[:8, :, 3].any() or fan[:, :8, 3].any() or fan[:, -8:, 3].any())
        with self.assertRaisesRegex(ValueError, "meadow cells"):
            island_materials.meadow_fescue(pasture[:512])
        regular = list(island_materials._fescue_mips(fan, 0))
        corrected = list(island_materials._fescue_mips(fan, 32))
        self.assertEqual([len(a) for a in corrected], [512, 256, 128, 64, 32, 16, 8, 4, 2, 1])
        for a, b in zip(regular, corrected):
            np.testing.assert_array_equal(a[:, :, :3], b[:, :, :3])
            self.assertEqual(np.any(a[:, :, 3] != b[:, :, 3]), 32 <= len(a) < 512)
        with self.subTest("detached tip"):
            alpha = np.zeros((32, 32), "u1")
            alpha[12:, 14:18] = 220
            alpha[3:5, 6:8] = 190
            island_materials._trim_fescue_tips(alpha)
            self.assertTrue(np.all(alpha[12:, 14:18] == 220))
            self.assertTrue(np.all(alpha[3:5, 6:8] < 97))

    def test_fescue_cook_preserves_neighbouring_plant_mips_and_tail(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            rgba = np.zeros((1024, 1024, 4), "u1")
            for y in (0, 512):
                for x in (0, 512):
                    rgba[y+70:y+500, x+198:x+240] = [32, 127, 59, 255]
            for name in ("tufts.png", "pasture_scans.png", *island_materials.EXTRA_PLANTS):
                self.assertTrue(cv2.imwrite(str(root / name), rgba))
            sheet = np.zeros((128, 128, 4), dtype="u1")
            for y in (0, 64):
                for x in (0, 64):
                    sheet[y+8:y+58, x+28:x+38] = [74, 117, 153, 223]
            self.assertTrue(cv2.imwrite(str(root / "grassland.png"), sheet))

            def cook():
                stream = io.BytesIO()
                island_materials.grass_mips(stream, root / "tufts.png")
                return np.frombuffer(stream.getbuffer(), "u1")

            original = cook()
            self.assertTrue(cv2.imwrite(str(root / "pasture.png"), rgba))
            updated = cook()
            diff = original != updated
            offset = 0
            for n in (2048, 1024, 512, 256, 128, 64, 32, 16, 8, 4):
                level = diff[offset:offset+4*n*n].reshape(n, n, 4)
                size = n//4
                cell = level[:size, size:2*size]
                if size >= 8:
                    self.assertTrue(cell[:, :, 3].any(), n)
                cell[:] = False
                offset += 4*n*n
            self.assertEqual(len(diff)-offset, 20)
            self.assertFalse(diff.any())

    def test_meadow_billboards_replace_only_meadow_with_their_own_alpha(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in ("tufts.png", *island_materials.EXTRA_PLANTS):
                sheet = np.full((1024, 1024, 4), 255, dtype="u1")
                self.assertTrue(cv2.imwrite(str(root / name), sheet))
            sheet[:, :, 1] = 0
            sheet[:, 0::2, 3] = 0
            self.assertTrue(cv2.imwrite(str(root / "pasture_scans.png"), sheet))
            stream = io.BytesIO()
            island_materials.grass_mips(stream, root / "tufts.png")
            atlas = np.frombuffer(stream.getbuffer(), "u1", 2048**2*4).reshape(2048, 2048, 4)
            self.assertTrue((atlas[:1024, :1024:2, 3] == 0).all())
            self.assertTrue((atlas[:1024, 1:1024:2] == [255, 0, 255, 255]).all())
            self.assertTrue((atlas[1024:] == 255).all())
            self.assertTrue((atlas[:, 1024:] == 255).all())

    def test_marram_replaces_only_the_two_upper_verge_sprites(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            for name in ("tufts.png", *island_materials.EXTRA_PLANTS):
                sheet = np.full((1024, 1024, 4), 255, dtype="u1")
                self.assertTrue(cv2.imwrite(str(root / name), sheet))
            beach = root / "marram.png"
            self.assertTrue(cv2.imwrite(str(beach), sheet))
            with self.assertRaisesRegex(ValueError, "1024 by 512"):
                island_materials.grass_mips(io.BytesIO(), root / "tufts.png")
            sheet[:, :, :2] = 0
            self.assertTrue(cv2.imwrite(str(beach), sheet[:512]))
            stream = io.BytesIO()
            island_materials.grass_mips(stream, root / "tufts.png")
            atlas = np.frombuffer(stream.getbuffer(), "u1", 2048**2*4).reshape(2048, 2048, 4)
            self.assertTrue((atlas[1024:1536, :1024] == [255, 0, 0, 255]).all())
            self.assertTrue((atlas[1536:] == 255).all())
            self.assertTrue((atlas[:1024] == 255).all())
            self.assertTrue((atlas[:, 1024:] == 255).all())

    def test_plant_cutouts_use_original_alpha_and_require_stem_bases(self):
        opacity = np.zeros((256, 256), "u1")
        opacity[8:240, 16:96] = 255
        opacity[40:224, 146:192] = 183
        opacity[80:120, 40:70] = 0
        parts = list(island_understory.components(opacity))
        self.assertEqual(len(parts), 2)
        self.assertEqual(sum(m.sum() for region, m in parts), opacity.sum())
        layer = np.zeros((64, 32, 4), "f")
        with self.assertRaisesRegex(ValueError, "Unrooted"):
            island_understory.compose([(layer, 0, 360, 20, 1, (1, 1, 1))])
        layer[:, 14:17] = 1.
        tile = island_understory.compose([(layer, 0, 360, 20, 1, (1, 1, 1))])
        self.assertEqual(tile[500, 256, 3], 255)
        self.assertFalse(tile[-5:].any())

    def test_rgba_mips_retain_colour_and_coverage(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"tufts.png"
            rgba = np.zeros((1024, 1024, 4), "u1")
            rgba[:, ::2] = [36, 100, 215, 255]
            self.assertTrue(cv2.imwrite(str(path), rgba))
            stream = io.BytesIO()
            island_materials.grass_mips(stream, path)
            self.assertEqual(stream.tell(), sum(4*(1 << (2*i)) for i in range(11)))
            self.assertEqual(stream.getvalue()[-4:-1], bytes([215, 100, 36]))
            self.assertGreaterEqual(stream.getvalue()[-1], 96)

    def test_stems_crossing_the_atlas_midpoint_stay_with_their_roots(self):
        mask = np.zeros((40, 40), "u1")
        mask[6:40, 10] = 255
        mask[6, 10:26] = 190
        mask[2:, 30] = 240
        mask[1, 2] = 255
        (left, first), (right, second) = island_materials.grass_clumps(mask)
        self.assertEqual(left, slice(0, 26))
        self.assertEqual(right, slice(20, 40))
        self.assertEqual(first[6, 25], 190)
        self.assertEqual(first[1, 2], 0)
        self.assertEqual(second[6, 5], 0)
        self.assertEqual(second[6, 10], 240)

    def test_scanned_stems_respect_opacity_and_keep_two_original_tufts(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp)/"tufts.png"
            original = np.full((1024, 1024, 4), [0, 0, 255, 255], "u1")
            self.assertTrue(cv2.imwrite(str(path), original))
            colour = np.full((32, 64, 3), [0, 255, 0], "u1")
            opacity = np.full((32, 64), 255, "u1")
            opacity[:, 32:] = 0
            self.assertTrue(cv2.imwrite(str(path.with_name("wild_albedo.jpg")), colour))
            mask = path.with_name("wild_opacity.jpg")
            self.assertTrue(cv2.imwrite(str(mask), opacity[:, :32]))
            with self.assertRaisesRegex(ValueError, "same dimensions"):
                island_materials.grass_mips(io.BytesIO(), path)
            self.assertTrue(cv2.imwrite(str(mask), opacity))
            stream = io.BytesIO()
            island_materials.grass_mips(stream, path)
            atlas = np.frombuffer(stream.getbuffer(), "u1", 1024*1024*4).reshape(1024, 1024, 4)
            self.assertGreater(atlas[64, 256, 1], 245)
            self.assertEqual(atlas[64, 256, 3], 255)
            self.assertEqual(atlas[576, 768, 3], 0)
            for y, x in [(64, 768), (576, 256), (980, 768)]:
                np.testing.assert_array_equal(atlas[y, x], [255, 0, 0, 255])
