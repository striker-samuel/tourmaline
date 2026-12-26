"""Evaluate the ridge graph's linked inputs without a renderer or a cooked map."""

import json
import math
from pathlib import Path
import unittest


GRAPH = Path(__file__).resolve().parents[1] / "procedurals" / "ridge_spindrift.procedural"


def sample(x, z, temperature):
    inputs = {"WindX": x, "WindZ": z, "WindSpeed": math.hypot(x, z), "Temperature": temperature}
    graph = json.loads(GRAPH.read_text(encoding="utf-8"))
    nodes = {n["id"]: n for n in graph["nodes"]}
    edges = {(dst, port): src for _, src, dst, port in graph["links"]}

    def value(node, name):
        key = node["id"], name
        if key not in edges:
            return node["values"][name]
        n = nodes[edges[key]]
        op = n["type"]
        if op in inputs:
            return inputs[op]
        if op == "Parameter":
            return n["values"]["value"]
        if op == "Smoothstep":
            low, high = value(n, "low"), value(n, "high")
            t = min(1., max(0., (value(n, "x") - low) / (high - low)))
            return t * t * (3 - 2 * t)
        a, b = value(n, "a"), value(n, "b")
        if op == "Multiply":
            return a * b
        if op == "Subtract":
            return a - b
        if op == "Max":
            return max(a, b)
        if op == "Divide":
            return a / b
        raise AssertionError(op)

    card, = (n for n in nodes.values() if n["type"] == "GpuLitSprites")
    source = nodes[edges[card["id"], "source"]]
    if source["type"] != "TerrainDrift":
        raise AssertionError("Spindrift must start on terrain")
    fields = {p: value(source, p) for p in ("rate", "vx", "vz")}
    return {**source["values"], **fields}, card["values"]


class RidgeSpindrift(unittest.TestCase):
    def test_temperature_and_gust(self):
        def rate(speed, temperature):
            return sample(speed, 0, temperature)[0]["rate"]
        self.assertEqual(0, rate(3, -15))
        self.assertEqual(0, rate(14, 2))
        self.assertTrue(0 < rate(12, 0) < rate(12, -5))
        self.assertTrue(0 < rate(6, -10) < rate(10, -10))

    def test_transport(self):
        p, _ = sample(-18, 24, -15)
        self.assertLess(p["vx"], 0)
        self.assertAlmostEqual(p["vz"], -4 * p["vx"] / 3)
        cap = math.hypot(p["vx"], p["vz"])
        # Include the +25% particle speed jitter when projecting the endpoint.
        self.assertLessEqual(cap * 1.25 * (p["life"] + p["lifeRange"]), 6)
        self.assertTrue(0 < p["height"] < .2)
        self.assertEqual(0, p.get("speciesMask", 0))

    def test_lit_powder_budget(self):
        p, card = sample(20, 0, -20)
        self.assertLess(p["rate"] * (p["life"] + p["lifeRange"]), 160)
        self.assertEqual(1, card["aspect"])
        self.assertGreater(card["endRatio"], 1)
        self.assertLess(card["size"] * card["endRatio"], .6)
        for channel in ("red", "green", "blue"):
            self.assertLessEqual(card[channel] * card["intensity"] * 1.085, 1)


if __name__ == "__main__":
    unittest.main()
