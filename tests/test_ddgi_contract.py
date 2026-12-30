# SPDX-License-Identifier: MIT
"""CPU contract checks for DDGI; shader execution still requires GPU validation."""
import math
import struct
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
    def test_large_world_ray_origin(self):
        def f32(x):
            return struct.unpack("f", struct.pack("f", x))[0]

        for shader in ("ddgi_trace_shared.hlsli", "raytraced_sun_shadow.cs.hlsl"):
            self.assertIn("OffsetRayOrigin(", (SHADERS / shader).read_text(encoding="utf-8"))
        # Worst-case dominant direction is a unit cube diagonal.
        for coordinate in (1.0, 32768.0, -131072.0, 1000000.0, -1000000.0):
            for direction in (-1.0, 1.0):
                for bias in (0.001, 0.004):
                    step = max(bias, abs(coordinate) * 2**-23)
                    moved = f32(coordinate + f32(direction * step / math.sqrt(3)))
                    self.assertGreater((moved - coordinate) * direction, 0)
                    if coordinate == 1.0:
                        self.assertEqual(step, bias)

    def test_relocation_reach_preserves_exit_selection(self):
        shader = (SHADERS / "ddgi_relocate.cs.hlsl").read_text(encoding="utf-8")
        self.assertIn("min(sp.maxDistance, limit)", shader)
        self.assertIn("ray.TMax = reach", shader)
        for spacing in (0.001, 0.1, 1.5, 6, 200):
            clearance = max(0.002, spacing * 0.05)
            limit = spacing * 0.45
            for distance in (0.01, 60, 200):
                def move(hit, reach):
                    if 0.001 <= hit <= reach and hit < distance and hit + clearance <= limit:
                        return hit + clearance
                    return 0

                for hit in (0.002, limit - clearance, limit - clearance + 1e-5,
                            limit, distance, 40):
                    self.assertEqual(move(hit, distance), move(hit, min(distance, limit)))

    def test_sun_reach_is_independent_of_local_probe_cutoff(self):
        shader = (SHADERS / "ddgi_trace_shared.hlsli").read_text(encoding="utf-8")
        self.assertIn("ray.TMax = maxDistance;", shader)
        self.assertIn("sunRay.TMax = max(maxDistance, 200.0f);", shader)

    def test_bake_work_is_independent_of_live_sampling(self):
        renderer = (SHADERS.parent / "src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        header = (SHADERS.parent / "include/Engine/Renderer/WorldRenderer.h").read_text(encoding="utf-8")
        busy = header.split("bool BakeBusy() const", 1)[1].split("}", 1)[0]
        self.assertIn("m_ddgiBakeAuto && !m_ddgiBakeAutoStarted", busy)
        self.assertIn("m_ddgiBakePendingDownload.has_value()", busy)
        self.assertIn("LiveDdgiRequested() || BakeBusy()", renderer.split("const bool needRayScene =", 1)[1].split(";", 1)[0])
        frame = renderer.split("if ((ddgiWants || BakeBusy())", 1)[1].split("UploadDdgiParams(", 1)[0]
        self.assertIn("if (ddgiWants) {", frame)
        self.assertIn("if (m_ddgiBakeAuto && !m_ddgiBakeAutoStarted)", frame)
        self.assertIn("UpdateDdgiBake(frameUniformsAddress", frame)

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

    def test_quad_membership_and_corner_distribution(self):
        # The ballot spans up to four uints. No votes from an adjacent
        # quad can replace a missing lane, even at a word boundary.
        for start in range(0, 128, 4):
            for mask in range(16):
                words = [0xffffffff] * 4
                shift = start % 32
                words[start // 32] ^= (15 ^ mask) << shift
                for lane in range(start, start + 4):
                    shared = ((words[lane >> 5] >> (lane & 28)) & 15) == 15
                    self.assertEqual(shared, mask == 15)

        # The two Z faces cover all eight probes. Check the two reduction
        # steps with direction-dependent validity and unequal weights.
        corners = [[lane + i * 4 for i in range(2)] for lane in range(4)]
        self.assertEqual(sorted(sum(corners, [])), list(range(8)))
        for mask in range(256):
            weights = [(c + 1) if mask & (1 << c) else 0 for c in range(8)]
            for values in (weights, [w * c for c, w in enumerate(weights)]):
                lanes = [sum(values[c] for c in pair) for pair in corners]
                for stride in (1, 2):
                    lanes = [v + lanes[i ^ stride] for i, v in enumerate(lanes)]
                self.assertEqual(lanes, [sum(values)] * 4)

    def test_quad_shader_selection_and_edge_fallback(self):
        sample = (SHADERS / "ddgi_sample.hlsli").read_text(encoding="utf-8")
        variants = (SHADERS / "variants.txt").read_text(encoding="utf-8")
        renderer = (SHADERS.parent / "src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        rhi = (SHADERS.parent / "src/RHI/resource_manager.cpp").read_text(encoding="utf-8")
        for bit in ("VK_SHADER_STAGE_FRAGMENT_BIT", "VK_SUBGROUP_FEATURE_QUAD_BIT",
                    "VK_SUBGROUP_FEATURE_BALLOT_BIT"):
            self.assertIn(bit, rhi)
        self.assertIn("if (m_context->SupportsFragmentQuadBallot())", renderer)
        for suffix in ("quad", "gi0stdquad", "gi2quad", "gi3quad"):
            name = "gfxmesh_lit.frag.hlsl"
            self.assertIn(f"{name}.{suffix}.spv", renderer)
            row = next(line for line in variants.splitlines() if line.startswith(f"{name}|.{suffix}|"))
            self.assertIn("DDGI_QUAD=1", row)
        self.assertIn("WaveActiveBallot(coherent)", sample)
        self.assertIn("valid[lane >> 5] >> (lane & 28u)", sample)
        self.assertIn("share ? (lane & 3u) + i * 4u : g + i", sample)
        self.assertIn("share ? 2u : 8u", sample)
        self.assertIn("const bool share = false;", sample)
        self.assertIn("min(base + off, dims - 1u)", sample)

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
        self.assertIn("RayHitMaterial(mat, baseColor, metallic)", shared)
        self.assertNotIn("saturate(mat.pbr.x)", shared)
        for name in ("ddgi_trace.cs.hlsl", "ssprobes_main.hlsli"):
            trace = (SHADERS / name).read_text(encoding="utf-8")
            self.assertIn("TraceProbePath(", trace)

    def test_screen_probe_centres_and_clamped_gather(self):
        lit = (SHADERS / "default_lit_body.hlsli").read_text(encoding="utf-8")
        resolve = lit.split("if (frame.ssProbesEnabled", 1)[1].split("// GI baked debug", 1)[0]
        self.assertIn("clipPos.xy * frame.invViewportSize", resolve)
        self.assertNotIn("IN.uv", resolve)
        self.assertIn("clamp(base + offset, 0, grid - 1)", resolve)
        self.assertIn("giScale", resolve)
        # Odd extents must use the same normalized centres as the receiver.
        for extent in (1, 17, 1620, 2880, 3841):
            for tile in (8, 16, 32, 64, 128):
                cells = math.ceil(extent / tile)
                for i in range(cells):
                    pixel = math.floor((i + 0.5) * extent / cells)
                    coord = (pixel + 0.5) * cells / extent
                    self.assertEqual(math.floor(coord), i)
                    self.assertLessEqual(abs(coord - i - 0.5), 0.5 * cells / extent + 1e-12)

    def test_screen_probe_support_is_continuous_across_tiles(self):
        lit = (SHADERS / "default_lit_body.hlsli").read_text(encoding="utf-8")
        resolve = lit.split("if (frame.ssProbesEnabled", 1)[1].split("// GI baked debug", 1)[0]
        self.assertIn("SsSpline(frac(tileUV.x))", resolve)
        self.assertIn("SsSpline(frac(tileUV.y))", resolve)
        self.assertIn("smoothstep(0.0f, 0.12f, coverage)", resolve)
        self.assertIn("ambient = lerp(ambient,", resolve)
        self.assertIn("envVis = lerp(envVis,", resolve)

        def weights(x):
            cell = math.floor(x)
            f = x - cell
            return {cell - 1: 0.5 * (1 - f) ** 2,
                    cell: 0.5 + f * (1 - f), cell + 1: 0.5 * f ** 2}

        # One bright probe amid rejected neighbours used to switch to
        # unoccluded sky when the last compatible tap left the 2x2 gather.
        def resolve_line(x):
            w = weights(x)
            self.assertAlmostEqual(sum(w.values()), 1)
            coverage = w.get(0, 0)
            t = min(1, coverage / 0.12)
            return 1 - t * t * (3 - 2 * t)

        for x in (-1, -0.5, 0, 0.5, 1, 1.5, 2):
            self.assertAlmostEqual(resolve_line(x - 1e-6), resolve_line(x + 1e-6), places=5)
        self.assertEqual(resolve_line(0.5), 0)
        self.assertEqual(resolve_line(2), 1)

    def test_depth_edge_requests_preserve_slopes_and_select_a_second_layer(self):
        cache = (SHADERS / "ssprobes_cache.cs.hlsl").read_text(encoding="utf-8")
        self.assertIn("abs(dot(hit - pos, normal))", cache)
        self.assertIn("SsRequestAt(valid ? edge : index", cache)
        self.assertIn("sp.requests.Get().tiles[edge] = (SsRequest)0", cache)
        # Compare against a sloping plane rather than a fixed depth range.
        # Its endpoints differ by metres while the residual is exactly zero.
        def split(delta, normal, width):
            residual = abs(sum(x * n for x, n in zip(delta, normal)))
            return residual >= 0.01 + 0.32 * width

        slope = (0, 3 / 5, 4 / 5)
        self.assertFalse(split((0, 4, -3), slope, 0.25))
        self.assertFalse(split((0, 4, -3.001), slope, 0.25))
        self.assertTrue(split((0, 4, -3.25), slope, 0.25))
        self.assertFalse(split((0, 4, -3.25), slope, 1.0))
        # At a partial tile or on a one-pixel image every ring sample must
        # stay inside the corresponding normalized tile.
        for extent in (1, 17, 1620, 2880, 3841):
            for size in (8, 16, 32, 64, 128):
                cells = math.ceil(extent / size)
                for i in range(cells):
                    for direction in (-1, 0, 1):
                        pixel = math.floor((i + 0.5 + direction / 3) * extent / cells)
                        self.assertTrue(0 <= pixel < extent)
                        self.assertEqual(math.floor((pixel + 0.5) * cells / extent), i)

    def test_depth_edge_confirmation_wraps_at_the_end_of_the_ring(self):
        cache = (SHADERS / "ssprobes_cache.cs.hlsl").read_text(encoding="utf-8")
        self.assertIn("valid && support < 1.0f", cache)
        self.assertIn("depth[(j + 7) & 7]", cache)
        self.assertIn("depth[(j + 1) & 7]", cache)

        def eligible(centre, depths, j):
            z = depths[j]
            neighbours = (depths[(j - 1) % 8], depths[(j + 1) % 8])
            return z > 0 and (not centre or any(abs(q - z) < 0.035 * z for q in neighbours))

        ring = [0.2] + [0.1] * 7
        self.assertFalse(eligible(True, ring, 0))
        self.assertTrue(eligible(False, ring, 0))
        ring[7] = 0.201
        self.assertTrue(eligible(True, ring, 0))
        self.assertTrue(eligible(True, ring, 7))

    def test_secondary_history_can_validate_an_unpublished_edge(self):
        cache = (SHADERS / "ssprobes_cache.cs.hlsl").read_text(encoding="utf-8")
        blur = (SHADERS / "ssprobes_blur.cs.hlsl").read_text(encoding="utf-8")
        self.assertIn("sp.resetHistory != 0u ? 1.0f : confidence", cache)
        self.assertIn("surface.w >= 0.0f", cache)
        self.assertIn("layer != 0 && surface.w <= 0.0f", blur)
        self.assertIn("positions.Load(int3(tile.x, tile.y + int(sp.outHeight), 0)).w > 0.0f", blur)
        # An intermittent secondary sample cannot light the receiver.
        # Zero confidence still records the surface so two consecutive
        # observations can publish it. A cut has no history to validate.
        previous = -1
        published = []
        for hit, reset in [(True, False), (False, False), (True, False),
                           (True, False), (False, False), (True, True)]:
            previous = int(reset or previous >= 0) if hit else -1
            published.append(previous > 0)
        self.assertEqual(published, [False, False, False, True, False, True])

    def test_depth_edge_layers_match_all_passes(self):
        renderer = (SHADERS.parent / "src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        cache = (SHADERS / "ssprobes_cache.cs.hlsl").read_text(encoding="utf-8")
        blur = (SHADERS / "ssprobes_blur.cs.hlsl").read_text(encoding="utf-8")
        lit = (SHADERS / "default_lit_body.hlsli").read_text(encoding="utf-8")
        self.assertIn("kSsRequestStride * tileGridX * rows", renderer)
        self.assertIn('addSurfacePass("SsProbesTrace", 2u, tileGridX, rows', renderer)
        self.assertIn("blurPush, tileGridX, rows", renderer)
        self.assertIn("index + sp.outWidth * sp.outHeight", cache)
        self.assertIn("(i >> 2) * int(sp.outHeight)", cache)
        self.assertIn("tid.y % sp.outHeight", blur)
        self.assertIn("paired ? -centre.a : centre.a", blur)
        self.assertIn("SsUnpackNormal(abs(E.a))", lit)
        self.assertIn("max(tileCoverage, nearWeight)", lit)
        for width, height in ((1, 1), (90, 51), (13, 9)):
            # Odd row counts must have no workgroup padding between layers.
            ids = {x + (y + layer * height) * width
                   for layer in (0, 1) for y in range(height) for x in range(width)}
            self.assertEqual(ids, set(range(2 * width * height)))

    def test_surface_cache_age_follows_the_slot_across_camera_motion(self):
        cache = (SHADERS / "ssprobes_cache.cs.hlsl").read_text(encoding="utf-8")
        trace = (SHADERS / "ssprobes_main.hlsli").read_text(encoding="utf-8")
        self.assertIn("sp.resetHistory == 0u", cache)
        self.assertIn("dot(normal, SsUnpackNormal(old.a))", cache)
        self.assertIn("abs(dot(delta, normal))", cache)
        self.assertIn("confidence = smoothstep(0.0f, 0.25f, total)", cache)
        self.assertIn("DdgiMix(slot) + sp.updateIndex", trace)
        self.assertIn("elapsed < sp.updateDivisor", trace)
        self.assertIn("anchor = sp.cache.Get().entries[slot].anchor", trace)
        for period in (1, 2, 4, 8, 16, 32, 64):
            for phase in range(period):
                last = None
                for frame in range(3 * period + 1):
                    scheduled = ((phase + frame) & (period - 1)) == 0
                    if last is None or scheduled or frame - last >= period:
                        last = frame
                    self.assertLess(frame - last, period)
                # Re-enter the frustum after missing a scheduled update.
                self.assertGreaterEqual(5 * period - last, period)

    def test_surface_key_and_collision_election(self):
        shared = (SHADERS / "ssprobes_cache.hlsli").read_text(encoding="utf-8")
        cache = (SHADERS / "ssprobes_cache.cs.hlsl").read_text(encoding="utf-8")
        self.assertIn("floor(p / spacing + 0.5f)", shared)
        self.assertIn("all(sp.cache.Get().entries[slot].key == key)", cache)
        self.assertIn("InterlockedMin(sp.claims.Get().owner[chosen]", cache)
        self.assertIn("age <= 120u", cache)
        self.assertIn("SsCompatible(pos, normal", cache)
        cell = lambda x: math.floor(x / 0.25 + 0.5)
        self.assertEqual([cell(x) for x in (-0.26, -0.001, 0, 0.001, 0.26)], [-1, 0, 0, 0, 1])
        # Opposite sides of a partition have different face codes. A second
        # parallel surface in the same cell must still fail the plane test.
        self.assertNotEqual(2 * 1 + int(-1 < 0), 2 * 1 + int(1 < 0))
        self.assertEqual(cell(0.0), cell(0.07))
        self.assertGreater(0.07, 0.12 * 0.25)
        # Multiple requests competing for the last way in a full bucket.
        from itertools import permutations
        requests = [(0, False), (17, True), (9, True), (3, False)]
        for order in permutations(requests):
            claim = min(i | (0 if hit else 0x80000000) for i, hit in order)
            self.assertEqual(claim, 9)

    def test_surface_irradiance_and_visibility_share_ddgi_conventions(self):
        cache = (SHADERS / "ssprobes_cache.cs.hlsl").read_text(encoding="utf-8")
        trace = (SHADERS / "ssprobes_main.hlsli").read_text(encoding="utf-8")
        self.assertIn("DdgiBinDirection(lane, SS_RES)", trace)
        self.assertIn("DDGI_PI / max(cosineSum", trace)
        self.assertIn("float2(d, d * d)", trace)
        self.assertIn("2.0f * spacing", trace)
        self.assertEqual(cache.count("DdgiOctBilinearTaps("), 2)
        self.assertIn("DdgiVisibility(moments, distance)", cache)
        self.assertIn("sp.requests.Get().tiles[index].fallback = E", trace)
        # An open ray capped at two cell widths cannot drown out the
        # blocker with a 512 m moment. A receiver before the first hit
        # remains visible and the variance bound attenuates the far side.
        distances = [0.04, 0.04, 0.04, min(512.0, 2 * 0.25)]
        mean = sum(distances) / 4
        variance = sum(d * d for d in distances) / 4 - mean * mean
        self.assertLess(0.1, mean)
        self.assertLess((variance / (variance + (0.4 - mean) ** 2)) ** 3, 0.1)

    def test_screen_probe_dependencies_and_fallback(self):
        renderer = (SHADERS.parent / "src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        prepare = renderer.split("void WorldRenderer::PrepareScreenSpaceProbes(", 1)[1]
        prepare = prepare.split("data.ssProbesEnabled = 1u;", 1)[0]
        for requirement in ("m_passes.forwardPlusPrepass", "SupportsRayQueries()",
                            "RayTracingWorldReady()", "RayTracingMaterialAddress()",
                            "m_staticVertexPosBuffer", "m_staticIndexBuffer"):
            self.assertIn(requirement, prepare)
        self.assertIn("m_cameraCutThisFrame || !m_prevViewProjValid", renderer)
        self.assertNotIn("m_cameraCutThisFrame", prepare)
        self.assertIn("stage.AddBufferHint(m_ssSurfaceLogical, use)", renderer)
        self.assertIn("FreeBuffer(m_ssSurfaceLogical)", renderer)
        stages = ["SsProbesClear", "SsProbesActivate", "SsProbesTrace", "SsProbesResolve"]
        offsets = [renderer.index('addSurfacePass("' + name + '"') for name in stages]
        self.assertEqual(offsets, sorted(offsets))
        self.assertIn("blurPass.AddImageHint(m_ssProbesWorldPosLogical[cur]", renderer)
        self.assertIn("mainPass.AddImageHint(m_ssProbesWorldPosLogical[ssProbesSlot]", renderer)
        self.assertNotIn("if (frameData.ssProbesDebug == 2u)", renderer)
        header = (SHADERS.parent / "include/Engine/Renderer/WorldRenderer.h").read_text(encoding="utf-8")
        self.assertNotIn("SsProbes", header.split("enum class AmbientMode", 1)[1].split("}", 1)[0])
        self.assertNotIn("AmbientMode::SsProbes", renderer)
        self.assertNotIn("PrepareScreenSpaceProbes(frameData", renderer)
        self.assertIn("frameData.ssProbesEnabled = 0u;", renderer)

    def test_history_offset_contract(self):
        common = (SHADERS / "ddgi_common.hlsli").read_text(encoding="utf-8")
        self.assertIn("DDGI_IRR_STRIDE = DDGI_IRR_BINS + 1", common)
        for name in ("ddgi_sample.hlsli", "ddgi_trace.cs.hlsl", "ddgi_blend.cs.hlsl"):
            source = (SHADERS / name).read_text(encoding="utf-8")
            self.assertIn("DdgiHistoryOffset(", source, name)
        for name in ("ddgi_trace.cs.hlsl", "ddgi_blend.cs.hlsl"):
            source = (SHADERS / name).read_text(encoding="utf-8")
            self.assertIn("DdgiSameOrigin(", source, name)

    def test_window_confidence_uses_only_full_baked_moments(self):
        sample = (SHADERS / "ddgi_sample.hlsli").read_text(encoding="utf-8")
        self.assertEqual(sample.count("DdgiSurfaceConfidence("), 1)
        self.assertRegex(sample, r"if \(bakedPage\)\s+visibility = min\(visibility, DdgiSurfaceConfidence\(")
        calls = " ".join(sample.split())
        self.assertEqual(calls.count("keys * stride, params.bakedWeight, mirror * stride, crossWeight, true)"), 1)
        self.assertEqual(calls.count("uint2(0, 0), 0.0f, uint2(0, 0), 0.0f, false)"), 2)
        for file in ("ddgi_far.hlsli", "ssprobes_cache.cs.hlsl"):
            other = (SHADERS / file).read_text(encoding="utf-8")
            self.assertNotIn("DdgiSurfaceConfidence(", other)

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

    def test_live_cascade_uses_continuous_far_history(self):
        renderer = (SHADERS.parent / "src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        fit = renderer.split("void WorldRenderer::UpdateDdgiCascades(", 1)[1].split(
            "const float spacings[", 1)[0]
        # The numerical tests in ddgi_bake_page_tests.cpp only exercise the helpers.
        self.assertIn("smvk::ddgi::UpdateFarDistance(m_ddgiFar, wantFar)", fit)
        self.assertIn("smvk::ddgi::CoarseSpacing(m_ddgiFar, m_ddgiFineSpacing)", fit)
        self.assertNotIn("std::ceil", fit)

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

    def test_default_live_ddgi_excludes_competing_sources(self):
        header = (SHADERS.parent / "include/Engine/Renderer/WorldRenderer.h").read_text(
            encoding="utf-8"
        )
        renderer = (SHADERS.parent / "src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        self.assertIn("int giMode = static_cast<int>(AmbientMode::Ddgi)", header)
        self.assertIn("AmbientMode m_ambientMode = AmbientMode::Ddgi", header)
        for selector in ("ProbesWanted", "LmWanted"):
            body = header.split(f"bool {selector}() const", 1)[1].split("}", 1)[0]
            self.assertNotIn("AmbientMode::Ddgi", body)
            self.assertIn("AmbientMode::All", body)
        for selector in ("GiVolumesActive", "RegActive"):
            body = header.split(f"bool {selector}() const", 1)[1].split("}", 1)[0]
            self.assertIn("ProbesWanted()", body)
        self.assertIn(
            "m_ambientMode != AmbientMode::Ddgi && m_ambientMode != AmbientMode::DdgiBaked",
            renderer,
        )
        # The SSGI diffuse gbuffer leg stays off in all DDGI modes (live, baked
        # and hybrid). Extract the declaration so the check survives clang-format
        # line-wrapping.
        ssgi = renderer.split("const bool ssgiDiffuseWantsGbuffer", 1)[1].split(";", 1)[0]
        self.assertIn("AmbientMode::Ddgi", ssgi)
        self.assertIn("AmbientMode::DdgiBaked", ssgi)
        self.assertIn("AmbientMode::DdgiHybrid", ssgi)
        self.assertIn("case AmbientMode::DdgiBaked:", header)

    def test_live_ddgi_cannot_publish_pages_on_a_transient_trace_miss(self):
        renderer = (SHADERS.parent / "src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        upload = renderer.split("void WorldRenderer::UploadDdgiParams(", 1)[1].split("\n}", 1)[0]
        gate = upload.split("const bool usePages =", 1)[1].split(";", 1)[0]
        for condition in ("AmbientMode::All", "AmbientMode::DdgiBaked", "AmbientMode::DdgiHybrid",
                          "ddgiBakedOnly", "ViewMode::DdgiBakedIrradiance",
                          "ViewMode::DdgiBakedOnly", "!m_context->SupportsRayQueries()"):
            self.assertIn(condition, gate)
        self.assertNotIn("dynamicReady", gate)
        # Live Ddgi must NOT gate pages; only DdgiBaked/DdgiHybrid do.
        # "AmbientMode::Ddgi" only ever appears here as a prefix of those, so a
        # newline-boundary check keeps the standalone live-DDGI term out.
        self.assertNotIn("AmbientMode::Ddgi\n", gate)
        self.assertIn("if (usePages && DdgiRequested() && BakedDdgiAvailable())", upload)

    def test_cascade_debug_retains_ambient_weight(self):
        sample = (SHADERS / "ddgi_sample.hlsli").read_text(encoding="utf-8")
        lit = (SHADERS / "default_lit_body.hlsli").read_text(encoding="utf-8")
        self.assertIn("DdgiCascadeDebugColor(cascades, strength)", lit)
        color = sample.split("float3 DdgiCascadeDebugColor(", 1)[1].split("}", 1)[0]
        self.assertIn("strength * (d.fineW + d.coarseW + d.bakedW)", color)
        self.assertIn("strength * probes + (1.0f - coverage) * fallback", color)
        self.assertNotIn("/ wSum", color)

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
        # Automatic GI still blends the live grid into available pages.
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
        self.assertIn("ddgiParams.bakedPageCount != 0u || ddgiParams.farMask != 0u) && dynamicWeight < 1.0f", lit)
        self.assertIn("const float coverage = page.valid > 0.0f ? 1.0f : live;", lit)
        self.assertNotIn("bakedNearInvExtent", sample)
        upload = renderer.split("void WorldRenderer::UploadDdgiParams(", 1)[1].split("\n}", 1)[0]
        self.assertIn("CurrentSolarPair()", upload)
        self.assertIn("PackDdgiKeys(pair, m_clockLighting", upload)
        self.assertIn("12u - keys.x", sample)
        self.assertIn("12u - keys.y", sample)
        self.assertIn("float(params.bakedKeys >> 16u) / 65536.0f", sample)
        self.assertIn("lerp(value.rgb, lerp(a, b, keyWeight), oppositeWeight)", sample)
        for key in ("x", "y"):
            self.assertIn(f"desc.irradiance[slot].address.Get().values[oppositeOffsets.{key} + index]", sample)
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
        trace = (SHADERS / "ddgi_trace_shared.hlsli").read_text(encoding="utf-8")
        trace = trace.split("DdgiRay TraceProbePath(", 1)[1]
        self.assertIn("depth <= bounces", trace)
        ddgi = (SHADERS / "ddgi_trace.cs.hlsl").read_text(encoding="utf-8")
        self.assertIn("sp.maxDistance, seed, sp.bounces", ddgi)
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

    def test_trace_and_blend_share_world_phase_mask(self):
        volume = (SHADERS.parent / "include/Engine/Rendergraph/ddgi.h").read_text(encoding="utf-8")
        self.assertIn("TracePhaseMask(updateIndex, scroll, grid.dims, grid.traceAll != 0)", volume)
        self.assertEqual(volume.count("tracePhaseMask,"), 2)
        for name in ("ddgi_trace.cs.hlsl", "ddgi_blend.cs.hlsl"):
            shader = (SHADERS / name).read_text(encoding="utf-8")
            self.assertIn("!DdgiProbeTraced(probe, sp.tracePhaseMask)", shader)
        common = (SHADERS / "ddgi_common.hlsli").read_text(encoding="utf-8")
        self.assertIn("tracePhaseMask & (1u << (probe % DDGI_TRACE_SUBSET))", common)

    def test_ddgi_local_visibility_near_a_ceiling(self):
        # The very same probe must still see distant sky for irradiance.
        # Only the distances accumulated by the blend pass are local.
        blend = (SHADERS / "ddgi_blend.cs.hlsl").read_text(encoding="utf-8")
        sample = (SHADERS / "ddgi_sample.hlsli").read_text(encoding="utf-8")
        passes = (SHADERS.parent / "include/Engine/Rendergraph/ddgi.h").read_text(encoding="utf-8")
        self.assertIn("clamp(ray.distance, 0.0f, sp.visibilityRange)", blend)
        self.assertIn("pow(saturate(dot(distDir, ray.direction)), 48.0f)", blend)
        self.assertEqual(passes.count("VisibilityRange(grid)"), 1)
        self.assertIn("min(0.08f * fineSpacing, 0.12f)", sample)
        self.assertEqual(sample.count("DdgiLiveReceiver(worldPos, cameraPos, dFine.spacing)"), 2)
        self.assertNotIn("params.slot, worldPos, geomN", sample)
        # Dispatch. The 39 m fine plane meets an interior wall 1 cm
        # below the ceiling. At this edge a zero-weight row left only
        # embedded probes, so the reader switched to the coarse grid.
        eye = (-3394.694, 37.05, 9996.098)
        for y in (38.999, 39.0, 39.01):
            pos = (-3392.63, y, 9990.51)
            distance = math.dist(pos, eye)
            step = min(0.08 * 1.5, 0.12) / max(distance, 1)
            biased_y = y + step * (eye[1] - y)
            self.assertGreater((39 - biased_y) / 1.5, .01)
            self.assertLessEqual(distance * step, .120001)

    def test_reset_and_scroll_contract(self):
        blend = (SHADERS / "ddgi_blend.cs.hlsl").read_text(encoding="utf-8")
        self.assertNotIn("seedDist", blend)
        self.assertNotIn("seedIrr", blend)
        self.assertIn("if (carry && sp.reset == 0u)", blend)


if __name__ == "__main__":
    unittest.main()
