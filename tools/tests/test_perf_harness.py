"""Hardware-free checks for the perf CLI. Run: python -m unittest discover -s tools/tests."""
import importlib.util
import json
from pathlib import Path
from types import SimpleNamespace
import tempfile
import unittest

SPEC = importlib.util.spec_from_file_location("perf_harness", Path(__file__).resolve().parents[1] / "perf_harness.py")
mod = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(mod)


SETTINGS = {"source": "defaults", "digest": "defaults", "quality": "", "gi": "",
            "effective": {"scale": 1.0}}


class HarnessTests(unittest.TestCase):
    def test_scenario_host(self):
        item = {"id": "flight", "frames": 30, "environment": {},
                "source_args": ["--pak", "world.pak"]}
        mod.check_scenario_host(item, Path("Benchmark.exe"))
        with tempfile.TemporaryDirectory() as d:
            catalog = Path(d) / "catalog.json"
            for name in (None, "", "../Game", "Game.exe", "Game"):
                item["required_host"] = name
                catalog.write_text(json.dumps({"schema_version": 1, "scenarios": [item]}))
                if name != "Game":
                    with self.assertRaisesRegex(ValueError, "required_host"):
                        mod.select_scenario(catalog, "flight")
            scenario = mod.select_scenario(catalog, "flight")
            with self.assertRaisesRegex(ValueError, "requires Game"):
                mod.check_scenario_host(scenario, Path("Benchmark.exe"))
            mod.check_scenario_host(scenario, Path("bin/game.exe"))
            mod.check_scenario_host(scenario, Path("bin/Game"))

    def test_shared_content(self):
        with tempfile.TemporaryDirectory() as d:
            build = Path(d)
            root = build / "shared assets"
            (root / "paks").mkdir(parents=True)
            (build / "content/paks").mkdir(parents=True)
            (build / "content/paks/demo.pak").touch()
            args = SimpleNamespace(content_dir=None, app_arg=[], exe=build / "Benchmark")
            self.assertIsNone(mod.content_root(args, build, {}))
            (build / "tourmaline-content-dir.txt").write_text(f"{root}\n")
            self.assertEqual(mod.content_root(args, build, {}), root)
            pins = {"TOURMALINE_CONTENT_DIR": "env"}
            self.assertEqual(mod.content_root(args, build, pins), build / "env")
            args.content_dir = root
            self.assertEqual(mod.content_root(args, build, pins), root)
            self.assertEqual(args.app_arg, [f"--content-dir={root}"])
            for name in ("demo.pak", "paks/demo.pak", "content/paks/demo.pak"):
                self.assertEqual(mod.scene_input(name, build, root), root / "paks/demo.pak")
            self.assertEqual(mod.scene_input("demo.tapp", build, root), root / "paks/demo.tapp")
            self.assertEqual(mod.scene_input("./content/paks/demo.pak", build, root),
                             build / "content/paks/demo.pak")

    def test_positive_frames(self):
        self.assertEqual(mod.positive("12"), 12)
        with self.assertRaises(Exception):
            mod.positive("0")

    def test_metrics_pattern(self):
        log = "[perf] avg frame 12.3456 ms over 120 frames\n[perf] sections poll 0.100 ms game 0.200 ms draw 10.500 ms"
        self.assertEqual(mod.PERF.findall(log), [("12.3456", "120")])
        self.assertEqual(mod.SECTIONS.findall(log), [("0.100", "0.200", "10.500")])

    def test_retired_gpu_and_loop_distributions(self):
        # The overlay sees an unrelated value and two frames have yet to retire.
        log = ("[perf] cpu 1 ms wait 5 ms gpu 20 ms present Uncapped Immediate\r\n"
               "[perf] loop ms p50 7 p95 10 p99 20 max 27.01 over60 2/100\r\n"
               "[perf] gpu retired 98/100 ms mean 5.2 p50 5 p95 8.5 p99 13 max 15\r\n")
        m = mod.frame_metrics(log, 100)
        self.assertEqual(m["gpu_retired_frames"], 98)
        self.assertEqual(m["over60_frames"], 2)
        self.assertEqual(m["gpu_ms"]["mean"], 5.2)
        self.assertEqual(m["gpu_ms"]["p95"], 8.5)
        self.assertEqual(m["loop_ms"], {"p50": 7, "p95": 10, "p99": 20, "max": 27.01})
        self.assertEqual(mod.frame_metrics("[perf] gpu retired 0/1", 1),
                         {"gpu_retired_frames": 0})
        self.assertEqual(mod.frame_metrics("[perf] cpu 2 ms wait 3 ms gpu 4 ms", 2), {})
        for bad in (log * 2, log.replace("98/100", "98/99"), log.replace("2/100", "101/100"),
                    log.replace("p99 20", "p99 3"), log.replace("98/100", "0/100"),
                    "[perf] gpu retired 88/100", "[perf] gpu retired 0/99"):
            with self.subTest(bad=bad), self.assertRaises(ValueError):
                mod.frame_metrics(bad, 100)

    def test_median_of_run_percentiles(self):
        a = {"avg_frame_ms": 8, "loop_ms": {"p95": 12}, "gpu_ms": {"p95": 4}}
        b = {"avg_frame_ms": 6, "loop_ms": {"p95": 8}, "gpu_ms": {"p95": 2}}
        s = mod.summarize([a, b])
        self.assertEqual(s["median_ms"], 7)
        self.assertEqual(s["median_loop_ms"]["p95"], 10)
        self.assertEqual(s["median_gpu_ms"]["p95"], 3)
        b.pop("gpu_ms")
        self.assertNotIn("median_gpu_ms", mod.summarize([a, b]))

    def test_compare(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            base = {"mode": "bench", "frames": 120, "app_args": [], "environment": {},
                    "settings": {"single": SETTINGS}, "summary": {"median_ms": 10.0}}
            candidate = dict(base, summary={"median_ms": 11.0})
            a, b = root / "base.json", root / "new.json"
            a.write_text(json.dumps(base))
            b.write_text(json.dumps(candidate))
            self.assertEqual(mod.main(["compare", "--baseline", str(a), "--candidate", str(b)]), 2)
            self.assertEqual(mod.main(["compare", "--baseline", str(a), "--candidate", str(b),
                                       "--max-regression", "11"]), 0)

    def test_scene_arguments(self):
        from types import SimpleNamespace
        opts = SimpleNamespace(exe=Path("/tmp/App"), project=None, pak=Path("/tmp/scene.pak"),
                               frames=64, app_arg=["--no-vfs"])
        # Path.resolve() is platform-dependent (POSIX keeps /tmp, Windows
        # anchors it to the current drive); compare against the SAME
        # resolution the harness performs instead of a literal string.
        self.assertEqual(mod.command(opts)[-8:], ["--pak", str(opts.pak.resolve()), "--disable_control",
                                                    "--bench", "64", "--present", "immediate", "--no-vfs"])

    def test_snapshot_command(self):
        from types import SimpleNamespace
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            opts = SimpleNamespace(
                exe=root / "App", pak=root / "world.pak", project=None,
                mode="snapshot", output=root / "exports", frames=123,
                keyframe_interval=60, code_id="commit-123", app_arg=["--no-vfs"],
                source_args=[])
            argv = mod.command(opts)
            self.assertIn("--snapshot-count=123", argv)
            self.assertIn("--snapshot-keyframe=60", argv)
            self.assertIn("--snapshot-code-id=commit-123", argv)
            # Path-form tolerance (CI runners use SHORT-name temp roots -
            # RUNNER~1 - while resolve() canonicalizes to runneradmin):
            # compare both sides through resolve().
            seq = next(a for a in argv
                if a.startswith("--snapshot-sequence="))
            self.assertEqual(
                Path(seq.split("=", 1)[1]).resolve(),
                (root / "exports" / "sequence").resolve())
            self.assertNotIn("--disable_control", argv)
            self.assertNotIn("--bench", argv)

    def test_parse_resolutions(self):
        import math
        presets = mod.parse_resolutions("720p,1080p,1440p,4k")
        self.assertEqual([p["label"] for p in presets], ["720p", "1080p", "1440p", "4k"])
        self.assertEqual((presets[0]["width"], presets[0]["height"]), (1280, 720))
        self.assertAlmostEqual(presets[0]["render_scale"], 720 / 1080)
        self.assertEqual(presets[1]["render_scale"], 1.0)
        self.assertAlmostEqual(presets[2]["render_scale"], 1440 / 1080)
        self.assertEqual(presets[3]["render_scale"], 2.0)
        # Explicit WxH (16:9) and de-duplication with stable order.
        self.assertEqual(mod.parse_resolutions("1600x900,720p,720p")[0]["width"], 1600)
        self.assertEqual(len(mod.parse_resolutions("1080p,1080p")), 1)
        # 4k and 2160p are the same extent under different names.
        self.assertEqual(mod.parse_resolutions("2160p")[0]["width"], 3840)
        # Non-16:9 cannot be expressed by the single-scale pin.
        with self.assertRaises(ValueError):
            mod.parse_resolutions("1920x1200")
        # Inside the engine's 0.25..2.0 clamp: fine (16:9 WxH).
        self.assertEqual(mod.parse_resolutions("800x450")[0]["height"], 450)
        # Outside the engine's 0.25..2.0 clamp: refused.
        with self.assertRaises(ValueError):
            mod.parse_resolutions("400x225")    # scale 0.208 < 0.25
        with self.assertRaises(ValueError):
            mod.parse_resolutions("5120x2880")  # scale 2.667 > 2.0
        with self.assertRaises(ValueError):
            mod.parse_resolutions("bad")
        with self.assertRaises(ValueError):
            mod.parse_resolutions("")

    def test_priming_command(self):
        argv = ["App.exe", "--pak", "s.pak", "--disable_control", "--bench", "120",
                "--present", "immediate"]
        primed = mod.priming_command(argv)
        self.assertEqual(primed[primed.index("--bench") + 1], str(mod.PRIMING_BENCH_FRAMES))
        self.assertEqual(primed[0], "App.exe")
        # The measured command is untouched.
        self.assertEqual(argv[argv.index("--bench") + 1], "120")
        with self.assertRaises(ValueError):
            mod.priming_command(["App.exe", "--pak", "s.pak"])

    def test_priming_targets(self):
        plan = [
            {"env": {"A": "1", "RENDER_SCALE": "0.667"}, "resolution": "720p"},
            {"env": {"A": "1", "RENDER_SCALE": "0.667"}, "resolution": "720p"},
            {"env": {"A": "1", "RENDER_SCALE": "1"}, "resolution": "1080p"},
            {"env": {"A": "1"}, "resolution": None},
        ]
        targets = mod.priming_targets(plan)
        # One priming run per DISTINCT environment (order preserved).
        self.assertEqual([t["resolution"] for t in targets], ["720p", "1080p", None])

    def test_compare_multires(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            def result(medians):
                return {"mode": "bench", "frames": 120, "app_args": [], "environment": {},
                        "scenario": "sponza-atrium", "source_args": ["--project", "x"],
                        "settings": {label: SETTINGS for label in ("720p", "1080p", "1440p", "4k")},
                        "resolutions": [
                            {"label": lab, "summary": {"median_ms": ms}}
                            for lab, ms in zip(("720p", "1080p", "1440p", "4k"), medians)]}
            a, b = root / "a.json", root / "b.json"
            # 10% slower at 4k only: ANY resolution over threshold fails.
            a.write_text(json.dumps(result([1.0, 1.5, 2.2, 4.0])))
            b.write_text(json.dumps(result([1.0, 1.5, 2.2, 4.45])))
            self.assertEqual(mod.main(["compare", "--baseline", str(a), "--candidate", str(b)]), 2)
            # All within 5%: passes.
            b.write_text(json.dumps(result([1.01, 1.5, 2.25, 4.1])))
            self.assertEqual(mod.main(["compare", "--baseline", str(a), "--candidate", str(b)]), 0)
            # Different resolution lists refuse to compare.
            a.write_text(json.dumps(result([1.0, 1.5, 2.2, 4.0])))
            b.write_text(json.dumps(result([1.0, 1.5, 2.2])))
            with self.assertRaises(SystemExit):
                mod.main(["compare", "--baseline", str(a), "--candidate", str(b)])

            candidate = result([1.0, 1.5, 2.2, 4.0])
            candidate["resolutions"][0]["environment"] = {"TOURMALINE_AA": "off"}
            b.write_text(json.dumps(candidate))
            with self.assertRaises(SystemExit):
                mod.main(["compare", "--baseline", str(a), "--candidate", str(b)])
            candidate["summary"] = candidate.pop("resolutions")[0]["summary"]
            b.write_text(json.dumps(candidate))
            with self.assertRaises(SystemExit):
                mod.main(["compare", "--baseline", str(a), "--candidate", str(b)])

    def test_benchmark_requires_complete_process_including_priming(self):
        import subprocess
        from unittest.mock import patch

        # A driver worker can fault after the main loop prints valid timings (#574).
        for stage, exit_code, frames, shutdown in [
                ("measured", 0xC0000005, 120, True),
                ("measured", 0xC0000005, 120, False),
                ("measured", 0, 120, False),
                ("measured", 0, 119, True),
                ("priming", 0, mod.PRIMING_BENCH_FRAMES, False),
                ("priming", 0, None, True)]:
            with self.subTest(stage=stage, code=exit_code, frames=frames, shutdown=shutdown), \
                 tempfile.TemporaryDirectory() as tmp, \
                 patch.object(mod, "sample_environment", return_value={"status": "clean"}):
                root = Path(tmp)
                exe, pak, out = root / "Benchmark.exe", root / "test.pak", root / "out"
                exe.touch()
                pak.touch()

                # The reported failure followed priming and two good launches.
                fail_at = 1 if stage == "priming" else 4

                def run(cmd, **kwargs):
                    target = int(cmd[cmd.index("--bench") + 1])
                    fail = child.call_count == fail_at
                    count = frames if fail else target
                    log = "[PipelineStats] startup: graphics=0\n"
                    log += "[Settings] resolved " + json.dumps(SETTINGS) + "\n"
                    if count is not None:
                        log += f"[perf] avg frame 5 ms over {count} frames\n"
                    if not fail or shutdown:
                        log += "[PipelineStats] shutdown: graphics=30\n"
                    return subprocess.CompletedProcess(cmd, exit_code if fail else 0, stdout=log)

                with patch.object(mod.subprocess, "run", side_effect=run) as child:
                    self.assertEqual(mod.main(["bench", "--exe", str(exe), "--pak", str(pak),
                                               "--frames", "120", "--repeat", "5", "--output", str(out)]), 1)
                    self.assertEqual(child.call_count, fail_at)
                result = json.loads((out / "result.json").read_text())
                self.assertFalse(result["ok"])
                self.assertNotIn("summary", result)
                failed = result["priming" if stage == "priming" else "runs"][-1]
                self.assertEqual(failed["exit_code"], exit_code)
                self.assertIn("error", failed)
                if exit_code:
                    self.assertIn("0xC0000005", failed["error"])
                self.assertNotIn("avg_frame_ms", failed)
                self.assertTrue((out / failed["log"]).is_file())

    def test_direct_runs_use_only_recorded_pins(self):
        import subprocess
        from unittest.mock import patch
        with tempfile.TemporaryDirectory() as tmp, \
             patch.dict("os.environ", {"TOURMALINE_TERRAIN_WATER": "29"}), \
             patch.object(mod, "sample_environment", return_value={"status": "clean"}):
            root = Path(tmp)
            exe = root / "Benchmark.exe"
            exe.touch()
            for source, file, pins in [("--pak", "a.pak", []),
                                       ("--project", "b.tapp", ["--env", "TOURMALINE_TERRAIN_WATER=off"])]:
                (root / file).touch()
                out = root / (file + "-run")
                def run(cmd, **kwargs):
                    effective = {k: v for k, v in kwargs["env"].items() if k.startswith("TOURMALINE_")}
                    self.assertEqual(effective, {"TOURMALINE_TERRAIN_WATER": "off"} if pins else {})
                    frames = cmd[cmd.index("--bench") + 1]
                    log = "[Settings] resolved " + json.dumps(SETTINGS) + "\n"
                    return subprocess.CompletedProcess(cmd, 0, stdout=log + f"[perf] avg frame 5 ms over {frames} frames\n")
                with patch.object(mod.subprocess, "run", side_effect=run) as child:
                    self.assertEqual(mod.main(["bench", "--exe", str(exe), source, str(root / file),
                                               "--repeat", "1", "--output", str(out), *pins]), 0)
                    self.assertTrue(child.called)
                    result = json.loads((out / "result.json").read_text())
                    self.assertEqual(result["environment"], {"TOURMALINE_TERRAIN_WATER": "off"} if pins else {})

    def test_settings_drift(self):
        import subprocess
        from unittest.mock import patch
        with tempfile.TemporaryDirectory() as tmp, \
             patch.object(mod, "sample_environment", return_value={"status": "clean"}):
            root = Path(tmp)
            exe, pak = root / "Benchmark.exe", root / "a.pak"
            exe.touch()
            pak.touch()
            ini = root / "settings.ini"
            def run(cmd, **kwargs):
                preset = (Path(kwargs["cwd"]) / "settings.ini").read_text()
                row = dict(SETTINGS, source="loose:" + str(ini), quality=preset, digest="hash-" + preset)
                frames = cmd[cmd.index("--bench") + 1]
                log = "[Settings] resolved " + json.dumps(row) + "\n"
                return subprocess.CompletedProcess(cmd, 0, stdout=log + f"[perf] avg frame 5 ms over {frames} frames\n")
            results = []
            with patch.object(mod.subprocess, "run", side_effect=run):
                for preset in ("Performance", "High"):
                    ini.write_text(preset)
                    out = root / preset
                    self.assertEqual(mod.main(["bench", "--exe", str(exe), "--pak", str(pak),
                                               "--repeat", "1", "--output", str(out)]), 0)
                    results.append(out / "result.json")
            compare = ["compare", "--baseline", str(results[0]), "--candidate", str(results[1])]
            with self.assertRaises(SystemExit):
                mod.main(compare)
            for key, changed in (("digest", "changed"), ("effective", {"scale": .5}),
                                 ("source", "pak:game/settings.ini")):
                candidate = json.loads(results[0].read_text())
                candidate["settings"]["single"][key] = changed
                results[1].write_text(json.dumps(candidate))
                with self.assertRaises(SystemExit):
                    mod.main(compare)
            with self.assertRaises(ValueError):
                mod.resolved_settings("[perf] avg frame 5 ms over 120 frames")

    def test_cull_baseline_compare(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            baseline = root / "baselines" / "sponza-atrium.json"
            dump = {"schema_version": 1, "frame": 12, "view": 0, "draw_count": 3,
                    "visible_draws": [0, 2], "culled_draws": [1],
                    "stats": {"draws": 3, "commands": 9, "triangles_processed": 100,
                              "clusters_processed": 12, "clusters_culled": 3}}
            # No baseline yet: missing (record first), then --update records.
            self.assertEqual(mod.cull_baseline_compare(dump, baseline, False),
                             ("missing", None))
            self.assertEqual(mod.cull_baseline_compare(dump, baseline, True),
                             ("updated", None))
            self.assertEqual(mod.cull_baseline_compare(dump, baseline, False),
                             ("match", None))
            # A changed verdict list reports exactly the differing keys.
            changed = dict(dump, visible_draws=[0, 1, 2], culled_draws=[])
            status, differs = mod.cull_baseline_compare(changed, baseline, False)
            self.assertEqual(status, "mismatch")
            self.assertEqual(differs, ["culled_draws", "visible_draws"])
            # The dump-wrote regex finds the engine's export line.
            log = "[perf] avg frame 9.8 ms over 120 frames\n[CullDump] wrote exports/cull_dump_12.json (66 draws, 61 visible)\n"
            self.assertEqual(mod.CULL_DUMP_WROTE.search(log).group(1),
                             "exports/cull_dump_12.json")
            self.assertIsNone(mod.CULL_DUMP_WROTE.search("no dump here"))

    def test_gpu_process_classification(self):
        from unittest.mock import patch
        with patch.dict("sys.modules", {}):
            import benchmark_environment as guard
        sample = """# gpu        pid  type    sm   mem   enc   dec   command
    0       123    G     18     2     -     -   chrome
    0       456    C     16     1     -     -   blender
    0       789    G      1     0     -     -   desktop
"""
        processes, uncertain = guard.parse_nvidia_pmon(sample)
        self.assertFalse(uncertain)
        self.assertEqual({p["pid"] for p in processes}, {123, 456})
        self.assertEqual(guard.parse_nvidia_pmon(sample, own_pid=123)[0][0]["pid"], 456)
        self.assertEqual(guard.parse_nvidia_pmon(sample.splitlines()[0])[0], [])
        self.assertFalse(guard.parse_nvidia_pmon(sample.splitlines()[0])[1])
        self.assertTrue(guard.parse_nvidia_pmon("driver unavailable")[1])
        rows = [{"path": r"\\host\\gpu engine(pid_42_luid_0x0_0x0_phys_0_eng_0_engtype_3D)",
                 "value": 18.0},
                {"path": r"\\host\\gpu engine(pid_43_luid_0x0_0x0_phys_0_eng_0_engtype_Copy)",
                 "value": 90.0}]
        self.assertEqual([p["pid"] for p in guard.parse_windows_gpu(json.dumps(rows))], [42])

    def test_windows_telemetry_prefers_child_host_modules(self):
        from unittest.mock import patch
        import benchmark_environment as guard
        telemetry = {"cpu": 3.0, "total": 100, "available": 80,
                     "gpu": [{"path": "pid_12_engtype_3D)", "value": 0.25}]}
        with patch.object(guard.os, "name", "nt"), \
             patch.object(guard.shutil, "which", return_value="powershell.exe"), \
             patch.object(guard, "_run", return_value=json.dumps(telemetry)) as run:
            self.assertEqual(guard.sample_environment()["status"], "clean")
            script = run.call_args.args[0][-1]
            self.assertLess(script.index(r"$env:PSModulePath=$PSHOME+'\Modules;'"),
                            script.index("Get-Counter"))
            run.side_effect = RuntimeError("no counters")
            self.assertEqual(guard.sample_environment()["status"], "unknown")

    def test_compare_rejects_invalid_results(self):
        with tempfile.TemporaryDirectory() as directory:
            root = Path(directory)
            a, b = root / "a.json", root / "b.json"
            good = {"mode": "bench", "ok": True, "frames": 120, "app_args": [],
                    "environment": {}, "summary": {"median_ms": 10}}
            a.write_text(json.dumps(dict(good, ok=False)))
            b.write_text(json.dumps(good))
            with self.assertRaises(SystemExit):
                mod.main(["compare", "--baseline", str(a), "--candidate", str(b)])
            a.write_text(json.dumps(dict(good, environment_checks=[{"status": "busy"}])))
            with self.assertRaises(SystemExit):
                mod.main(["compare", "--baseline", str(a), "--candidate", str(b)])


if __name__ == "__main__":
    unittest.main()
