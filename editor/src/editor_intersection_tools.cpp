// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_app.h"
#include "editor_controls.h"
#include <Engine/Geometry/cgal_intersection.h>
#include <Engine/Geometry/intersection_curves.h>
#include <Engine/Geometry/seam_gltf.h>
#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <imgui.h>

namespace editor {

// Offline, non-destructive tool. Writes ordinary source OBJ files to the
// project content directory; the existing import/cook pipeline owns them.
// Extracted curve state is transient so no .tour schema changes are needed.
void EditorApp::DrawIntersectionToolsWindow() {
    if (!m_showIntersectionToolsPanel)
        return;
    namespace geo = smvk::geometry;
    static char sourceA[1024] = "";
    static char sourceB[1024] = "";
    static char output[1024] = "seam_bake.gltf";
    static int mode = 0;    // terrain or mesh/mesh
    static int product = 0; // terrain ribbon or vertical skirt
    static int smoothPasses = 1;
    static float smoothStrength = .15f;
    static geo::BakeSettings settings;
    static geo::CurveSet curves;
    static geo::RibbonMesh geometry;
    static std::string status;
    static bool hasCurves = false;
    static uint32_t bakedGroup = UINT32_MAX;

    if (!controls::Start(
            "Intersection Curves / Seam Bake", &m_showIntersectionToolsPanel, 1020, 680, 422)) {
        return;
    }

    const char* modes[] = {"Mesh / painted terrain", "Mesh / mesh (CGAL)"};
    controls::Choice("Intersection backend", &mode, modes, 2);
    controls::Edit("Source mesh A (.obj)", sourceA, sizeof(sourceA));
    if (mode == 1)
        controls::Edit("Source mesh B (.obj)", sourceB, sizeof(sourceB));
    const uint32_t selectedGroup = TerrainGroupOf(m_selected);
    const uint32_t terrainGroup = (selectedGroup != UINT32_MAX) ? selectedGroup : m_worldMapGroup;
    const auto groupIt = m_terrainGroups.find(terrainGroup);
    const bool terrainReady = groupIt != m_terrainGroups.end() && !groupIt->second.deleted &&
                              groupIt->second.data.heights.valid();
    if (mode == 0) {
        if (terrainReady)
            controls::Note("Terrain group: %u (painted heightfield)", terrainGroup);
        else
            controls::Note("Select a terrain group/tile in the Outliner "
                           "or World Map before extracting.");
    }
    const char* products[] = {"Terrain-conforming blend ribbon", "Vertical skirt"};
    controls::Choice("Bake product", &product, products, 2);
    if (mode == 1 && product == 0)
        controls::Note("Mesh/mesh curves can produce a skirt; terrain "
                       "conforming ribbons require a terrain receiver.");
    controls::Float("Ribbon width (m)", &settings.width, .05f, .01f, 100.0f);
    controls::Float("Sample spacing (m)", &settings.step, .02f, .01f, 10.0f);
    controls::Float("Weld tolerance (m)", &settings.weldTolerance, .001f, .0001f, 1.0f);
    controls::Integer("Spline smoothing passes", &smoothPasses, 0, 4);
    controls::Float("Spline smoothing strength", &smoothStrength, .01f, 0.0f, .25f);
    if (product == 0)
        controls::Float("Terrain lift (m)", &settings.lift, .001f, 0.0f, .25f);
    if (product == 1)
        controls::Float("Skirt depth (m)", &settings.skirtDepth, .05f, .01f, 100.0f);

    if (controls::Button("Extract intersection curves")) {
        geo::TriangleSoup a, b;
        std::string err;
        bool ok = geo::LoadObjTriangles(sourceA, a, err);
        if (ok) {
            if (mode == 0) {
                if (!terrainReady) {
                    ok = false;
                    err = "Select a valid terrain";
                } else {
                    curves =
                        geo::ExtractTerrainIntersection(groupIt->second.data.heights, a, settings);
                    bakedGroup = terrainGroup;
                }
            } else {
                ok = geo::LoadObjTriangles(sourceB, b, err);
                if (ok) {
#ifdef TOURMALINE_EDITOR_WITH_CGAL
                    ok = geo::ExtractMeshIntersectionsCGAL(a, b, curves, err);
                    bakedGroup = UINT32_MAX;
#else
                    ok = false;
                    err = "CGAL backend not enabled. Configure with "
                          "-DTOURMALINE_EDITOR_CGAL_INTERSECTIONS=ON";
#endif
                }
            }
        }
        hasCurves = ok;
        geometry = {};
        status = ok ? "Extracted " + std::to_string(curves.curves.size()) + " polylines, " +
                          std::to_string(curves.ambiguous) + " ambiguous faces."
                    : err;
        Log("Intersection tools: " + status);
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    if (controls::Button("Clear")) {
        curves = {};
        geometry = {};
        hasCurves = false;
        bakedGroup = UINT32_MAX;
        status.clear();
    }
    if (hasCurves) {
        controls::Note("Curves: %zu | ambiguous: %u | skipped: %u",
                       curves.curves.size(),
                       curves.ambiguous,
                       curves.skipped);
        bool canRibbon = product == 1;
        if (product == 0 && bakedGroup != UINT32_MAX) {
            const auto it = m_terrainGroups.find(bakedGroup);
            canRibbon = it != m_terrainGroups.end() && !it->second.deleted &&
                        it->second.data.heights.valid();
        }
        if (!canRibbon)
            controls::Disable();
        if (controls::Button("Build bake geometry")) {
            geo::CurveSet smoothed = curves;
            for (auto& curve : smoothed.curves)
                curve = geo::SmoothPolyline(curve, smoothPasses, smoothStrength);
            if (product == 1)
                geometry = geo::BakeVerticalSkirt(smoothed, settings);
            else
                geometry = geo::BakeTerrainRibbon(
                    smoothed, m_terrainGroups.at(bakedGroup).data.heights, settings);
            status = "Generated " + std::to_string(geometry.vertices.size()) + " vertices and " +
                     std::to_string(geometry.indices.size() / 3) + " triangles";
            Log("Intersection tools: " + status);
        }
        if (!canRibbon)
            controls::Enable();
    }

    controls::Heading("Baked source assets");
    controls::Edit("Output asset path (.gltf)", output, sizeof(output));
    controls::Note("Write .obj files under your project's content "
                   "folder and import them as regular geometry. Curves use OBJ line "
                   "primitives; ribbons/skirts use indexed triangles with UVs and normals.");
    if (!hasCurves)
        controls::Disable();
    if (controls::Button("Save curves (.obj lines)")) {
        std::string err;
        std::filesystem::path p(output);
        p.replace_extension(".curves.obj");
        if (geo::SaveCurvesObj(p.string(), curves, err))
            status = std::string("Saved curve source: ") + p.string();
        else
            status = err;
        Log("Intersection tools: " + status);
    }
    if (!hasCurves)
        controls::Enable();
    if (geometry.indices.empty())
        controls::Disable();
    if (controls::Button("Save baked ribbon/skirt (.obj)")) {
        std::string err;
        std::filesystem::path p(output);
        p.replace_extension(".obj");
        if (geo::SaveRibbonObj(p.string(), geometry, err))
            status = std::string("Saved baked geometry: ") + p.string();
        else
            status = err;
        Log("Intersection tools: " + status);
    }
    if (controls::Button("Export for Tourmaline (.gltf + .bin)")) {
        std::filesystem::path path(output);
        path.replace_extension(".gltf");
        std::string err;
        if (geo::SaveRibbonGltf(path.string(), geometry, err))
            status = std::string("Saved glTF source: ") + path.string();
        else
            status = err;
        Log("Intersection tools: " + status);
    }
    if (geometry.indices.empty())
        controls::Enable();
    if (!status.empty())
        controls::Note("%s", status.c_str());

    // Lightweight 2D curve preview, XZ top-down. No GPU readback.
    if (hasCurves && !curves.curves.empty()) {
        controls::Heading("XZ curve preview");
        glm::vec2 lo(1e30f), hi(-1e30f);
        for (const auto& c : curves.curves)
            for (const auto& p : c.points) {
                lo = glm::min(lo, glm::vec2(p.x, p.z));
                hi = glm::max(hi, glm::vec2(p.x, p.z));
            }
#ifdef EDITOR_NATIVE_TOOLS
        auto surface = native::Surface();
        surface.Start();
        auto* draw = &surface;
        auto box = surface.Size();
        native::Point origin{};
#else
        ImVec2 box = ImGui::GetContentRegionAvail();
        box.y = std::clamp(box.y, 100.0f, 230.0f);
        const ImVec2 origin = ImGui::GetCursorScreenPos();
        ImGui::InvisibleButton("curvePreview", box);
        auto* draw = ImGui::GetWindowDrawList();
        draw->AddRectFilled(
            origin, ImVec2(origin.x + box.x, origin.y + box.y), IM_COL32(32, 37, 42, 255));
#endif
        const glm::vec2 span = glm::max(hi - lo, glm::vec2(0.001f));
        const float scale = std::min((box.x - 16.0f) / span.x, (box.y - 16.0f) / span.y);
        auto point = [&](const glm::vec3& p) -> graphui::Point {
            return graphui::Point(origin.x + 8 + (p.x - lo.x) * scale,
                                  origin.y + box.y - 8 - (p.z - lo.y) * scale);
        };
        for (const auto& c : curves.curves) {
            for (size_t i = 1; i < c.points.size(); ++i)
                draw->AddLine(
                    point(c.points[i - 1]), point(c.points[i]), IM_COL32(245, 190, 95, 255), 2.0f);
            if (c.closed && c.points.size() > 2)
                draw->AddLine(point(c.points.back()),
                              point(c.points.front()),
                              IM_COL32(245, 190, 95, 255),
                              2.0f);
        }
#ifdef EDITOR_NATIVE_TOOLS
        surface.Finish();
#endif
    }
    controls::End();
}
} // namespace editor
