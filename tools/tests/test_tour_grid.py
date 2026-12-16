"""Grid authoring and offline exterior bake regressions. No GPU required."""
import contextlib
import base64
import importlib.util
import io
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("tour_grid", TOOLS / "tour_grid.py")
grid = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(grid)
BAKER = os.environ.get("HLOD_BAKE_EXE")


class GridTests(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.output = self.root / "Grid.tour"
        self.model = self.root / "models" / "Far.gltf"
        self.model.parent.mkdir()
        self.model.write_text(json.dumps({
            "asset": {"generator": "Tourmaline HlodBake"},
            "meshes": [{"primitives": []}], "buffers": [{"uri": "Far.bin"}],
            "nodes": [{"mesh": 0}], "scenes": [{"nodes": [0]}], "scene": 0,
        }), encoding="utf-8")
        self.batch = self.model.with_name("Far_Grid.gltf")
        self.args = ["--source", "models/Full.geometry", "--output", str(self.output),
                     "--columns", "4", "--rows", "4", "--spacing-x", "120",
                     "--spacing-z", "120", "--origin-y", "3"]
        self.proxy = ["--project-root", str(self.root), "--proxy-source",
                      "models/Far.gltf", "--detail-radius", "100"]

    def invoke(self, *args):
        with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
            return grid.main([*self.args, *args])

    def test_batch_preserves_every_placement(self):
        self.assertEqual(self.invoke(*self.proxy), 0)
        scene = self.output.read_text(encoding="utf-8")
        self.assertEqual(scene.count("reference -root"), 1)
        self.assertEqual(scene.count("models/Full.geometry"), 5)
        self.assertEqual(scene.count("models/Far_Grid.geometry"), 1)
        self.assertIn('source -n 0 -p "models/Far_Grid.geometry" -name "CellExterior" -resident;', scene)
        model = json.loads(self.batch.read_text(encoding="utf-8"))
        self.assertEqual(len(model["meshes"]), 1)
        self.assertEqual(model["buffers"], [{"uri": "Far.bin"}])
        self.assertEqual(model["scenes"][0]["nodes"], list(range(12)))
        self.assertEqual(len(model["nodes"]), 12)
        far = {node["name"]: node for node in model["nodes"]}
        for row in range(4):
            for col in range(4):
                name = f"Cell_{row:04d}_{col:04d}"
                x, z = 120 * col - 180, 120 * row - 180
                if abs(x) == abs(z) == 60:
                    self.assertIn(f'-name "{name}" -t {x} 3 {z};', scene)
                    self.assertNotIn(name, far)
                else:
                    self.assertEqual(far[name]["mesh"], 0)
                    self.assertEqual(far[name]["translation"], [x, 3, z])
                    self.assertNotIn(name, scene)
        original = self.batch.read_bytes()
        self.assertEqual(self.invoke(*self.proxy), 0)
        self.assertEqual(self.batch.read_bytes(), original)

    def test_dry_run_and_legacy_grid(self):
        self.assertEqual(self.invoke(*self.proxy, "--dry-run"), 0)
        self.assertFalse(self.batch.exists() or self.output.exists())
        self.assertEqual(self.invoke("--instance"), 0)
        self.assertEqual(self.output.read_text().count("reference -instance"), 16)
        self.assertFalse(self.batch.exists())

    def test_packed_bistro_repeats_and_includes_root_once(self):
        self.args = self.args[:4] + ["--layout", "bistro", "--columns", "32", "--rows", "32"]
        self.assertEqual(self.invoke(*self.proxy), 0)
        scene = self.output.read_text()
        self.assertEqual(scene.count("reference -root"), 1)
        self.assertEqual(scene.count("models/Full.geometry"), 5)
        self.assertNotIn("Cell_0016_0016", scene)
        model = json.loads(self.batch.read_text())
        self.assertEqual(len(model["nodes"]), 1019)
        placements = {"Cell_0016_0016": (0, 0, 0)}
        for name, transform in re.findall(r'-name "(Cell_\d+_\d+)" -t ([^;]+);', scene):
            values = list(map(int, transform.split()))
            yaw = values[4] if len(values) == 6 else 0
            placements[name] = values[0], values[2], yaw // 90
        for node in model["nodes"]:
            x, _, z = node["translation"]
            _, sine, _, cosine = node.get("rotation", [0, 0, 0, 1])
            self.assertAlmostEqual(sine * sine + cosine * cosine, 1)
            turns = round(math.atan2(sine, cosine) * 4 / math.pi)
            placements[node["name"]] = x, z, turns
        self.assertEqual(len({(x, z) for x, z, _ in placements.values()}), 1024)
        self.assertEqual(placements["Cell_0015_0015"], (-94, -60, 2))
        self.assertEqual(placements["Cell_0016_0017"], (77, -38, 3))
        self.assertEqual(placements["Cell_0017_0016"], (38, 77, 1))
        for turn in range(4):
            self.assertEqual(sum(r == turn for _, _, r in placements.values()), 256)
        for row in range(32):
            for col in range(32):
                x, z, turns = placements[f"Cell_{row:04d}_{col:04d}"]
                if col >= 2:
                    self.assertEqual((x - 154, z + 55, turns),
                                     placements[f"Cell_{row:04d}_{col-2:04d}"])
                if row >= 2:
                    self.assertEqual((x - 55, z - 154, turns),
                                     placements[f"Cell_{row-2:04d}_{col:04d}"])

    def test_world_span_clips_rotated_tiles_and_groups(self):
        size = grid.bistro_window(15000)
        args = grid.parser().parse_args(self.args[:4] + [
            "--layout", "bistro", "--span-km", "30", "--far-radius", "2200",
            "--columns", str(size), "--rows", str(size)])
        cells = {(r - size // 2, c - size // 2): (x, z, k)
                 for r, c, x, z, k in grid.cells(args)}
        self.assertEqual(len(cells), 134647)
        self.assertEqual(len({(x, z) for x, z, k in cells.values()}), len(cells))
        self.assertEqual(cells[0, 0], (0, 0, 0))
        for axis in (0, 1):
            low = min(p[axis] for p in cells.values())
            high = max(p[axis] for p in cells.values())
            self.assertTrue(-15000 <= low < -14990 and 14990 < high < 15000)
        groups = grid.far_groups(args)
        self.assertEqual(len(groups), 8071)
        for j, i in groups:
            for v in range(grid.GROUP):
                for u in range(grid.GROUP):
                    x, z, _ = cells[j * grid.GROUP + v, i * grid.GROUP + u]
                    self.assertGreater(math.hypot(x, z), args.far_radius)

    def test_span_and_far_options(self):
        self.assertEqual(self.invoke("--span-km", "30"), 2)
        self.args = self.args[:4] + ["--layout", "bistro"]
        for value in ("nan", "0", "inf", "-1", "1e308"):
            self.assertEqual(self.invoke("--span-km", value), 2)
        self.assertEqual(self.invoke("--span-km", "1", "--rows", "4"), 2)
        self.assertEqual(self.invoke("--span-km", "1", *self.proxy, "--far-radius", "200"), 2)
        self.assertEqual(self.invoke("--span-km", "1", *self.proxy, "--far-radius", "50",
                                     "--far-source", "other.gltf"), 2)
        self.assertEqual(self.invoke("--span-km", "1", *self.proxy, "--dry-run"), 0)
        self.assertFalse(self.output.exists() or self.batch.exists())
        self.assertEqual(self.invoke("--span-km", "1", *self.proxy, "--detail-pool", "5"), 2)
        for value in ("0", "65", "-1"):
            self.assertEqual(self.invoke("--span-km", "1", *self.proxy[:-2],
                                         "--detail-pool", value), 2)

    def test_bistro_rejects_partial_or_shifted_tiles(self):
        self.args = self.args[:4] + ["--layout", "bistro", "--columns", "2", "--rows", "2"]
        for flag, value in [("--rows", "3"), ("--columns", "1"), ("--spacing-x", "60"),
                            ("--origin-y", "1"), ("--source", "nested.tour")]:
            self.assertEqual(self.invoke(flag, value), 2)
        self.assertFalse(self.output.exists())
        self.assertEqual(self.invoke(), 0)
        self.assertEqual(self.output.read_text().count("models/Full.geometry"), 4)

    def test_radius_boundary_stays_detailed(self):
        self.assertEqual(self.invoke(*self.proxy, "--columns", "3", "--rows", "1",
                                     "--detail-radius", "120"), 0)
        self.assertEqual(self.output.read_text().count("models/Full.geometry"), 4)
        self.assertFalse(self.batch.exists())

    def test_invalid_inputs_leave_outputs_alone(self):
        self.output.write_bytes(b"old")
        for extra in (["--detail-radius", "-1"], ["--origin-y", "nan"],
                      ["--detail-radius", "inf"], ["--instance"],
                      ["--proxy-source", "../bad.gltf"], ["--proxy-source", "missing.gltf"]):
            with self.subTest(extra=extra):
                self.assertEqual(self.invoke(*self.proxy, *extra), 2)
        self.assertEqual(self.invoke("--detail-radius", "2"), 2)
        self.assertFalse(self.batch.exists())
        self.batch.write_bytes(b"{}")
        self.assertEqual(self.invoke(*self.proxy), 2)
        self.assertEqual(self.batch.read_bytes(), b"{}")
        self.assertEqual(self.output.read_bytes(), b"old")


@unittest.skipUnless(BAKER, "set HLOD_BAKE_EXE to the native HlodBake executable")
class BakeTests(unittest.TestCase):
    def test_closed_cube_rejects_enclosed_triangle(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            # Opaque box with a large, entirely hidden triangle inside.
            pos = [(x, y, z) for z in (-1, 1) for y in (-1, 1) for x in (-1, 1)]
            pos.extend([(-.6, -.6, 0), (.6, -.6, 0), (0, .6, 0)])
            indices = [0, 2, 1, 1, 2, 3, 4, 5, 6, 5, 7, 6,
                       0, 4, 2, 2, 4, 6, 1, 3, 5, 3, 7, 5,
                       0, 1, 4, 1, 5, 4, 2, 6, 3, 3, 6, 7, 8, 9, 10]
            v = b"".join(struct.pack("<3f", *p) for p in pos)
            i = struct.pack("<39I", *indices)
            (root / "Box.bin").write_bytes(v + i)
            source = root / "Box.gltf"
            source.write_text(json.dumps({
                "asset": {"version": "2.0"},
                "buffers": [{"uri": "Box.bin", "byteLength": len(v + i)}],
                "bufferViews": [{"buffer": 0, "byteLength": len(v)},
                                {"buffer": 0, "byteOffset": len(v), "byteLength": len(i)}],
                "accessors": [{"bufferView": 0, "componentType": 5126, "type": "VEC3",
                               "count": len(pos), "min": [-1] * 3, "max": [1] * 3},
                              {"bufferView": 1, "componentType": 5125,
                               "type": "SCALAR", "count": len(indices)}],
                "meshes": [{"primitives": [{"attributes": {"POSITION": 0}, "indices": 1}]}],
                "nodes": [{"mesh": 0, "translation": [10, 0, 0]}],
                "scenes": [{"nodes": [0]}], "scene": 0,
            }), encoding="utf-8")
            output = root / "Proxy.gltf"
            cmd = [BAKER, str(source), str(output), "100", "32"]
            result = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            self.assertIn("opaque=13 visible=12 proxy=12", result.stdout)
            model = json.loads(output.read_text())
            self.assertEqual(model["accessors"][0]["min"], [9, -1, -1])
            self.assertEqual(model["accessors"][0]["max"], [11, 1, 1])
            self.assertEqual(model["accessors"][3]["count"], 36)
            self.assertEqual((root / "Proxy.bin").stat().st_size, model["buffers"][0]["byteLength"])
            header = (root / "Proxy.png").read_bytes()[:24]
            self.assertEqual(struct.unpack(">II", header[16:]), (96, 64))
            again = subprocess.run(cmd, capture_output=True, timeout=30)
            self.assertNotEqual(again.returncode, 0)
            self.assertEqual(json.loads(output.read_text()), model)
            # Live detail keeps the origin in the primary batch and adds
            # reusable full sources, without duplicating any proxy pivot.
            (root / "Near.gltf").write_text(output.read_text())
            dest = root / "Live.tour"
            args = ["--project-root", str(root), "--layout", "bistro", "--span-km", "3",
                    "--source", "Full.geometry", "--proxy-source", "Near.gltf",
                    "--far-source", "Proxy.gltf", "--far-radius", "400",
                    "--detail-pool", "5", "--output", str(dest)]
            with contextlib.redirect_stdout(io.StringIO()):
                self.assertEqual(grid.main([*args, "--dry-run"]), 0)
                self.assertFalse(dest.exists())
                self.assertEqual(grid.main(args), 0)
            scene = dest.read_text()
            self.assertIn('reference -root -n 0 -source "Near_Live.geometry"', scene)
            self.assertEqual(scene.count("Near_Live.geometry"), 1)
            self.assertEqual(scene.count("Full.geometry"), 5)
            self.assertEqual(scene.count("-resident"), 6)
            self.assertEqual(scene.count("Proxy_Live.geometry"), 1)
            singles = json.loads((root / "Near_Live.gltf").read_text())["nodes"]
            far = json.loads((root / "Proxy_Live.gltf").read_text())["nodes"]
            points = [(n["translation"][0], n["translation"][2]) for n in singles]
            self.assertEqual(points.count((0, 0)), 1)
            for n in far:
                x, _, z = n["translation"]
                for j in range(4):
                    for i in range(4):
                        dx, dz, _ = grid.bistro_placement(j, i)
                        points.append((x + dx, z + dz))
            parsed = grid.parser().parse_args(args)
            parsed.columns = parsed.rows = grid.bistro_window(1500)
            self.assertCountEqual(points, [(x, z) for _, _, x, z, _ in grid.cells(parsed)])
            invalid = json.loads(output.read_text())
            invalid["accessors"][1]["bufferView"] = 1
            with self.assertRaisesRegex(ValueError, "layout"):
                grid.bake_group(invalid, output)
            grid.bake_group(model, output)
            data = base64.b64decode(model["buffers"][0]["uri"].split(",")[1])
            self.assertEqual(len(data), model["buffers"][0]["byteLength"])
            self.assertEqual(model["accessors"][3]["count"], 16 * 36)
            # The second copy has a 270 degree yaw. Its source positions
            # and normals are rotated together. Only positions translate.
            count = model["accessors"][0]["count"] // 16
            x, y, z, nx, ny, nz, u, v = struct.unpack_from("<8f", data)
            self.assertEqual(struct.unpack_from("<8f", data, count * 32),
                             (77 - z, y, -38 + x, -nz, ny, nx, u, v))
            off = model["bufferViews"][1]["byteOffset"]
            positions = [v[:3] for v in struct.iter_unpack("<8f", data[:off])]
            for bound, fn in (("min", min), ("max", max)):
                self.assertEqual(model["accessors"][0][bound], list(map(fn, zip(*positions))))
            self.assertEqual(struct.unpack_from("<I", data, off + 36 * 4)[0],
                             count + struct.unpack_from("<I", data, off)[0])


if __name__ == "__main__":
    unittest.main()
