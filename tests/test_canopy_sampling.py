# Copyright (c) 2026 Samuel Martin
# SPDX-License-Identifier: MIT
"""GPU-free checks for the evergreen cutout atlas and its rendering passes."""
from pathlib import Path
import math
import re
import unittest


ROOT = Path(__file__).resolve().parents[1]
SHADERS = ROOT / "engine/shaders"
CANOPY = (SHADERS / "placement_canopy.hlsli").read_text(encoding="utf-8")


class CanopySampling(unittest.TestCase):
    def test_corrected_mips_and_cell_gutters(self):
        # A trilinear tap can read the next coarser mip. At a 0.6% UV
        # inset, an unbounded 8x8 tap still pulls in 45.2% opaque bark,
        # above the 0.41 cutoff even on an entirely transparent border.
        self.assertGreater(.5 - .006 * 8, .41)
        grid = re.search(r"grid = float2\((\d+)\.f, (\d+)\.f\)", CANOPY)
        atlas = (ROOT / "tools/island_trees.py").read_text(encoding="utf-8")
        self.assertIn(f'"Sprays": "{grid[1]}x{grid[2]}"', atlas)
        cap = float(re.search(r"limit = min\(([.0-9]+)f,", CANOPY)[1])
        for position in (.006, .015, .0625, .234, .5, .94, .994):
            margin = min(position, 1 - position)
            for lod in (0., 2.4, 5., 6.8, 7., 8.5, 9., 12.):
                footprint = 2 ** lod / 1024
                scale = min(1., min(cap, margin) / footprint)
                bias = math.log2(max(scale, 1 / 65536))
                last = math.ceil(lod + bias)
                self.assertLessEqual(last, 7)
                self.assertLessEqual(.5 * 2 ** last / 1024, margin)
                if footprint <= min(.125, margin):
                    self.assertEqual(scale, 1.)

    def test_only_tagged_needles_use_the_cap(self):
        # 0x80000000 selects solid canopy, 0xc0000000 selects impostors.
        self.assertIn("& 0xc0000000u) == 0x80000000u", CANOPY)
        self.assertIn("color.g < 2.f && cardOffset.x > .5f", CANOPY)
        self.assertIn("needles ? log2(max(scale, 1.f / 65536.f)) : 0.f", CANOPY)
        self.assertIn("if (CrownSolidDraw())", CANOPY)
        self.assertIn("tex.SampleBias(samplers[0], uv, sampling.bias)", CANOPY)

    def test_all_masks_use_the_same_footprint(self):
        for shader in ("placement_cutout", "gbuffer", "placement_surface"):
            with self.subTest(shader=shader):
                source = (SHADERS / f"{shader}.frag.hlsl").read_text(encoding="utf-8")
                self.assertLess(source.index("CrownSelect("), source.index("CrownMipBias("))
                self.assertLess(source.index("CrownMipBias("), source.index("SampleCrown("))
                self.assertLess(source.index("SampleCrown("), source.index("PlacementCrownCovered("))
                if shader == "gbuffer":
                    self.assertIn("SampleCrown(baseTex, IN.uv, sampling)", source)

    def test_corrected_grass_and_impostor_mips_do_not_read_adjacent_cells(self):
        bounds = (SHADERS / "foliage_atlas.hlsli").read_text(encoding="utf-8")
        self.assertIn("min(1.f, maxSpan * invSpan)", bounds)
        self.assertIn("clamp(span2 * invSpan, .5f / cellSize, .5f * maxSpan)", bounds)
        self.assertIn("min(uint(firstbitlow(cell)), uint(firstbithigh(cell)) - 2u)", CANOPY)
        # Half a texel of the coarser trilinear level must still land
        # inside the same cell. Include subpixel cards and the grass
        # atlas's 0.6% UV gutter.
        for cell in (*range(32, 257), 512):
            final = min((cell & -cell).bit_length() - 1, cell.bit_length() - 3)
            # The cooker stops correcting at a fractional or sub-4px
            # cell. A 96px capture therefore ends at 6px, not 4px.
            edge = cell
            while edge % 2 == 0 and edge >= 8:
                edge //= 2
            self.assertEqual(cell >> final, edge)
            limit = 1. / edge
            for lod in (-2., 0., .4, 1.99, 2.75, 4., 5.2, 6.7, 9.5, 14.):
                span = 2 ** lod / cell
                last = max(0, math.ceil(math.log2(cell * min(span, limit)) - 1e-10))
                self.assertGreaterEqual(cell / (2 ** last), 4.)
                self.assertEqual(cell % (1 << last), 0)
                for position in (0., .006, .09, .3, .5, .99, 1.):
                    inset = min(.5 * limit, max(.5 / cell, span))
                    p = min(1. - inset, max(position, inset))
                    self.assertLessEqual(.5 * (2 ** last) / cell, min(p, 1. - p) + 1e-12)

    def test_unadjusted_tail_would_erase_isolated_grass_tips(self):
        # A single opaque tip at the final corrected 4x4 level becomes
        # 1/4 opaque at 2x2. Even the brightest point then fails the
        # grass alpha test. Use a center-biased bilinear UV where the
        # original tip was above the cutout threshold.
        coverage = (SHADERS / "terrain_coverage.hlsli").read_text(encoding="utf-8")
        self.assertIn("BoundFoliageAtlas(grid.xx, float(width) / grid, .25f, uv, gradients)", coverage)
        limit = .25
        # The surviving texel is at (1,1), then (0,0) in the two
        # box-filtered levels. Sample a quarter texel off its centre.
        uv = 1.75 / 4.
        levels = ((1 - abs(4*uv - 1.5))**2,
                  .25 * (1 - abs(2*uv - .5))**2,
                  1 / 16.)

        def tap(footprint):
            level = min(2., math.log2(4 * footprint))
            i = min(int(level), 1)
            return levels[i] + (level - i) * (levels[i+1] - levels[i])

        for projected_height in (3., 2., 1., .5):
            footprint = 1 / projected_height
            self.assertLess(tap(footprint), .38)
            self.assertGreater(tap(min(limit, footprint)), .38)

    def test_per_pixel_captures_take_derivatives_before_selection(self):
        vert = (SHADERS / "placement_instanced.vert.hlsl").read_text(encoding="utf-8")
        varying = "nointerpolation float4 split : TEXCOORD10"
        self.assertIn(varying, vert)
        self.assertIn("13.f * float2(pages)", vert)
        for shader in ("placement_cutout", "gbuffer", "placement_surface"):
            source = (SHADERS / f"{shader}.frag.hlsl").read_text(encoding="utf-8")
            self.assertIn(varying, source)
            self.assertIn("sampling.gradients", source)
        choose = CANOPY[CANOPY.index("float2 CrownSelect"):CANOPY.index("bool CrownSolidDraw")]
        for uv in ("uv", "b", "c"):
            self.assertLess(choose.index(f"ddx({uv}), ddy({uv})"), choose.index("noise < split.x"))
        self.assertIn("floor(pixel)", choose)
        self.assertIn("BoundFoliageAtlas(split.zw, float(cell), maxSpan, uv, gradients)", choose)
        self.assertIn("tex.SampleGrad(samplers[0], uv, sampling.gradients.xy, sampling.gradients.zw)", CANOPY)

    def test_grass_dissolve_keeps_explicit_derivatives_in_all_passes(self):
        coverage = (SHADERS / "terrain_coverage.hlsli").read_text(encoding="utf-8")
        self.assertLess(coverage.index("ddx(uv)"), coverage.index("BoundFoliageAtlas("))
        after = coverage[coverage.index("BoundFoliageAtlas("):]
        self.assertLess(after.index("ClipScatter("), after.index("SampleGrad("))
        self.assertEqual(after.count("SampleGrad(samplers[0], uv, gradients.xy, gradients.zw)"), 3)
        self.assertNotIn(".Sample(", after)
        self.assertIn("ClipGrass(detail, pos.xy, crownArea.x, true)",
                      (SHADERS / "terrain_depth.frag.hlsl").read_text(encoding="utf-8"))
        self.assertIn("ClipGrass(IN.reliefSlope, IN.pos.xy, IN.crownArea.x)",
                      (SHADERS / "terrain_surface.hlsli").read_text(encoding="utf-8"))
