"""Asset-free checks for the optional NVIDIA forest converter."""

import io
import sys
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    try:
        import nvforest_scene as forest
        import forest_descent
        from nvforest_scene import np
        import vegetation_textures as textures
    except ModuleNotFoundError as e:
        if e.name not in {"cv2", "numpy"}:
            raise
        forest = None
    if forest:
        try:
            from nvforest_plants import raster
        except ModuleNotFoundError as e:
            if e.name != "numba":
                raise
            raster = None
finally:
    sys.path.pop(0)


@unittest.skipIf(forest is None, "Install the optional forest converter dependencies")
class ForestTests(unittest.TestCase):
    def test_island_canopy_bands_and_course(self):
        x = np.zeros(5)
        z = np.zeros(5)
        y = np.array([29, 180, 640, 1150, 2050], dtype=float)
        route = dict(origin=[0, 0, 1], spacing=1, length=100, lateral=[0, 0])
        on_course, _, _ = forest_descent.woodland(x, z, y, route)
        route["lateral"] = [100, 100]
        off_course, rows, _ = forest_descent.woodland(x, z, y, route)
        self.assertEqual(off_course[0], 0)
        self.assertTrue(np.all(off_course[1:] > on_course[1:]))
        self.assertTrue(np.all(on_course[1:] > 0))
        self.assertEqual(rows[1:].tolist(), [0, 1, 2, 3])
        rules = forest.mosaic_rules([{"name": "Prototype_0"}], "trees", canopy_rows="3 4 5 6")
        self.assertIn('rule "GPU canopy" 3 4 5 6', rules)

    def test_effects_stage_only_references_and_preserve_project_overrides(self):
        import json

        with TemporaryDirectory() as folder:
            root = Path(folder)
            terrain = root / "terrain"
            terrain.mkdir()
            library = Path(forest_descent.__file__).with_name("procedurals")
            graphs = list(library.glob("*.procedural"))
            self.assertGreaterEqual(len(graphs), 7)
            for graph in graphs:
                self.assertTrue(Path(str(graph) + ".meta").is_file(), graph.name)
            meta = (library / "alpine.procedural.meta").read_text()
            guid = dict(line.split("=", 1) for line in meta.splitlines())["guid"]
            (root / "override.procedural.meta").write_text(meta)
            override = (library / "alpine.procedural").read_text().replace("2150", "2440")
            (root / "override.procedural").write_text(override)
            zone = {"version": 2, "ecotopes": {"summit": {"mask": "snow", "assets": "a"}},
                    "assetPalettes": {"a": {"snowLine": 1650, "procedurals": [guid]}}}
            forest_descent.stage_effects(root, terrain, zone)
            definition = json.loads((terrain / "world.effects").read_text())
            spray, debris = definition["procedurals"]
            summit = definition["weather"]["ecotopes"]["summit"]
            self.assertEqual((summit["profile"], summit["temperatureC"]), ("heavyStorm", 7))
            self.assertLess(summit["sunScatterScale"], 1)
            zone["atmosphereScale"] = {"referenceY": 29, "heightScale": 2}
            zone["weather"] = {"ecotopes": {"summit": {"profile": "storm"}}}
            forest_descent.stage_effects(root, terrain, zone)
            staged = json.loads((terrain / "world.effects").read_text())
            self.assertEqual(staged["weather"], zone["weather"])
            self.assertTrue(all(staged[k] for k in ("ssr", "ssgi", "diffuseProbes")))
            forest_descent.stage_effects(root, terrain, zone, weather="clear")
            fixed = json.loads((terrain / "world.effects").read_text())
            self.assertEqual(fixed["weather"]["active"], "clear")
            self.assertNotIn("active", zone["weather"])
            self.assertEqual(staged["atmosphereScale"], zone["atmosphereScale"])
            self.assertEqual(definition["assetPalettes"], zone["assetPalettes"])
            assets = terrain / "effects"
            self.assertEqual({p.stem for p in assets.glob("*.procedural")}, {guid, spray, debris})
            self.assertEqual((assets / (guid + ".procedural")).read_text(), override)
            (root / "duplicate.procedural.meta").write_text(meta)
            with self.assertRaisesRegex(ValueError, "Duplicate procedural GUID"):
                forest_descent.stage_effects(root, terrain, zone)

    def test_descent_light_reaches_the_coast_and_keeps_fog_in_woods(self):
        zone = {"ecotopes": {"ridge": {"mask": "snow"}, "woods": {"mask": "meadow"},
                             "beach": {"mask": "heath"}, "water": {"mask": "wetland"}}}
        forest_descent.light_descent(zone)
        self.assertGreater(zone["startHour"], 16)
        self.assertLess(zone["startHour"] + 150 * 24 / zone["daySeconds"], 18)
        rows = zone["weather"]["ecotopes"]
        for name in ("ridge", "beach", "water"):
            self.assertGreater(rows["woods"]["fogDensityScale"], rows[name]["fogDensityScale"])
            self.assertGreater(rows["woods"]["sunScatterScale"], rows[name]["sunScatterScale"])
        self.assertTrue(zone["daylight"]["autoExposure"])

    def test_solar_stream_order(self):
        import struct

        with TemporaryDirectory() as folder:
            root = Path(folder)
            poses = [(0., 1., 2.), (3., 4., 5.)]
            for i in range(120):
                np.full((4, 4, 4), i+1, dtype="<f4").tofile(root / f"{i}.rgba32f")
            forest_descent.write_probe_stream(root, poses, 1, 10)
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
        result = forest_descent.probe_face(image, 2)
        self.assertEqual(result.shape, (2, 2, 4))
        self.assertEqual(result[0, 1, 0], 1000)
        self.assertEqual(result[1, 0, 1], 2000)
        with self.assertRaises(ValueError):
            forest_descent.probe_face(image[:7], 2)
        image[0, 0, 0] = np.nan
        with self.assertRaises(ValueError):
            forest_descent.probe_face(image, 2)

    def test_gpu_trees_store_prototypes_and_probabilities(self):
        src = {"large": np.full((1024, 1024), 64, dtype="u1"),
               "medium": np.zeros((1024, 1024), dtype="u1")}
        src["large"][:10] = 0
        weight = forest.canopy_density(src, (0, 4, 0))
        self.assertEqual((weight[512, 512], weight[0, 0], weight[50, 50]), (0, 0, 128))
        self.assertEqual(src["large"][512, 512], 64)
        rules = forest.mosaic_rules([{"name": "Prototype_14"}, {"name": "Fern_B"}], "trees")
        self.assertIn('canopy "trees#mesh.0/prim.0"', rules)
        self.assertIn('placed "trees#mesh.1/prim.0"', rules)

    def test_river_profiles_and_spline_producer(self):
        import struct

        curve = forest.valley_course()
        self.assertTrue(np.all(np.diff(curve[:, 0]) < 0))
        self.assertTrue(np.all(np.diff(curve[:, 1]) <= 0))
        data = forest.river_blob(curve)
        magic, count, speed, foam = struct.unpack_from("<4sIff", data)
        self.assertEqual((magic, count), (b"TRV1", len(curve)))
        self.assertTrue(speed > 0 and 0 < foam < 1)
        flow = np.frombuffer(data[16:], dtype="<f4").reshape(-1, 4)
        np.testing.assert_allclose(flow[:, :3], curve[:, :3])
        self.assertTrue(np.all(flow[:, 3] > curve[:, 3]))
        text = forest.bank_placement(curve, "models/rock.geometry#mesh.0/prim.0")
        self.assertIn('mesh "models/rock.geometry#mesh.0/prim.0"', text)
        self.assertIn("band 3.8 0", text)
        self.assertEqual(text.count("knot "), count - 4)

    def test_channel_carves_and_clears_planting_locally(self):
        h = np.full((1024, 1024), 35, dtype="f")
        plants = {
            key: np.full_like(h, 255, dtype="u1")
            for key in ("large", "medium", "small")
        }
        roi, wet = forest.cut_river(
            h,
            plants,
            np.array([[140, 30, 0, 40], [0, 29, 0, 50], [-140, 28, 0, 40]], dtype="f"),
        )
        self.assertLess(h[512, 512], 29)
        self.assertEqual(h[0, 0], 35)
        self.assertTrue(wet.max() == 255 and wet.min() == 0)
        self.assertEqual(wet.shape, h[roi].shape)
        for mask in plants.values():
            self.assertEqual(mask[512, 512], 0)
            self.assertEqual(mask[0, 0], 255)

    def test_crown_faces_point_out_and_tilt_up(self):
        uv = np.array([[0, 1], [1, 1], [1, 0], [0, 0]])
        p, coords = forest.crown_shell(np.array([[-2, -2, 0], [2, 2, 8]]), [uv, uv])
        quads = np.array(p).reshape(-1, 4, 3)
        n = np.cross(quads[:, 1] - quads[:, 0], quads[:, 2] - quads[:, 0])
        self.assertEqual(len(coords), len(p))
        self.assertTrue(np.all(n[:, 1] > 0))
        self.assertTrue(np.all(np.sum(n[:, [0, 2]] * quads[:, 0, [0, 2]], axis=1) > 0))

    def test_surface_mip_chain_linear_color_and_alpha(self):
        image = np.zeros((2, 2, 4), dtype="u1")
        image[1] = 255
        data = io.BytesIO()
        forest.mip_chain(data, image, srgb=True)
        self.assertEqual(data.getvalue()[:16], image.tobytes())
        # Half-white in linear light encodes as 188 in sRGB. Alpha stays linear.
        self.assertEqual(data.getvalue()[16:], bytes((188, 188, 188, 128)))

    def test_pixel_centres_and_axis_order(self):
        height = np.array([[0, 1], [4, 5]], dtype="f")
        step = 5000 / 8192
        origin = -2500 + step / 2
        self.assertAlmostEqual(forest.sample(height, origin, origin + step * 0.5), 2)
        self.assertAlmostEqual(forest.sample(height, origin + step * 0.5, origin), 0.5)

    def test_instances_are_children_of_import_rotation(self):
        with TemporaryDirectory() as folder:
            path = Path(folder) / "Woodland.gltf"
            model = forest.Model(path)
            xyz = np.eye(3, dtype="f")
            key = model.mesh(
                "wood", 0, xyz, xyz, xyz[:, :2], np.arange(3), instanced=True
            )
            model.instance(key, "first", (1, 2, 3))
            model.instance(key, "second", (3, 2, 1))
            model.mesh("grove", 1, xyz, xyz, xyz[:, :2], np.arange(3))
            model.save()
            doc = forest.read(path)
            root = doc["nodes"][doc["scenes"][0]["nodes"][0]]
            self.assertEqual(root["rotation"], [0, 1, 0, 0])
            self.assertEqual(
                [doc["nodes"][i]["mesh"] for i in root["children"]], [0, 0, 1]
            )
            self.assertEqual(
                doc["buffers"][0]["byteLength"], path.with_suffix(".bin").stat().st_size
            )

    def test_mosaic_palette_and_rules(self):
        with TemporaryDirectory() as folder:
            path = Path(folder) / "ecotopes.bin"
            forest.mosaic_paint(path, blocks=2, side=16)
            attr = np.zeros((32, 32, 3), "u1")
            attr[:, :, 1] = 92
            forest.apply_ecotope_paint(path, attr, side=16)
            self.assertTrue(np.all(attr[:, :, 1] == 92))
            self.assertGreater(int(attr[:, :, 0].max()), 180)
            self.assertGreater(int(attr[:, :, 2].max()), 180)
            self.assertTrue(np.all(attr.astype("i")[:, :, [0, 2]].sum(axis=2) <= 255))
            first = path.read_bytes()
            forest.mosaic_paint(path, blocks=2, side=16)
            self.assertEqual(first, path.read_bytes())
        text = forest.mosaic_rules([{"name": "Grove_0_1"}, {"name": "Pine_habitat2"}],
                                   "content/a.geometry")
        self.assertIn('rule "Layered branches" 3 4 5', text)
        self.assertIn('rule "Detailed trees" 5', text)
        self.assertIn('placed "content/a.geometry#mesh.1/prim.0"', text)

    def test_indexed_habitat_reconversion(self):
        import struct

        with TemporaryDirectory() as folder:
            path = Path(folder) / "ecotopes.bin"
            data = struct.pack("<4sIIB", b"ECO1", 1, 2, 4)
            for i, (h, w) in enumerate(((0, 0), (255, 0), (0, 255), (0, 100))):
                data += bytes((1, ord("A") + i, h, w))
            data += struct.pack("<II8B", 4, 4, 3, 1, 0, 0, 191, 64, 0, 0)
            path.write_bytes(data)
            attr = np.full((2, 2, 3), 77, "u1")
            forest.apply_ecotope_paint(path, attr, side=2)
            np.testing.assert_array_equal(attr[0, 0], [75, 77, 64])
            path.write_bytes(data[:-1])
            with self.assertRaises(ValueError):
                forest.apply_ecotope_paint(path, attr, side=2)

    def test_detail_lods_and_branch_contrast(self):
        paths = [Path(p) for p in ("SM_Pine_1", "Oak", "Birch", "Shrub", "Cornus", "Ivy")]
        groups = dict(large=[0, 1], medium=[2], small=[3], groundcover=[4, 5])
        np.testing.assert_array_equal(
            forest.detail_radii(paths, groups, False), [0, 52, 24, 11, 0, 11]
        )
        np.testing.assert_array_equal(
            forest.detail_radii(paths, groups, True), [60, 0, 0, 0, 0, 0]
        )
        alpha = np.ones((128, 128), "f")
        green = np.full((128, 128), 120, "u1")
        np.testing.assert_allclose(forest.crown_detail(alpha, green), 0, atol=1e-5)
        alpha[:, 60:68] = 0
        detail = forest.crown_detail(alpha, green)
        self.assertLess(detail[64, 64], 0)
        self.assertGreater(detail[64, 80], 0)

    def test_packed_surface_and_coverage(self):
        image = np.zeros((4, 8, 4), dtype="u1")
        image[1, 3] = (35, 156, 80, 196)
        image[1, 4] = (95, 55, 80, 255)
        base, normal, packed = textures.pack_tile(image)
        np.testing.assert_array_equal(image[:, :, 3], base[:, :, 3])
        self.assertGreater(packed[1, 3, 0], packed[1, 4, 0])
        self.assertGreater(packed[1, 3, 3], packed[1, 4, 3])
        self.assertTrue(np.all(normal[:, :, 0] > 127))
        inputs = {k: np.full(image.shape[:2], v, "u1") for k, v in
                  zip(("transmission", "roughness", "ao", "tint"), (4, 12, 72, 81))}
        with TemporaryDirectory() as folder:
            paths = textures.write_set(Path(folder) / "Leaf", image, tile_size=4, **inputs)
            read = lambda p: textures.cv2.imread(str(p), textures.cv2.IMREAD_UNCHANGED)
            self.assertEqual(read(paths[2])[0, 0].tolist(), [4, 12, 72, 81])
            # Padding on either side of a tile boundary must not pick up its neighbour.
            self.assertEqual(read(paths[0])[2, 3].tolist(), [35, 156, 80, 0])
            self.assertEqual(read(paths[0])[2, 4].tolist(), [95, 55, 80, 0])
        with self.assertRaises(ValueError):
            textures.pack_tile(image, roughness=image[:1, :, 0])

    def test_plant_metadata(self):
        height = np.array([-1, 0, 3, 48, 80])
        channels = forest.wind_channels(height, 0.8, 0.43)
        np.testing.assert_allclose(48 * channels[:, 0] ** 2, np.clip(height, 0, 48))
        np.testing.assert_allclose(channels[:, 3], 1)
        with TemporaryDirectory() as folder:
            model = forest.Model(Path(folder) / "Tree.gltf")
            leaves = model.plant_material("Leaves")
            bark = model.plant_material("Wood", bark=True)
            model.save()
            for material in (leaves, bark):
                m = model.doc["materials"][material]
                self.assertTrue(m["extensions"]["SMVK_materials_vegetation"]["enabled"])
                self.assertEqual(m["pbrMetallicRoughness"]["metallicFactor"], 0)
                self.assertEqual("metallicRoughnessTexture" in m["pbrMetallicRoughness"],
                                 material == leaves)

    def test_oriented_twig_and_sliced_canopy(self):
        if raster is None:
            self.skipTest("Numba unavailable")
        xyz = np.array([[0, 0, 0], [1, 0, 0], [0, 0, 1]], dtype="f")
        tex = np.full((1, 1, 4), 255, dtype="u1")
        mats = np.tile(np.eye(4, dtype="f")[:3], (3, 1, 1))
        mats[:, 1, 3] = [0.1, 0.5, 0.9]
        for layers in (1, 3):
            color = np.zeros((layers, 16, 16, 4), dtype="u1")
            depth = np.full(color.shape[:-1], -np.inf, dtype="f")
            raster(
                xyz,
                xyz[:, :2].copy(),
                np.array([[0, 1, 2]], dtype="i"),
                mats,
                tex,
                0,
                np.zeros(3),
                np.ones(3),
                color,
                depth,
            )
            np.testing.assert_allclose(depth[:, 10, 4], mats[-layers:, 1, 3])
            self.assertTrue(np.all(color[:, 10, 4, 3] == 255))
            self.assertFalse(color[:, 2, 14, 3].any())
