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
        self.assertCountEqual(VIEWS.keys(), selectable)
        hint = UI.split("void WorldRenderer::DrawDebugViewHint()")[1].split("\n}", 1)[0]
        self.assertEqual(set(VIEWS) - {"Lit"}, set(re.findall(r"case ViewMode::(\w+):", hint)))

    def test_menu_uses_active_source_and_reports_disabled_reason(self):
        renderer = (ROOT / "engine/src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        gate = renderer.split("WorldRenderer::DebugViewUnavailable(", 1)[1].split("\n}", 1)[0]
        for field in ("m_ssgiDiffuseEnabled", "m_ssrEnabled", "m_contactShadowsEnabled",
                      "m_passes.motionVectors", "HasNearbyBakedDdgi()", "DdgiRequested()",
                      "ProbeEntryCount()", "m_lmLoaded", "m_passes.proceduralPlacement",
                      "m_viewportResources.ssr.gbuffer.Valid()", "msaa"):
            self.assertIn(field, gate)
        # Inspection programs load on first use. Checking their handle would
        # disable every DDGI option before the first selection.
        self.assertNotIn("m_ddgiInspectProgram", gate)
        selector = UI.split("const auto selectView =", 1)[1].split("const auto drawDiagnostics", 1)[0]
        for token in ("DebugViewUnavailable(mode)", "BeginDisabled(reason != nullptr)",
                      "ImGuiHoveredFlags_AllowWhenDisabled", "SetDebugView(mode)"):
            self.assertIn(token, selector)
        self.assertIn("selectView(viewNames[i], kComboViews[i])", UI)
        self.assertIn("const auto& viewButton = selectView", UI)

    def test_forward_plus_reads_only_the_surface_list(self):
        renderer = (ROOT / "engine/src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        tonemap = (ROOT / "engine/include/Engine/Rendergraph/tonemap.h").read_text(encoding="utf-8")
        shader = (SHADERS / "tonemap.frag.hlsl").read_text(encoding="utf-8")
        for view, alias in (("LightCost", "light_cost"), ("ForwardPlusTiles", "light_tiles")):
            self.assertIn(f'dv == "{alias}"', renderer)
            self.assertIn(f"ViewMode::{view}", HEADER.split("bool IsForwardPlusView(", 1)[1].split("}", 1)[0])
        for name in ("tileCounts", "tileIndices", "tileLights"):
            self.assertIn(f"pass.AddBufferHint(overrideDesc.{name}", tonemap)
        self.assertIn("counts[row] & 65535u", shader)
        self.assertIn("slots + MAX_FP_PROBE_TILE_SLOTS", shader)
        self.assertIn("FpTileLightSlots(tp.tileCapacity)", shader)
        self.assertIn("light.outerAngle", shader)

    def test_probe_filter_uses_exact_finite_first_hit_guide(self):
        import struct
        trace = (SHADERS / "raytraced_sun_shadow.cs.hlsl").read_text(encoding="utf-8")
        shader = (SHADERS / "tonemap.frag.hlsl").read_text(encoding="utf-8")
        self.assertIn("path.distance", trace)
        self.assertIn("asfloat((guide << 24u)", trace)
        self.assertIn("asuint(textures[id].Load", shader)
        self.assertIn("tp.debugView == 8u || depth == 126u", shader)
        for guide in [*range(2, 123), 126]:
            for rgb in (0, 0x7fffff, 0x800000, 0xffffff):
                packed = guide << 24 | rgb
                self.assertIn((packed >> 23) & 255, range(1, 255))
                value, = struct.unpack("<f", struct.pack("<I", packed))
                bits, = struct.unpack("<I", struct.pack("<f", value))
                self.assertEqual((bits >> 24, bits & 0xffffff), (guide, rgb))

    def test_ssr_signed_view_uses_ordinary_compose(self):
        renderer = (ROOT / "engine/src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        self.assertNotIn("ssrContributionDebugProgram", renderer)
        self.assertIn("ViewMode::SsrContribution", HEADER.split("bool UsesLitScene(", 1)[1].split("}", 1)[0])
        self.assertIn("ViewMode::SsrContribution", renderer.split("const bool ssrOn =", 1)[1].split(";", 1)[0])
        shader = (SHADERS / "ssr_compose.frag.hlsl").read_text(encoding="utf-8")
        self.assertIn("frame.surfaceDebugView == " + VIEWS["SsrContribution"] + "u", shader)
        self.assertIn("showDelta ? 0.f : base", shader)
        self.assertLess(shader.index("lerp(base, outColor, vignette)"), shader.index("dot(outColor - base"))

    def test_procedural_inspection_uses_resolved_surface(self):
        ordered = ["Health", "BaseColor", "Diffuse", "Roughness", "Metallic", "F0"]
        self.assertEqual([int(VIEWS["Pbr" + k]) for k in ordered], list(range(21, 27)))
        for file in ("placement_surface.frag.hlsl", "terrain.frag.hlsl"):
            shader = (SHADERS / file).read_text(encoding="utf-8")
            self.assertIn("DebugResolvedMaterial(", shader)
            for view in ("VIEW_LODS", "VIEW_CASCADES", "VIEW_CONTACT_SHADOWS"):
                self.assertIn(view, shader)
        self.assertIn("VIEW_LODS", (SHADERS / "terrain_grid.hlsli").read_text(encoding="utf-8"))
        self.assertIn("PbrReadout(ValidatePbrMaterial(e)", (SHADERS / "surface_debug.hlsli").read_text(encoding="utf-8"))

    def test_ao_prepass_uses_each_mip_descriptor_after_resize(self):
        shader = (SHADERS / "cortao_prepass.cs.hlsl").read_text(encoding="utf-8")
        self.assertIn("uint4 packedMipIndices[2]", shader)
        self.assertIn("sp.packedMipIndices[uint(mip) >> 2u][uint(mip) & 3u]", shader)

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
        for field in ("debugView", "meshletMode", "wireframe", "rayRaster", "rayRasterLayers",
                      "rayHullOpacity"):
            self.assertIn("f." + field, main)
        for setting in ("m_debugView", "m_debugMeshletMode", "m_wireframe", "m_rayCameraMode",
                        "m_rayRasterLayers", "m_rayHullOpacity"):
            self.assertNotIn("self->" + setting, main)

    def test_raster_inspection_does_not_request_camera_rays(self):
        self.assertIn("int m_rayCameraMode = kRayRaster", HEADER)
        camera = HEADER.split("bool RayCamera() const", 1)[1].split("}", 1)[0]
        self.assertIn("m_rayCameraMode != kRayRaster", camera)
        modes = UI.split("if (m_debugView == ViewMode::RayWorld) {", 1)[1].split(
            'ImGui::Combo("RT inspection"', 1)[0]
        raster_id = int(re.search(r"kRayRaster = (\d+)", HEADER).group(1))
        self.assertEqual(re.findall(r'"([^"]+)"', modes)[raster_id], "Raster proxies + textures")
        for layer in ("Ground", "Lower", "Upper"):
            self.assertIn(f'CheckboxFlags("{layer}", &m_rayRasterLayers, kRay{layer})', UI)

    def test_terrain_only_uses_the_current_class_mask_for_all_consumers(self):
        task = (SHADERS / "gpu_scene_meshlet.task.hlsl").read_text(encoding="utf-8")
        renderer = (ROOT / "engine/src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        # The append backend shares one window across classes. A wrong-class
        # zero must never race the owning class on a terrain-only submission.
        owner = task.index("group.rasterClass==pc.rasterClass")
        mask = task.index("const bool writeMask=valid && temporal")
        self.assertLess(owner, mask)
        self.assertLess(mask, task.index("work=pc.work.Get()"))
        self.assertIn("if (writeMask && lane==0u)", task)
        self.assertIn("motionFrame.sceneTaskTemporalActive = taskMasksActive", renderer)
        self.assertIn("const bool sceneTaskTemporalActive = taskMasksActive", renderer)
        self.assertIn('TreeNode("Visibility and occlusion")', UI)
        self.assertIn('Checkbox("Water mirror Hi-Z"', UI)

    def test_freeze_holds_selection_without_live_depth(self):
        renderer = (ROOT / "engine/src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        self.assertIn("Freeze culling (Ctrl+F)", UI)
        self.assertIn("m_freezeCullingView = !m_freezeCullingView", UI)
        self.assertIn("cullingFrozen ? m_frozenEye", renderer)
        self.assertIn("cullingFrozen ? m_frozenRelativeViewProj", renderer)
        self.assertNotIn("const bool hizOcclusion = !cullingFrozen", renderer)
        self.assertIn("holdCulling ? m_frozenHizFlight : fb.frameIndex", renderer)
        self.assertIn("!holdCulling && (taskTemporalActive || gpuTemporalReady)", renderer)
        self.assertIn("if (holdCulling)\n            return;", renderer.split(
            "auto appendHizPasses =", 1)[1].split("};", 1)[0])
        self.assertIn("holdCulling ? m_frozenTerrainValid : prepareHiz()", renderer)
        self.assertIn("cullingFrozen ? snapshot : tour::Hiz", renderer)
        self.assertIn("if (info && !holdCulling)", renderer)
        # Reused graph slots must never alias HzbPush and GfxHizFrame.
        self.assertRegex(renderer, r'appendPrivateHiz\([^;]*"TerrainHizSnapshot"')
        self.assertNotRegex(renderer, r'appendPrivateHiz\([^;]*"TerrainHiz"')
        self.assertIn("m_rendergraph->FreeBuffer(m_frozenTerrainHiz.logical)", renderer)
        self.assertIn("m_renderViews.AllocateMainView(m_frozenViewProj", renderer)
        self.assertIn("mainFrame.mainRenderView = cullViewIndex", renderer)
        self.assertIn("frame.pc.mainRenderView = cullViewIndex", renderer)

    def test_freeze_keeps_live_projection_out_of_occlusion_only(self):
        renderer = (ROOT / "engine/src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        task = (SHADERS / "gpu_scene_meshlet.task.hlsl").read_text(encoding="utf-8")
        frozen = (SHADERS / "gpu_scene_meshlet_frozen.task.hlsl").read_text(encoding="utf-8")
        self.assertIn("#define GPU_SCENE_FROZEN_SELECTION", frozen)
        self.assertIn('#include "gpu_scene_meshlet.task.hlsl"', frozen)
        self.assertIn("#else\n#define GS_SELECTION_VIEW pc.rasterView", task)
        self.assertIn("#define GS_SELECTION_VIEW pc.params.Get().rasterView", task)
        self.assertEqual(task.count("rv = GS_SELECTION_VIEW.Get();"), 2)
        self.assertIn("inputs.rasterView = selectionViewAddress();", renderer)
        self.assertIn("taskPlan.graphics.prefix.rasterView = liveRasterView;", renderer)
        self.assertIn("!holdCulling && temporalTaskPlan.previousValid", renderer)
        self.assertIn("!holdCulling && temporal.previousValid", renderer)
        self.assertIn("scatterParams.rasterView = selectionViewAddress()", renderer)

    def test_irradiance_inspection_is_material_independent(self):
        renderer = (ROOT / "engine/src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        inspect = (SHADERS / "ddgi_inspect.frag.hlsl").read_text(encoding="utf-8")
        compose = (SHADERS / "ssgi_diffuse_compose.frag.hlsl").read_text(encoding="utf-8")
        for mode in ("DdgiClay", "DdgiCascades", "DdgiBakedIrradiance"):
            self.assertIn("inspect.view == " + VIEWS[mode] + "u", inspect)
        self.assertIn("fc.depthView, fc.gbufferView", renderer)
        self.assertIn("vol.AddMainReadHints(pass, m_ddgiWriteSlot ^ 1u)", renderer)
        self.assertIn("frame.cameraOriginHigh.xyz + (relative + frame.cameraOriginLow.xyz)", inspect)
        surface = (SHADERS / "ddgi_surface.hlsli").read_text(encoding="utf-8")
        self.assertIn("DdgiSurfaceField(p, frame.cameraPos, world, n, n, inspect.view == 37u)", inspect)
        self.assertIn("bakedOnly ? 0.f : DdgiOuterWeight", surface)
        self.assertIn("DdgiSampleBakedPages", surface)
        self.assertIn("DdgiSampleIrradiance", surface)
        self.assertIn("inspectSsgi && m_passes.ssgiDiffuse", renderer)
        self.assertIn("case ViewMode::SsgiClay:\n        return 6;", HEADER)
        self.assertIn("cp.debugView == 6u", compose)
        self.assertIn("conf * saturate(cp.intensity) * layer", compose)
        self.assertIn("case ViewMode::Clay:\n        return DebugFs::Clay;", HEADER)
        self.assertIn("textured && rt.canopy && !procWire && procDbg.has_value()", renderer)
        self.assertIn("VIEW_CLAY", (SHADERS / "placement_surface.frag.hlsl").read_text(encoding="utf-8"))
        self.assertIn("Clay exposure (EV)", UI)

    def test_quality_fog_controls_select_one_mode(self):
        quality = UI.split('BeginTabItem("Quality")', 1)[1].split("BeginTabItem(", 1)[0]
        self.assertIn('{"Off", "Analytic", "On (volumetric)"}', quality)
        self.assertIn("m_passes.volumetric ? 3 : 2", quality)
        self.assertIn("se.fogQuality = fog", quality)
        self.assertIn("m_volumetricEnabled = fog == 2", quality)
        self.assertEqual(len(re.findall(r'Combo\(\s*"Fog mode"', UI)), 1)

    def test_topic_diagnostics_share_live_controls(self):
        topics = UI.split("const auto drawDiagnostics =", 1)[1].split('BeginTabItem("Quality")', 1)[0]
        self.assertIn('ImGui::CollapsingHeader("Debug")', UI)
        self.assertIn("drawDiagnostics(section, true)", UI)
        self.assertIn("drawDiagnostics(i, false)", UI)
        for i, control in enumerate(("ClippingShadows", "DdgiClay", "m_cubemapDebug",
                                     "m_godraysDebug", "ContactShadows", "m_terrainHfShadow",
                                     "m_wireframe", "m_motionDebugScale")):
            group = topics.split(f"case {i}:", 1)[1].split("break;", 1)[0]
            self.assertIn(control, group)
        self.assertNotIn('Checkbox("River ribbons"', UI)

    def test_wireframe_keeps_gpu_submission_and_replays_terrain(self):
        renderer = (ROOT / "engine/src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        terrain = (ROOT / "engine/src/Rendergraph/terrain.cpp").read_text(encoding="utf-8")
        gate = renderer.split("const bool gpuSceneRasterMode =", 1)[1].split(";", 1)[0]
        self.assertNotIn("!m_wireframe", gate)
        for path in ("program", "sceneIndexedLit", "sceneMaskedProgram", "projectProgram"):
            self.assertTrue(re.search(r"BindRenderPipeline\(\s*gpuProgram\(" + path + r"\)", renderer), path)
        self.assertIn("!f.wireframe && cls >= 2u", renderer)
        self.assertIn("wire ? depth : geometry.GroundDepth", terrain)
        for path in ("shader", "blades", "waterProgram"):
            self.assertIn(f"surface({path})", terrain)

    def test_quality_sections_and_lighting_controls(self):
        quality, world = UI.split('BeginTabItem("Quality")', 1)[1].split('BeginTabItem("World")', 1)
        world, debug = world.split('BeginTabItem("Procedurals")', 1)[0], world.split('BeginTabItem("Debug")', 1)[1]
        for field in ("m_volumetricSteps", "m_fogSunShadowMode", "m_godraysEnabled",
                      "m_volumetricDensity", "se.fogColor"):
            self.assertIn(field, quality)
            self.assertNotIn(field, world)
        self.assertIn('Checkbox("Screen-space GI (SSGI)", &ssgi)', quality)
        self.assertIn("m_passes.ssgiDiffuse && !msaa", quality)
        self.assertIn("m_ambientMode = AmbientMode::SkyIbl", quality)
        self.assertIn("m_cubemapResidents.size()", quality)
        self.assertIn("row.influenceRadius + row.fadeRadius", quality)
        self.assertNotIn("TLAS / BLAS inspector", quality)
        self.assertIn("TLAS / BLAS inspector", debug)

    def test_clay_keeps_transparent_glazing_and_layered_coverage(self):
        clay = (SHADERS / "default_clay.frag.hlsl").read_text(encoding="utf-8")
        self.assertIn("TM_LayeredCoverageAlpha(IN.meshMaterial, IN.color, IN.uv)", clay)
        self.assertIn("TM_CoverageKeep(baseAlpha,", clay)
        self.assertIn("alphaModeF == 2.0f && !ditheredTransp", clay)
        self.assertIn("blended ? baseAlpha : 1.0f", clay)

    def test_clay_uses_shadowed_local_light_only_for_full_shading(self):
        for name in ("default_clay", "terrain", "placement_surface"):
            shader = (SHADERS / f"{name}.frag.hlsl").read_text(encoding="utf-8")
            self.assertEqual(shader.count("LocalDiffuseIrradiance("), 1)
            self.assertIn("DdgiSurfaceDiffuse(", shader)
        clay = (SHADERS / "default_clay.frag.hlsl").read_text(encoding="utf-8")
        self.assertIn("n, 0.f, IN.lightLayerMask)", clay)
        self.assertIn("sunLight + lamps", clay)
        local = (SHADERS / "local_lighting.hlsli").read_text(encoding="utf-8")
        self.assertIn("pl.layerMask & receiverMask", local)
        self.assertIn("DsLoadVisibility(", local)
        probe = (SHADERS / "ddgi_inspect.frag.hlsl").read_text(encoding="utf-8")
        self.assertNotIn("LocalDiffuseIrradiance(", probe)

    def test_cubemap_debug_reports_local_coverage(self):
        env = (SHADERS / "environment.hlsli").read_text(encoding="utf-8")
        # A camera blend and the global fallback both cover the entire
        # screen. Neither can prove a local hit at the shaded position.
        self.assertIn("cubeDbg != 2u && frame.probePremixIndex", env)
        weight = env.index("bestWeight = max(bestWeight, weight)")
        heat = env.index("covered = bestWeight > 0.f", weight)
        fallback = env.index("if (!foundProbe && useBaked && frame.cubemapIndex")
        self.assertLess(heat, fallback)
        for shader, cutout in (("terrain.frag.hlsl", "TerrainScatterSurface(IN)"),
                               ("placement_surface.frag.hlsl", "PlacementCrownCovered(")):
            body = (SHADERS / shader).read_text(encoding="utf-8")
            self.assertLess(body.index(cutout), body.index("ProbeFieldDebug("))
            self.assertLess(body.index("ProbeFieldDebug("), body.index("LocalDiffuseIrradiance("))
        lit = (SHADERS / "default_lit_body.hlsli").read_text(encoding="utf-8")
        isolated = lit.split("rawEnvSpec = EvaluateSpecularEnv(", 1)[1].split(
            "envSpec = rawEnvSpec * occlusion", 1)[0]
        for token in ("frame.cubemapDebug", "OUT.outAoTerm", "OUT.outEnvSpec", "return OUT"):
            self.assertIn(token, isolated)
        self.assertIn("Strongest local probe", UI)

    def test_placement_meshlets_preserve_alpha(self):
        fragment = (SHADERS / "placement_surface.frag.hlsl").read_text(encoding="utf-8")
        self.assertLess(fragment.index("PlacementCrownCovered"), fragment.index("VIEW_MESHLETS"))
        for stage in ("placement_instanced.mesh.hlsl", "placement_card.mesh.hlsl"):
            shader = (SHADERS / stage).read_text(encoding="utf-8")
            self.assertIn("PlacementMeshletColor(", shader)
        terrain = (SHADERS / "terrain.frag.hlsl").read_text(encoding="utf-8")
        self.assertLess(terrain.index("TerrainGroundSurface(IN, uv)"), terrain.index("VIEW_MESHLETS"))

    def test_meshlet_palette_has_stable_camera_and_sky(self):
        renderer = (ROOT / "engine/src/Renderer/WorldRenderer.cpp").read_text(encoding="utf-8")
        gate = HEADER.split("bool SmaaT2xActive() const", 1)[1].split("}", 1)[0]
        self.assertIn("m_debugView != ViewMode::Meshlets", gate)
        self.assertIn("!m_wireframe", gate)
        self.assertIn("if (SmaaT2xActive())", renderer)
        self.assertIn("SmaaBeginFrame(m_smaaT2x, SmaaT2xActive())", renderer)
        self.assertIn("const bool smaaT2x = SmaaT2xActive();", renderer)
        self.assertIn("UsesSceneExposure(f.debugView) && self->m_passes.skydome", renderer)
        self.assertIn("clearRgb(!UsesSceneExposure(m_debugView)", renderer)

    def test_palette_is_shared(self):
        for stage in ("gpu_scene_raster.vert.hlsl", "gpu_scene_meshlet.mesh.hlsl"):
            shader = (SHADERS / stage).read_text(encoding="utf-8")
            self.assertIn('#include "gpu_scene_palette.hlsli"', shader)
            for palette in ("LodPaletteColor", "PsoBinColor"):
                self.assertIn(palette + "(", shader)
