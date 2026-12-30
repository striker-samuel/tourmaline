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
        self.assertIn("hit.CommittedInstanceID()", ray)
        self.assertIn("source < sp.pad0", ray)
        self.assertIn("source < sp.steps", ray)
        self.assertIn("mul(frame.invProj,", ray)
        self.assertNotIn("mul(frame.invViewProj,", ray)
        tonemap = (shaders / "tonemap.frag.hlsl").read_text(encoding="utf-8")
        camera = tonemap.split("tp.debugView == 7u", 1)[1].split("return OUT;", 1)[0]
        self.assertIn("tp.pointSamplerIndex", camera)
        self.assertIn("CameraColor(uint(v))", camera)
        decoder = tonemap.split("float3 CameraColor(uint bits)", 1)[1].split("}", 1)[0]
        self.assertIn("bits & 255u", decoder)
        self.assertIn("(bits >> 8u) & 255u", decoder)
        self.assertIn("(bits >> 16u) & 255u", decoder)
        self.assertIn("/ 255.0f", decoder)
        self.assertIn("return c * c", decoder)
        probe = tonemap.split("float3 ProbeInspection(float2 uv)", 1)[1].split("return sum", 1)[0]
        self.assertIn("CameraColor(center)", probe)
        self.assertIn("CameraColor(tap)", probe)
        renderer = (ROOT / "engine/src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        self.assertIn("frameData.contactShadowIndex = !RayCamera()", renderer)
        self.assertIn("camera.rayMaterials = m_context->RayTracingMaterialAddress()", renderer)

    def test_only_editor_builds_placement_hulls(self):
        renderer = ROOT / "engine/src/Renderer"
        source = (renderer / "WorldRenderer.cpp").read_text(encoding="utf-8")
        upload = (renderer / "ray_hull_upload.inl").read_text(encoding="utf-8")
        self.assertIn("InstallPlacementHulls(ReadBakeBytes(path))", source)
        self.assertIn("ray_hulls::Decode(bytes, asset)", upload)
        for token in ("ray_hulls::Bake", "CollectPlaced(", "CollectCanopy(", "bake.Build(",
                      "ray_hulls::Ground(", "GroundBake", "ray_ground_bake.h", "ray_terrain.h"):
            self.assertNotIn(token, source + upload)
        editor = (ROOT / "editor/src/editor_hull_bake.cpp").read_text(encoding="utf-8")
        self.assertIn("job.bake.Build(", editor)
        self.assertIn("GroundBake grid", editor)
        cooker = (ROOT / "tools/pak_cooker/terrain_cook.cpp").read_text(encoding="utf-8")
        self.assertIn("rayGround.Finish(", cooker)
        self.assertIn("m_rayTracingInputs.ground == rayInputs.ground", source)
        self.assertNotIn("rt.active", editor)

    def test_procedural_color_supplies_four_debug_components(self):
        shaders = ROOT / "engine/shaders"
        for path in ("default_contact_debug.frag.hlsl", "placement_instanced.vert.hlsl",
                     "meshparticles_draw.vert.hlsl"):
            self.assertIn("[[vk::location(0)]] float4 color : COLOR0",
                          (shaders / path).read_text(encoding="utf-8"), path)
