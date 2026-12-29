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
        self.assertIn("tex.SampleBias(samplers[0], uv, mipBias)", CANOPY)

    def test_all_masks_use_the_same_footprint(self):
        for shader in ("placement_cutout", "gbuffer", "placement_surface"):
            with self.subTest(shader=shader):
                source = (SHADERS / f"{shader}.frag.hlsl").read_text(encoding="utf-8")
                self.assertLess(source.index("CrownSelect("), source.index("CrownMipBias("))
                self.assertLess(source.index("CrownMipBias("), source.index("SampleCrown("))
                self.assertLess(source.index("SampleCrown("), source.index("PlacementCrownCovered("))
                if shader == "gbuffer":
                    self.assertIn("SampleCrown(baseTex, IN.uv, mipBias)", source)
