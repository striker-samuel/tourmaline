"""District planning and DDGI layout checks without Vulkan or source assets."""
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import world_probe_plan as planner
sys.path.pop(0)


class Surface:
    origin = -512., -512.
    size = 1024.

    @staticmethod
    def height(x, z):
        return 80. if z < 0 else -12.


class ProbePlanTests(unittest.TestCase):
    def test_weather_override_is_shared_by_the_trace_and_the_cube_sweep(self):
        from unittest.mock import patch

        def run(*cmd, env, stdout, **kwargs):
            calls.append(env.get("TOURMALINE_WEATHER"))
            self.assertEqual(env["TOURMALINE_PIPELINE_CACHE_DIR"], "warm")
            if "TOURMALINE_PROBE_SWEEP" in env:
                Path(stdout.name).with_name("59.rgba32f").touch()

        with tempfile.TemporaryDirectory() as tmp, \
             patch.dict(planner.os.environ, TOURMALINE_WEATHER="heavyStorm",
                        TOURMALINE_PIPELINE_CACHE_DIR="warm"), \
             patch.object(planner.subprocess, "run", run), patch.object(planner, "validate_page"):
            for name in (None, *planner.WEATHER_PROFILES):
                root = Path(tmp) / str(name)
                calls = []
                job = dict(id="pier", pages=[[0, 0, 0, 0]], eye=[0, 1, 0],
                           probes=[[0, 1, 0, 10]])
                planner.write_jobs(root, dict(weather=name, jobs=[job], pins=[]))
                planner.bake_jobs(root, root / "benchmark", root / "input.pak", [])
                self.assertEqual(calls, [name, name])
                self.assertEqual(planner.collection_jobs([root])[1], 1)
                # A subsequent change cannot relabel a completed district.
                (root / "districts.json").write_text(json.dumps(dict(
                    weather=None if name else "storm", jobs=[job], pins=[])))
                with self.assertRaisesRegex(ValueError, "weather|Weather"):
                    planner.collection_jobs([root])

    def test_mixed_weather_and_unknown_weather_fail_before_collection(self):
        with tempfile.TemporaryDirectory() as tmp:
            a, b = Path(tmp) / "a", Path(tmp) / "b"
            with self.assertRaisesRegex(ValueError, "Unknown weather"):
                planner.write_jobs(a, dict(weather="mist", jobs=[], pins=[]))
            self.assertFalse(a.exists())
            planner.write_jobs(a, dict(weather="storm", jobs=[], pins=[]))
            planner.write_jobs(b, dict(jobs=[], pins=[]))
            with self.assertRaisesRegex(ValueError, "different weather"):
                planner.collection_jobs([a, b])

    def test_world_budget_preflight_and_aggregate(self):
        def job(name, x, n):
            return dict(id=name, probes=[], eye=[0, 0, 0],
                        pages=[[x + i, 0, 0, 3] for i in range(n)])
        with tempfile.TemporaryDirectory() as tmp:
            a, b = Path(tmp) / "a", Path(tmp) / "b"
            full = job("world", 0, 464)
            full["pages"].append([0, 0, 0, 2])  # local tiers do not consume the field
            extra = job("more", 464, 1)
            with self.assertRaisesRegex(ValueError, "465 level 3"):
                planner.write_jobs(a, dict(jobs=[full, extra], pins=[]))
            self.assertFalse(a.exists())
            for root, item in [(a, full), (b, extra)]:
                planner.write_jobs(root, dict(jobs=[item], pins=[]))
            with self.assertRaisesRegex(ValueError, "465 level 3"):
                planner.collection_jobs([a, b])

    def test_world_lattice_is_stable_across_district_rebuilds(self):
        full = planner.plan(Surface(), [], 16, 0, 7)
        self.assertEqual(full["probes"], 2048)
        self.assertGreater(full["pages"], 512)
        self.assertTrue(all(1 <= len(j["probes"]) <= 7 for j in full["jobs"]))
        def keys(data):
            return {tuple(k) for job in data["jobs"] for k in job["pages"]}
        self.assertEqual(len(keys(full)), full["pages"])
        region = planner.plan(Surface(), [], 16, 0, 7, [-512, -512, 0, 0])
        self.assertEqual(region["probes"], 1024)
        self.assertLess(keys(region), keys(full))
        self.assertIn((-36, 6, -36, 0), keys(region))
        self.assertIn((-18, 3, -18, 1), keys(region))

    def test_manual_pin_supersedes_automatic_site_and_survives_water(self):
        pin = dict(position=[-256., 84., -256.], radius=10)
        ocean = dict(position=[-1., 12., 1.], radius=50)
        data = planner.plan(Surface(), [pin, ocean], 512, 0, 8)
        self.assertEqual(data["probes"], 3)
        self.assertEqual(len(data["pins"]), 2)
        with self.assertRaises(ValueError):
            planner.plan(Surface(), [pin, dict(position=[-256.001, 84., -256.], radius=8)], 512, 0, 8)
        with self.assertRaises(ValueError):
            planner.plan(Surface(), [pin]*65, 512, 0, 8)
        with self.assertRaises(ValueError):
            planner.plan(Surface(), [dict(position=[1, 2, 3], radius=float("nan"))], 512, 0, 8)
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp) / "survey"
            planner.write_jobs(root, data)
            self.assertEqual(len(list(root.glob("*/sweep.json"))), 3)
            for path in root.glob("*/sweep.json"):
                self.assertEqual(json.loads(path.read_text())["keyCount"], 10)
            with self.assertRaises(FileExistsError):
                planner.write_jobs(root, data)

    def test_collector_matches_pins_in_renderer_precision(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            data = dict(pins=[[7350, 730.92, -658, 22]], jobs=[
                dict(id="woods", probes=[[7350, 730.9199829101562, -658, 22]])])
            (root/"districts.json").write_text(json.dumps(data))
            jobs, count = planner.collection_jobs([root])
            self.assertEqual(len(jobs), 1)
            self.assertEqual(count, 1)
            with self.assertRaisesRegex(ValueError, "Duplicate"):
                planner.collection_jobs([root, root])
            data["pins"][0][2] = -655
            (root/"districts.json").write_text(json.dumps(data))
            with self.assertRaisesRegex(ValueError, "missing"):
                planner.collection_jobs([root])

    def test_height_crosses_tiles_and_clamps_at_edges(self):
        try:
            from PIL import Image
        except ModuleNotFoundError:
            self.skipTest("Pillow unavailable")
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root/"terrain.meta").write_text(
                "originX=-2\noriginZ=-2\nworldSize=4\nhTileSize=2\nhRes=2\n"
                "baseY=-1\nrange=65535\npacking=rg16\n")
            for j in range(2):
                for i in range(2):
                    Image.new("RGB", (2, 2), (j, 1 + 8*i, 0)).save(root / f"h_{i:02}_{j:02}.png")
            field = planner.Heightfield(root)
            self.assertEqual(field.height(-2, -2), 0)
            self.assertEqual(field.height(0, 0), 132)
            self.assertEqual(field.height(2, 2), 264)

    def test_contiguous_pages_include_peaks_tile_edges_and_canopy(self):
        try:
            import numpy as np
        except ModuleNotFoundError:
            self.skipTest("NumPy unavailable")

        class Cliff:
            origin = (-112., -112.)
            size, pitch, res, samples = 224., 112., 4, 8
            base, scale = -1., 1.

            @staticmethod
            def tile(i, j):
                a = np.zeros((4, 4, 3), dtype=np.uint8)
                if i == 0 and j == 0:
                    a[3, 3, 1] = 220
                return a
        data = planner.coverage_plan(Cliff(), 0, 2, None, 18, 0, 5)
        pages = [p for job in data["jobs"] for p in job["pages"]]
        self.assertEqual(len(pages), 12)
        self.assertEqual(len(data["jobs"]), 3)
        self.assertEqual(set(pages), {(x, y, z, 2) for x in (-1, 0)
                                      for z in (-1, 0) for y in range(3)})
        self.assertEqual(planner.page_name([-1, 2, -3, 3]), "c3_-1_2_-3.ddgipage")
        with self.assertRaises(ValueError):
            planner.coverage_plan(Cliff(), 230, 2, None, 18, 0, 5)

    def test_audit_checks_faces_across_jobs_and_all_solar_keys(self):
        try:
            import numpy as np
        except ModuleNotFoundError:
            self.skipTest("NumPy unavailable")

        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            jobs = []
            for n, (x, y, z) in enumerate([(-1, 0, 0), (0, 0, 0), (0, 1, 0), (0, 0, 1)]):
                key = [x, y, z, 0]
                folder = root / str(n)
                folder.mkdir()
                jobs.append((root, dict(id=folder.name, pages=[key])))
                page = folder / planner.page_name(key)
                (folder / "ddgimanifest").write_text(page.name)
                with page.open("wb") as file:
                    file.write(planner.HEADER.pack(0x44444750, 2, x, y, z, 14*x, 14*y, 14*z, 2,
                                                   8, 8, 8, 512, 1, 1, 1, 1, 5324800, 1048576, 0, 9))
                    file.truncate(6373496)
            a = planner.audit_pages(jobs)
            self.assertEqual(len(a["emptyPages"]), 4)  # wholly underground pages are legal
            self.assertEqual((a["sharedFaces"], a["mismatchedFaces"]), (3, 0))

            page = root / "1" / "0_0_0.ddgipage"
            data = np.fromfile(page, offset=planner.HEADER.size, dtype="<f4")
            irr = data[:-512*256*2].reshape(10, 8, 8, 8, 65, 4)
            vis = data[-512*256*2:].reshape(8, 8, 8, 256, 2)

            def audit():
                with page.open("r+b") as f:
                    f.seek(planner.HEADER.size)
                    data.tofile(f)
                return planner.audit_pages(jobs)

            irr[:, 1, 2, 3, :64, 3] = 1  # interior, no shared face
            irr[-1, 2, 3, 0, 63, 2] = 1  # -x, last sun sample
            irr[4, 2, 7, 5, 0, 0] = 1  # +y
            vis[7, 2, 1, 255, 0] = 2  # +z
            report = audit()
            self.assertEqual(report["validProbesByLevel"], [1, 0, 0, 0])
            self.assertEqual(report["mismatchedFaces"], 3)
            self.assertEqual(sum(m["visibility"] for m in report["examples"]), 1)
            irr[8, 1, 2, 3, 0, 3] = 0
            with self.assertRaisesRegex(ValueError, "validity"):
                audit()
            irr[8, 1, 2, 3, 0, 3] = 1
            irr[8, 1, 2, 3, 64, 0] = .2
            with self.assertRaisesRegex(ValueError, "relocation"):
                audit()
            vis[6, 3, 2, 21, 0] = np.nan
            with self.assertRaisesRegex(ValueError, "Invalid DDGI samples"):
                audit()

    def test_collector_rejects_bad_keys_missing_data_and_repeated_pages(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            job = dict(id="woods", pages=[[-1, 3, -5, 1]])
            folder, out = root/"woods", root/"out"
            folder.mkdir()
            out.mkdir()
            manifest = folder/"ddgimanifest"
            page = folder/"c1_-1_3_-5.ddgipage"
            for bad in ["", "../bad.ddgipage", page.name+"\n"+page.name]:
                manifest.write_text(bad)
                with self.assertRaises(ValueError):
                    planner.collect_pages([(root, job)], out)
            manifest.write_text(page.name)
            with page.open("wb") as file:
                file.write(planner.HEADER.pack(0x44444750, 2, -1, 3, -5, -28, 84, -140, 4,
                                               8, 8, 8, 512, 1, 1, 1, 1, 5324800, 1048576, 0, 9))
                file.truncate(6373496)
            planner.collect_pages([(root, job)], out)
            self.assertEqual((out/"ddgimanifest").read_text().splitlines(), [page.name])
            with self.assertRaises(ValueError):
                planner.collect_pages([(root, job)]*2, out)
            with self.assertRaises(ValueError):
                planner.validate_page(page, [-2, 3, -5, 1])
            with self.assertRaises(ValueError):
                planner.job_folder(root, dict(id="../elsewhere"))
            page.write_bytes(b"bad")
            with self.assertRaises(ValueError):
                planner.validate_page(page, job["pages"][0])
