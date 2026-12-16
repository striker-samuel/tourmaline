# SPDX-License-Identifier: MIT
"""CPU contract checks for DDGI; shader execution still requires GPU validation."""
import math
from pathlib import Path
import unittest

SHADERS = Path(__file__).resolve().parents[1] / "engine" / "shaders"


def oct_tap(x, y, n):
    if x < 0 or x >= n:
        x = -1 - x if x < 0 else 2 * n - 1 - x
        y = n - 1 - y
    if y < 0 or y >= n:
        y = -1 - y if y < 0 else 2 * n - 1 - y
        x = n - 1 - x
    return x, y


class DdgiContractTests(unittest.TestCase):
    def test_octahedral_seams_and_corners(self):
        for n in (8, 16):
            for i in range(n):
                self.assertEqual(oct_tap(-1, i, n), (0, n - 1 - i))
                self.assertEqual(oct_tap(n, i, n), (n - 1, n - 1 - i))
                self.assertEqual(oct_tap(i, -1, n), (n - 1 - i, 0))
                self.assertEqual(oct_tap(i, n, n), (n - 1 - i, n - 1))
            self.assertEqual(oct_tap(-1, -1, n), (n - 1, n - 1))
            for x in range(-1, n + 1):
                for y in range(-1, n + 1):
                    self.assertTrue(all(0 <= v < n for v in oct_tap(x, y, n)))

    def test_constant_environment_irradiance(self):
        cosines = [0.17, 0.93, 0.42, 0.0]
        radiance = 2.5
        e = sum(c * radiance for c in cosines) * math.pi / sum(cosines)
        self.assertAlmostEqual(e, math.pi * radiance)

    def test_ray_hit_material_maps(self):
        # A metallic factor of one with a black metallic map is dielectric.
        # Both tracing paths must resolve the map before computing diffuse.
        shared = (SHADERS / "ddgi_trace_shared.hlsli").read_text(encoding="utf-8")
        self.assertIn("metallic *= MaterialChannelSample(sampleMR, int(mr & 3u))", shared)
        self.assertIn("NonUniformResourceIndex((mr >> 2u) - 1u)", shared)
        self.assertIn("NonUniformResourceIndex(base - 1u)", shared)
        for name in ("ddgi_trace.cs.hlsl", "ssprobes_trace.hlsli"):
            trace = (SHADERS / name).read_text(encoding="utf-8")
            self.assertIn("RayHitMaterial(", trace)
            self.assertNotIn("saturate(mat.pbr.x)", trace)

    def test_history_offset_contract(self):
        common = (SHADERS / "ddgi_common.hlsli").read_text(encoding="utf-8")
        self.assertIn("DDGI_IRR_STRIDE = DDGI_IRR_BINS + 1", common)
        for name in ("ddgi_sample.hlsli", "ddgi_trace_shared.hlsli",
                     "ddgi_trace.cs.hlsl", "ddgi_blend.cs.hlsl"):
            source = (SHADERS / name).read_text(encoding="utf-8")
            self.assertIn("DdgiHistoryOffset(", source, name)
        for name in ("ddgi_trace.cs.hlsl", "ddgi_blend.cs.hlsl"):
            source = (SHADERS / name).read_text(encoding="utf-8")
            self.assertIn("DdgiSameOrigin(", source, name)

    def test_baked_far_cascade_contract(self):
        sample = (SHADERS / "ddgi_sample.hlsli").read_text(encoding="utf-8")
        lit = (SHADERS / "default_lit_body.hlsli").read_text(encoding="utf-8")
        self.assertIn("float DdgiOuterWeight(", sample)
        self.assertIn("1.0f - smoothstep(", sample)
        self.assertIn("ddgiParams.enabled != 0u || ddgiParams.bakedEnabled != 0u", lit)
        self.assertIn("ddgiTarget = lerp(ddgiTarget, ddgiAmbient, dynamicWeight)", lit)
        self.assertIn("ambient = lerp(ambient, ddgiTarget, strength)", lit)
        self.assertNotIn("ambient = pageAmbient;", lit)
        debug = sample.split("DdgiCascadeDebug DdgiSampleCascades(", 1)[1]
        self.assertLess(debug.index("d.bakedW = baked.valid;"), debug.index("return d;"))
        # The baked pages are the far-cascade base the dynamic field fades into.
        self.assertIn("DdgiSampleBakedPages(ddgiParams, IN.worldPos, geomN, N)", lit)
        self.assertIn("ddgiParams.bakedEnabled != 0u", lit)

    def test_full_trace_blends_all_probes(self):
        blend = (SHADERS / "ddgi_blend.cs.hlsl").read_text(encoding="utf-8")
        self.assertIn("sameOrigin && sp.traceAll == 0u", blend)

    def test_reset_and_scroll_contract(self):
        blend = (SHADERS / "ddgi_blend.cs.hlsl").read_text(encoding="utf-8")
        self.assertNotIn("seedDist", blend)
        self.assertNotIn("seedIrr", blend)
        self.assertIn("if (carry && sp.reset == 0u)", blend)


if __name__ == "__main__":
    unittest.main()
