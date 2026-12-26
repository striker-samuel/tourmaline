"""Source-level checks for the Black Cape leaf-fall graph."""

import ast
import json
import math
from pathlib import Path
import unittest


TOOLS = Path(__file__).resolve().parents[1]


class AutumnLeaves(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        source = TOOLS / "procedurals" / "autumn_leaves.procedural"
        graph = json.loads(source.read_text(encoding="utf-8"))
        cls.nodes = {node["id"]: node for node in graph["nodes"]}
        cls.edges = {(dst, port): src for _, src, dst, port in graph["links"]}
        cls.cards, = (n for n in cls.nodes.values() if n["type"] == "GpuLeaves")
        cls.source = cls.nodes[cls.edges[cls.cards["id"], "source"]]

    def test_scanned_palette(self):
        # Parse literals without loading the OpenCV-based scan importer.
        path = TOOLS / "island_trees.py"
        source = path.read_text(encoding="utf-8")
        defs = {n.targets[0].id: ast.literal_eval(n.value)
                for n in ast.parse(source).body
                if isinstance(n, ast.Assign) and isinstance(n.targets[0], ast.Name)
                and n.targets[0].id in ("FORMS", "STANDS")}
        self.assertEqual(self.source["type"], "TerrainDrift")
        cfg = self.source["values"]
        expected = sum(1 << i for i, form in enumerate(defs["FORMS"]) if form[0] in ("oak", "birch"))
        self.assertEqual(cfg["speciesMask"], expected)
        self.assertEqual([row for row, tint, _ in defs["STANDS"]
                          if cfg["standMin"] <= tint <= cfg["standMax"]], [4])

    def test_size_and_release(self):
        cfg = self.source["values"]
        card = self.cards["values"]
        self.assertLessEqual(2 * card["size"], .14)
        self.assertGreaterEqual(2 * card["size"] * card["endRatio"], .07)
        self.assertLess(card["aspect"], 1.6)
        self.assertLess(cfg["vy"], 0)
        self.assertGreater(cfg["height"] - cfg["radius"], 2)

    def test_wind_response_and_live_budget(self):
        def sample(wind, seconds=0., weight=1.):
            def value(node, port):
                key = node["id"], port
                if key not in self.edges:
                    return node["values"][port]
                src = self.nodes[self.edges[key]]
                def arg(p):
                    return value(src, p)
                kind = src["type"]
                if kind == "Time":
                    return seconds
                if kind == "EcotopeWeight":
                    return weight
                if kind == "Sin":
                    return math.sin(arg("radians"))
                if kind == "Add":
                    return arg("a") + arg("b")
                if kind == "WindX":
                    return wind[0]
                if kind == "WindZ":
                    return wind[1]
                if kind == "WindSpeed":
                    return math.hypot(*wind)
                if kind == "Parameter":
                    return arg("value")
                if kind == "Max":
                    return max(arg("a"), arg("b"))
                if kind == "Multiply":
                    return arg("a") * arg("b")
                if kind == "Divide":
                    return arg("a") / arg("b")
                if kind == "Lerp":
                    return arg("a") + (arg("b") - arg("a")) * arg("t")
                if kind == "Smoothstep":
                    t = min(1., max(0., (arg("x") - arg("low")) / (arg("high") - arg("low"))))
                    return t * t * (3 - 2 * t)
                self.fail(kind)
            # Match ProceduralFrame::Append's site-weighted spawn rate.
            return (weight * value(self.source, "rate"),
                    value(self.source, "vx"), value(self.source, "vz"))

        calm, x, z = sample((0, 0))
        self.assertEqual((x, z), (0, 0))
        light, x, z = sample((1, -2))
        self.assertGreater(x, 0)
        self.assertAlmostEqual(z, -2 * x)
        strong, x, z = sample((18, -24))
        self.assertTrue(0 < calm < light < strong)
        self.assertLessEqual(math.hypot(x, z), .5)
        cfg = self.source["values"]
        self.assertGreater(cfg["gravity"], 0)
        self.assertGreater(cfg["response"], 0)
        self.assertEqual(len([s for s in self.nodes.values() if s["type"] == "TerrainDrift"]), 1)
        self.assertEqual(sample((4, 0), weight=0)[0], 0)
        self.assertLess(sample((4, 0), weight=.1)[0], sample((4, 0), weight=.4)[0])

        # Simulate the GPU fractional carry at 60 Hz. Count even the
        # longest-lived, fading leaves against the full pool budget.
        ticks = math.ceil(60 * (cfg["life"] + cfg["lifeRange"]))
        for speed, weight in [(2, .64), (5, .48), (32, 1.)]:
            rates = [sample((speed, 0), k / 60, weight)[0] for k in range(1800)]
            self.assertLess(min(rates), .12 * max(rates))
            self.assertLessEqual(max(rates), 3.5)
            totals = [0]
            carry = 0.
            for rate in rates:
                carry += rate / 60
                totals.append(math.floor(carry))
            live = [b - a for a, b in zip(totals, totals[ticks:])]
            self.assertLessEqual(max(live), 7)
            self.assertTrue(3 <= sum(live) / len(live) <= 6)


if __name__ == "__main__":
    unittest.main()
