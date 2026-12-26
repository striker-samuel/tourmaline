"""Evaluate the summer seed graph from its links, independent of node IDs."""
import json
import math
from pathlib import Path
import unittest


ASSET = Path(__file__).resolve().parents[1] / "procedurals" / "meadow_seed.procedural"
GRAPH = json.loads(ASSET.read_text(encoding="utf-8"))
NODES = {n["id"]: n for n in GRAPH["nodes"]}
SOURCES = {(dest, port): src for _, src, dest, port in GRAPH["links"]}


def smooth(x, low, high):
    t = min(1., max(0., (x - low) / (high - low)))
    return t * t * (3 - 2 * t)


def emitter(**changes):
    values = dict(Daylight=1, EcotopeWeight=.85, Temperature=19, GroundHeight=300,
                  Rain=0, Storm=0, Heat=0, WindX=2.7, WindZ=-1.2)
    values.update(changes)
    values["WindSpeed"] = math.hypot(values["WindX"], values["WindZ"])

    def sample(node):
        kind = NODES[node]["type"]
        if kind in values:
            return values[kind]
        args = dict(NODES[node].get("values", {}))
        for (target, key), source in SOURCES.items():
            if target == node:
                args[key] = sample(source)
        return {
            "Parameter": lambda value: value,
            "Multiply": lambda a, b: a * b,
            "Subtract": lambda a, b: a - b,
            "Max": max_pair,
            "Smoothstep": smooth,
            "TerrainDrift": dict,
        }[kind](**args)

    def max_pair(a, b):
        return max(a, b)

    renderer, = (k for k, n in NODES.items() if n["type"] == "GpuLitSprites")
    result = sample(SOURCES[renderer, "source"])
    # The palette combines the tile blend and ecotope before graph evaluation.
    # ProceduralFrame applies that weight once more to the absolute spawn rate.
    result["rate"] *= values["EcotopeWeight"]
    return result


class MeadowSeedTests(unittest.TestCase):
    def test_rejects_bad_weather_cold_and_adjacent_habitats(self):
        for conditions in (dict(Rain=.1), dict(Storm=.55), dict(Heat=.1),
                           dict(Daylight=.45), dict(Temperature=8), dict(Temperature=28),
                           dict(GroundHeight=720), dict(WindX=-3, WindZ=4),
                           dict(EcotopeWeight=.71), dict(EcotopeWeight=.5)):
            with self.subTest(**conditions):
                self.assertEqual(emitter(**conditions)["rate"], 0)

    def test_release_tapers_at_the_opening(self):
        rates = [emitter(EcotopeWeight=w)["rate"] for w in (.75, .77, .79, .82, 1)]
        self.assertTrue(all(a < b for a, b in zip(rates, rates[1:])))
        self.assertLess(emitter(Daylight=.77)["rate"], rates[-2])
        self.assertGreater(emitter(Daylight=.77)["rate"], 0)

    def test_sparse_lit_strands_and_limited_drift(self):
        self.assertEqual(len(NODES), len(GRAPH["nodes"]))
        self.assertEqual(len(SOURCES), len(GRAPH["links"]))
        sprite, = [n["values"] for n in NODES.values() if n["type"] == "GpuLitSprites"]
        self.assertTrue(1 < sprite["aspect"] < 2.5)
        self.assertLess(sprite["size"] * sprite["aspect"], .045)
        e = emitter(EcotopeWeight=1, WindX=-3.8, WindZ=3)
        self.assertLess(e["vx"], 0)
        self.assertGreater(e["vz"], 0)
        self.assertGreater(e["vy"], 0)
        self.assertLess(math.hypot(e["vx"], e["vz"]) * 1.25 * (e["life"] + e["lifeRange"]), 6)
        mean_life = e["life"] + .5 * e["lifeRange"]
        count = mean_life * emitter(EcotopeWeight=1)["rate"]
        self.assertTrue(8 < count <= 22)
        self.assertGreater(e["height"], .3)
        self.assertLess(e["height"], .75)
