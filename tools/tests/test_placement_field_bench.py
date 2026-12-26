"""Hardware-free checks for placement benchmark aggregation."""
from pathlib import Path
import sys
import tempfile
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import placement_field_bench as bench


class PlacementBenchTests(unittest.TestCase):
    def setUp(self):
        self.log = "\n".join([
            "FIELD_WORK 65536 9876 8",
            "FIELD_GPU 0 999 999 999 999 999",
            *(f"FIELD_GPU {i} 10 8 7 6 5" for i in range(1, 201)),
            *(f"FIELD_CPU {i} 50 40" for i in range(10)),
            "PASS gpu.field-benchmark",
        ])

    def test_paired_runs(self):
        report = bench.summarize([bench.parse_samples(self.log)] * 5)
        combined = report["scatter"]["combined"]
        self.assertEqual(report["dispatches_per_batch"], 8)
        self.assertEqual(combined["samples"], 1000)
        self.assertEqual(combined["first_batch_ms_per_dispatch"], [999] * 5)
        self.assertEqual(combined["p99_ms"], 5)
        self.assertEqual(combined["gain_vs_head"]["bootstrap95"], [50, 50])
        self.assertEqual(report["cpu_replay"]["scheduled"]["median_ms"], 40)

    def test_real_canopy(self):
        log = "\n".join([
            "CANOPY_WORK 64 36864 251213 32 251202 251213 255 8",
            "CANOPY_GPU 0 999 999",
            *(f"CANOPY_GPU {i} 0.004 0.001" for i in range(1, 201)),
            "PASS gpu.canopy-benchmark",
        ])
        run = bench.parse_samples(log, canopy=True)
        result = bench.summarize([run] * 5, canopy=True)
        self.assertEqual(result["candidates"], 2359296)
        self.assertEqual(result["accepted"], 251213)
        self.assertNotIn("cpu_replay", result)
        arm = result["scatter"]["canopy"]
        self.assertEqual(arm["samples"], 1000)
        self.assertAlmostEqual(arm["ns_per_candidate"], 1000 / 36864)
        self.assertEqual(arm["gain_vs_head"]["bootstrap95"], [75, 75])
        for old, new in (("PASS", "FAIL"), ("GPU 51", "GPU 53"), ("0.004", "inf"),
                         ("255", "127"), (" 32 ", " 0 "), ("251202", "251214"),
                         (" 64 ", " 63 "), (" 8\n", " 0\n"), ("0.001", "0")):
            with self.subTest(old=old), self.assertRaises(ValueError):
                bench.parse_samples(log.replace(old, new), canopy=True)
        changed = bench.parse_samples(log.replace("251202", "251203"), canopy=True)
        with self.assertRaises(ValueError):
            bench.summarize([run, changed], canopy=True)

    def test_preserve_previous_run(self):
        with tempfile.TemporaryDirectory() as output:
            result = Path(output) / "result.json"
            result.write_bytes(b"old")
            args = ["bench", "--exe", "test", "--head-build", "other", "--output", output]
            with patch.object(sys, "argv", args), patch.object(sys, "stderr"):
                with self.assertRaises(SystemExit) as exc:
                    bench.main()
            self.assertEqual(exc.exception.code, 2)
            self.assertEqual(result.read_bytes(), b"old")

    def test_partial_or_mismatched_results(self):
        for old, new in (("PASS", "FAIL"), ("GPU 51", "GPU 53"),
                         ("10 8", "nan 8"), ("CPU 1", "CPU 2"), ("9876", "99999"),
                         ("9876 8", "9876 0")):
            with self.subTest(old=old), self.assertRaises(ValueError):
                bench.parse_samples(self.log.replace(old, new))
        with self.assertRaises(ValueError):
            bench.summarize([bench.parse_samples(self.log),
                             bench.parse_samples(self.log.replace("9876", "9877"))])
