"""Cross-check app view coverage and the CPU / shader view IDs without a GPU."""
from pathlib import Path
import re
import unittest

ROOT = Path(__file__).resolve().parents[1]
HEADER = (ROOT / "engine/include/Engine/Renderer/WorldRenderer.h").read_text(encoding="utf-8")
SHADERS = ROOT / "engine/shaders"
UI = (ROOT / "app/src/RenderSettingsUi.cpp").read_text(encoding="utf-8")
VIEWS = dict(re.findall(r"^    (\w+) = (\d+)", HEADER.split("enum class ViewMode : int {")[1]
                        .split("};", 1)[0], re.M))


class DebugViewTests(unittest.TestCase):
    def test_selectable_views_have_hints(self):
        combo = UI.split("kComboViews[] = {")[1].split("};", 1)[0]
        selectable = re.findall(r"ViewMode::(\w+)", combo)
        # SSR contribution has a separate push layout and remains env-only.
        self.assertCountEqual(set(VIEWS) - {"SsrContribution"}, selectable)
        hint = UI.split("void WorldRenderer::DrawDebugViewHint()")[1].split("\n}", 1)[0]
        self.assertEqual(set(VIEWS) - {"Lit"}, set(re.findall(r"case ViewMode::(\w+):", hint)))

    def test_dedicated_surface_ids(self):
        shader = (SHADERS / "surface_debug.hlsli").read_text(encoding="utf-8")
        ids = re.findall(r"static const uint VIEW_(\w+) = (\d+)u;", shader)
        self.assertTrue(ids)
        for name, value in ids:
            with self.subTest(view=name):
                self.assertEqual(VIEWS[name.title().replace("_", "")], value)

    def test_rt_world_is_independent_of_contact_view(self):
        self.assertIn("RayWorld", VIEWS)
        self.assertNotEqual(VIEWS["RayWorld"], VIEWS["ContactShadows"])
        inspection = HEADER.split("void SetRayInspection(", 1)[1].split("\n    }", 1)[0]
        self.assertIn("SetDebugView(ViewMode::RayWorld)", inspection)
        self.assertNotIn("m_rayTracedSunShadowsEnabled", inspection)
        self.assertNotIn('Checkbox("RT world', UI)

    def test_main_records_the_prepared_view(self):
        renderer = (ROOT / "engine/src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        main = renderer.split("void WorldRenderer::RecordMain(", 1)[1].split("\n}", 1)[0]
        # The settings panel runs between graph construction and recording.
        # Reading the new live mode here can select an unbuilt palette PSO.
        for field in ("debugView", "meshletMode", "wireframe"):
            self.assertIn("f." + field, main)
        for setting in ("m_debugView", "m_debugMeshletMode", "m_wireframe"):
            self.assertNotIn("self->" + setting, main)

    def test_placement_meshlets_preserve_alpha(self):
        fragment = (SHADERS / "placement_surface.frag.hlsl").read_text(encoding="utf-8")
        self.assertLess(fragment.index("PlacementCrownCovered"), fragment.index("VIEW_MESHLETS"))
        for stage in ("placement_instanced.mesh.hlsl", "placement_card.mesh.hlsl"):
            shader = (SHADERS / stage).read_text(encoding="utf-8")
            self.assertIn("PlacementMeshletColor(", shader)
        terrain = (SHADERS / "terrain.frag.hlsl").read_text(encoding="utf-8")
        self.assertLess(terrain.index("TerrainGroundSurface(IN, uv)"), terrain.index("VIEW_MESHLETS"))

    def test_palette_is_shared(self):
        for stage in ("gpu_scene_raster.vert.hlsl", "gpu_scene_meshlet.mesh.hlsl"):
            shader = (SHADERS / stage).read_text(encoding="utf-8")
            self.assertIn('#include "gpu_scene_palette.hlsli"', shader)
            for palette in ("LodPaletteColor", "PsoBinColor"):
                self.assertIn(palette + "(", shader)
