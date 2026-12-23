"""Shared binary level map contracts."""
import sys
import unittest
from pathlib import Path
from tempfile import TemporaryDirectory

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
try:
    from level_zones import read_zones, write_zones
finally:
    sys.path.pop(0)


class LevelZonesTests(unittest.TestCase):
    def test_map_round_trip(self):
        data = {"navigation": {"world": 2**64 - 1},
                "descent": {"camera": {"graph": "Descent.statemachine"},
                            "balls": [{"radius": 0.125}]},
                "zones": [{"name": "Río", "center": [-4, 5, 6]}]}
        with TemporaryDirectory() as folder:
            path = Path(folder) / "zones.msgpack"
            write_zones(path, data)
            self.assertEqual(read_zones(path), data)
            encoded = path.read_bytes()
            for invalid in (b'{"zones":[]}', encoded[:-1], encoded + encoded, b'\x90'):
                path.write_bytes(invalid)
                with self.assertRaises(ValueError):
                    read_zones(path)

    def test_valley_fixture(self):
        path = Path(__file__).resolve().parents[2] / "benchmarks/bistro_valley.msgpack"
        zones = read_zones(path)["zones"]
        self.assertEqual(len(zones), 5)
        self.assertEqual(zones[0]["density"], 0.00155)
