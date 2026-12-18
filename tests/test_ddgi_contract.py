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
    def test_filtered_probe_border_matches_manual_taps(self):
        # Scatter each blend invocation to its interior and border cells.
        # Compare with the independent manual gather, including diagonal taps.
        for n in (8, 16):
            cells = {}

            def put(x, y):
                self.assertNotIn((x, y), cells)
                cells[x, y] = (i - 1, j - 1)

            for i in range(1, n + 1):
                for j in range(1, n + 1):
                    put(i, j)
                    bx = 0 if i == 1 else n + 1
                    by = 0 if j == 1 else n + 1
                    if i in (1, n):
                        put(bx, n + 1 - j)
                    if j in (1, n):
                        put(n + 1 - i, by)
                    if i in (1, n) and j in (1, n):
                        put(n + 1 - bx, n + 1 - by)
            for x in range(n + 2):
                for y in range(n + 2):
                    self.assertEqual(cells[x, y], oct_tap(x - 1, y - 1, n))

    def test_filter_atlas_publication(self):
        blend = (SHADERS / "ddgi_blend.cs.hlsl").read_text(encoding="utf-8")
        sample = (SHADERS / "ddgi_sample.hlsli").read_text(encoding="utf-8")
        volume = (SHADERS.parent / "include/Engine/Rendergraph/ddgi.h").read_text(encoding="utf-8")
        # Carry, invalidation and fresh history must all publish both fields.
        self.assertEqual(blend.count("DdgiWriteMoments(probe, bin,"), 3)
        self.assertEqual(blend.count("DdgiWriteIrr(probe, bin,"), 3)
        self.assertIn("if (sp.atlasPlusOne == 0u)", blend)
        self.assertIn("if (d.atlasPlusOne != 0u)", sample)
        self.assertIn("atlas.HintImage(pass, true)", volume)
        self.assertIn("atlas.HintImage(pass, false)", volume)
        self.assertIn("!ctx.SupportsFilteredRgba32fStorage()", volume)
        self.assertNotIn("params.volumes[v]", sample)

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
        for name in ("ddgi_sample.hlsli", "ddgi_trace.cs.hlsl", "ddgi_blend.cs.hlsl"):
            source = (SHADERS / name).read_text(encoding="utf-8")
            self.assertIn("DdgiHistoryOffset(", source, name)
        for name in ("ddgi_trace.cs.hlsl", "ddgi_blend.cs.hlsl"):
            source = (SHADERS / name).read_text(encoding="utf-8")
            self.assertIn("DdgiSameOrigin(", source, name)

    def test_lit_directions_share_visibility_and_keep_separate_validity(self):
        lit = (SHADERS / "default_lit_body.hlsli").read_text(encoding="utf-8")
        sample = (SHADERS / "ddgi_sample.hlsli").read_text(encoding="utf-8")
        # A second walk for the rough reflection duplicates all distance taps.
        self.assertEqual(lit.count("DdgiSampleIrradiance("), 1)
        pair = sample.split("DdgiSamplePair DdgiSampleVolumePair(", 1)[1]
        pair = pair.split("DdgiSampleResult DdgiSampleVolume(", 1)[0]
        self.assertEqual(pair.count("DdgiHistoryOffset("), 1)
        self.assertEqual(pair.count("DdgiVisibility("), 1)
        self.assertIn("DdgiNormalizeSample(acc, wSum)", pair)
        self.assertIn("DdgiNormalizeSample(specAcc, specSum)", pair)
        # Invalid fine reflection bins must still reach a valid coarse sample.
        self.assertIn("!wantSpecular || result.specular.valid > 0.0f", sample)
        self.assertIn("DdgiCombineSamples(result.specular, samplePair.specular, t)", sample)

    def test_scroll_keeps_the_blend_inside_shared_probe_planes(self):
        sample = (SHADERS / "ddgi_sample.hlsli").read_text(encoding="utf-8")
        renderer = (SHADERS.parent / "src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        self.assertIn("std::floor(position / spacing + phase)", renderer)
        self.assertIn("int32_t((count - 1u) / 2u)", renderer)
        self.assertIn("(0.5f + DDGI_NORMAL_BIAS) * d.spacing", sample)
        self.assertEqual(sample.count("DdgiCascadeReach(dFine, cameraPos, worldPos)"), 2)
        self.assertIn("DdgiCascadeReach(d, cameraPos, worldPos)", sample)
        self.assertIn("fine.valid *= 1.0f - t", sample)
        lit = (SHADERS / "default_lit_body.hlsli").read_text(encoding="utf-8")
        self.assertIn("outerWeight * min(ddgi.valid, field.specular.valid)", lit)

        # In cell units, even grids scroll at integers and odd grids at
        # half integers. Exercise both directions and negative coordinates.
        for count in (8, 16, 9):
            phase = 0.5 if count % 2 else 0.0
            half = (count - 1) / 2
            bias = 0.25
            extent = half - 0.5 - bias
            for boundary in (-447 - phase, -phase, 999 - phase):
                for eye in (boundary - 1e-6, boundary, boundary + 1e-6):
                    first = math.floor(eye + phase) - (count - 1) // 2
                    center = first + half
                    anchor = max(center - 0.5, min(eye, center + 0.5))
                    self.assertAlmostEqual(anchor, eye)
                    self.assertGreaterEqual(anchor - extent - bias, first)
                    self.assertLessEqual(anchor + extent + bias, first + count - 1)

    def test_baked_far_cascade_contract(self):
        sample = (SHADERS / "ddgi_sample.hlsli").read_text(encoding="utf-8")
        lit = (SHADERS / "default_lit_body.hlsli").read_text(encoding="utf-8")
        self.assertIn("float DdgiOuterWeight(", sample)
        self.assertIn("1.0f - smoothstep(", sample)
        self.assertIn("ddgiParams.enabled != 0u || ddgiParams.bakedPageCount != 0u", lit)
        self.assertIn("lerp(page.irradiance, ddgi.irradiance, live)", lit)
        self.assertIn("ambient = lerp(ambient, ddgiTarget, strength * coverage)", lit)
        self.assertNotIn("ambient = pageAmbient;", lit)
        debug = sample.split("DdgiCascadeDebug DdgiSampleCascades(", 1)[1]
        self.assertLess(debug.index("d.bakedW = baked.valid;"), debug.index("return d;"))
        # The baked pages are the far-cascade base the dynamic field fades into.
        self.assertIn("DdgiSampleBakedPages(ddgiParams, IN.worldPos, geomN, N)", lit)
        self.assertIn("ddgiParams.bakedPageCount != 0u", lit)

    def test_solar_keys_share_visibility_and_keep_the_baked_layer_beyond_live_reach(self):
        sample = (SHADERS / "ddgi_sample.hlsli").read_text(encoding="utf-8")
        lit = (SHADERS / "default_lit_body.hlsli").read_text(encoding="utf-8")
        renderer = (SHADERS.parent / "src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        common = (SHADERS / "ddgi_common.hlsli").read_text(encoding="utf-8")
        self.assertIn("uint bakedKeys;", common)
        self.assertIn("float bakedWeight;", common)
        self.assertIn("keys * stride, params.bakedWeight", sample)
        self.assertIn("lerp(value.rgb, other.rgb, keyWeight)", sample)
        self.assertIn("ddgiParams.bakedPageCount != 0u && dynamicWeight < 1.0f", lit)
        self.assertIn("const float coverage = page.valid > 0.0f ? 1.0f : live;", lit)
        self.assertNotIn("bakedNearInvExtent", sample)
        upload = renderer.split("void WorldRenderer::UploadDdgiParams(", 1)[1].split("\n}", 1)[0]
        self.assertIn("CurrentSolarPair()", upload)
        self.assertIn("ddgiParams.bakedWeight = pair.weight;", upload)
        self.assertEqual(upload.count("UploadDataToBuffer("), 1)
        self.assertNotIn("ReadBakeBytes(", upload)

    def test_ddgi_shadow_lift_is_after_interpolation_and_preserves_black(self):
        lit = (SHADERS / "default_lit_body.hlsli").read_text(encoding="utf-8")
        self.assertLess(lit.index("lerp(page.irradiance, ddgi.irradiance, live)"),
                        lit.index("E *= lerp(1.0f, gain, ddgiParams.shadowLift)"))
        self.assertLess(lit.index("ddgiParams.debug == 3u"), lit.index("ddgiParams.shadowLift"))
        def lift(x, amount):
            gain = min(16, max(1, math.sqrt(100 / max(x, 1e-5))))
            return x * (1 + (gain - 1) * amount)
        for x in (0, 0.01, 0.2, 1, 10, 100, 200):
            self.assertEqual(lift(x, 0), x)
            self.assertTrue(x <= lift(x, 1) <= 16 * x)
        self.assertEqual(lift(200, 1), 200)
        values = [lift(i * .01, .65) for i in range(11000)]
        self.assertEqual(values, sorted(values))

    def test_diffuse_paths_can_leave_a_page(self):
        trace = (SHADERS / "ddgi_trace.cs.hlsl").read_text(encoding="utf-8")
        self.assertIn("depth <= sp.bounces", trace)
        self.assertNotIn("DdgiSampleEIndirect", trace)
        self.assertIn("throughput * DdgiSkyRadiance(frame, ray.Direction)", trace)
        self.assertIn("throughput *= saturate(diffuse)", trace)
        self.assertIn("ray.Direction = DdgiCosineDirection", trace)
        primary = trace.split("if (depth == 0u) {", 1)[1].split("}", 1)[0]
        for field in ("result.distance =", "result.flags ="):
            self.assertIn(field, primary)
            self.assertEqual(trace.count(field), 1)
        renderer = (SHADERS.parent / "src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        self.assertIn("AppendDdgiHashWord(config, m_headlessPins.ddgiBounces)", renderer)
        self.assertEqual(renderer.count("grid.bounces = m_headlessPins.ddgiBounces"), 2)

    def test_sh9_is_only_for_distant_heightfield_draws(self):
        environment = (SHADERS / "environment.hlsli").read_text(encoding="utf-8")
        self.assertIn("smoothstep(256.0f, 512.0f, distanceToEye)", environment)
        self.assertLess(environment.index("distanceToEye <= 256.0f"),
                        environment.index("float4 probe = DiffuseLevel"))
        for name in ("terrain.frag.hlsl", "planar_terrain.frag.hlsl"):
            self.assertIn("DistantTerrainDiffuse(", (SHADERS / name).read_text(encoding="utf-8"))
        for name in ("default_lit_body.hlsli", "terrain_water.frag.hlsl",
                     "placement_surface.frag.hlsl"):
            shader = (SHADERS / name).read_text(encoding="utf-8")
            self.assertNotIn("DistantTerrainDiffuse(", shader)
            self.assertNotIn("ProbeDiffuseOrSky(", shader)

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
