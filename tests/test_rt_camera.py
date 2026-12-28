# SPDX-License-Identifier: MIT
"""CPU checks for the RT camera's single-channel transport and hit semantics."""
from pathlib import Path
import math
import struct
import unittest

ROOT = Path(__file__).resolve().parents[1]


class RayCamera(unittest.TestCase):
    def test_numeric_rgb24_survives_r32(self):
        for i in range(256):
            rgb = (i, 255 - i, i ^ 127)
            bits = sum(c << (8 * j) for j, c in enumerate(rgb))
            stored, = struct.unpack("f", struct.pack("f", bits))
            self.assertEqual(tuple((int(stored) >> k) & 255 for k in (0, 8, 16)), rgb)
        for i in range(1025):
            linear = i / 1024
            decoded = (round(math.sqrt(linear) * 255) / 255) ** 2
            self.assertLessEqual(abs(linear - decoded), 1 / 255)

    def test_shared_hit_path(self):
        shaders = ROOT / "engine/shaders"
        ray = (shaders / "raytraced_sun_shadow.cs.hlsl").read_text(encoding="utf-8")
        for token in ('#include "ddgi_trace_shared.hlsli"', "hit.CommittedInstanceIndex()",
                      "sp.rayMaterials.Get().items[id]", "RayHitMaterial(mat, baseColor, metallic)",
                      "TraceProbePath(frame, sp.rayMaterials, sp.positions, sp.indices",
                      "baseColor * (1.0f - metallic)", "mat.pbr.y", "mat.albedoEmissive.w"):
            self.assertIn(token, ray)
        tonemap = (shaders / "tonemap.frag.hlsl").read_text(encoding="utf-8")
        camera = tonemap.split("tp.debugView == 7u", 1)[1].split("return OUT;", 1)[0]
        self.assertIn("tp.pointSamplerIndex", camera)
        self.assertIn("encoded * encoded", camera)
        renderer = (ROOT / "engine/src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        self.assertIn("frameData.contactShadowIndex = !RayCamera()", renderer)
        self.assertIn("camera.rayMaterials = m_context->RayTracingMaterialAddress()", renderer)
