// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include <Engine/Rendergraph/forwardplus.h>
#include <cmath>

namespace editor {
namespace {
bool finitePoint(const glm::vec3& v) {
    return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}
} // namespace

std::optional<glm::vec3> EditorApp::ProbeSurface(int index, float x, float y) const {
    if (!m_world || index < 0 || index >= ViewportCount())
        return {};
    const auto& vp = m_viewports[index];
    const auto& rect = vp.rect;
    if (rect.w < 1 || rect.h < 1 || x < 0 || y < 0 || x >= rect.w || y >= rect.h ||
        vp.viewMode == ViewMode::FlatUv0 || vp.viewMode == ViewMode::FlatUv1)
        return {};
    glm::vec3 origin;
    const auto dir = MouseRay(x, y, {uint32_t(rect.w), uint32_t(rect.h)}, vp.viewProj, origin);
    if (!finitePoint(dir) || !finitePoint(origin))
        return {};
    // Picking proxies are deliberately excluded. A box can enclose an
    // entire street and would float pins above its roofs.
    const auto mesh = PickRay(origin, dir, HelperMain(vp), true);
    glm::vec3 point;
    if (m_landscape.loaded() &&
        SceneTerrain::intersect(
            m_world->terrainSource.hfield, origin, dir, mesh ? mesh->t : FLT_MAX, point))
        return point;
    if (mesh)
        return origin + dir * mesh->t;
    return {};
}

const char* EditorApp::DropProbe(std::optional<glm::vec3> contact, bool camera) {
    if (!m_world || m_cookRunning || m_bakeRunning || m_gameSession.Active())
        return "busy";
    glm::vec3 world;
    if (camera) {
        BoundCameraPose pose;
        if (BoundCameraPoseFor(m_activeVp, pose)) {
            if (pose.orthoHalfH > 0)
                return "perspective_required";
            world = pose.eye;
        } else if (ActiveCam().type == EditorCam::Type::Perspective)
            world = EditorCamEye(ActiveCam());
        else
            return "perspective_required";
    } else {
        if (!contact)
            return "no_surface";
        world = *contact + glm::vec3(0, m_probeLift, 0);
    }
    const auto& scene = m_world->m_hierarchy;
    if (scene.tables.cubemaps.size() >= smvk::kForwardPlusMaxProbes)
        return "pin_capacity";
    for (const auto& row : scene.tables.cubemaps) {
        if (!m_deletedNodes.contains(row.node) &&
            glm::distance(world, glm::vec3(scene.globalTransform[row.node][3])) < .1f)
            return "duplicate_probe";
    }
    EditCmd c{};
    c.verb = EditVerb::CreateCubemap;
    c.node = UINT32_MAX;
    c.node2 = DefaultCreateParent();
    c.afterVec = world;
    if (c.node2 != UINT32_MAX)
        c.afterVec = glm::vec3(glm::inverse(glm::dmat4(scene.globalTransform[c.node2])) *
                               glm::dvec4(world, 1.0));
    if (!finitePoint(c.afterVec))
        return "invalid_transform";
    c.afterText = UniqueCubemapName();
    c.cubemapRadius = m_probeRadius;
    const auto count = scene.tables.cubemaps.size();
    Do(std::move(c));
    return scene.tables.cubemaps.size() > count ? nullptr : "placement_failed";
}

void EditorApp::ProbePointer(float x, float y, bool hover, bool pressed) {
    m_probeContact = hover ? ProbeSurface(m_activeVp, x, y) : std::nullopt;
    if (pressed && hover)
        m_probeStatus = DropProbe(m_probeContact, false);
}

void EditorApp::DrawProbeTool() {
    ImGui::SeparatorText("Reflection probes");
    if (m_world)
        ImGui::TextDisabled("%zu / %u manual pins",
                            m_world->m_hierarchy.tables.cubemaps.size(),
                            unsigned(smvk::kForwardPlusMaxProbes));
    const bool armed = m_tool == Tool::Probe;
    ImGui::BeginDisabled(!m_world || m_cookRunning || m_bakeRunning);
    if (ImGui::Button(armed ? "Finish placement" : "Place on surface"))
        ActivateTool(armed ? Tool::Select : Tool::Probe);
    if (ImGui::GetContentRegionAvail().x > 270.f)
        ImGui::SameLine();
    if (ImGui::Button("Drop at camera"))
        m_probeStatus = DropProbe({}, true);
    ImGui::SetNextItemWidth(-115);
    ImGui::DragFloat("Lift (m)", &m_probeLift, .025f, 0, 100, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    ImGui::SetNextItemWidth(-115);
    ImGui::DragFloat(
        "Radius (m)", &m_probeRadius, .1f, .1f, 5000, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    ImGui::EndDisabled();
    if (m_probeStatus) {
        const std::string_view reason = m_probeStatus;
        ImGui::TextWrapped(
            "%s",
            reason == "pin_capacity"
                ? "The cooker cannot pin more probes. Use automatic placement for streamed probes."
            : reason == "duplicate_probe"      ? "A pin already exists within 10 cm."
            : reason == "perspective_required" ? "Use a perspective camera."
            : reason == "no_surface"           ? "Click terrain or a mesh with triangle data."
                                     : "Cannot place here. Check the scene and active tasks.");
    } else if (armed)
        ImGui::TextWrapped("Click terrain or a mesh to place. Alt navigates. Esc finishes.");
    ImGui::Separator();
    if (ImGui::CollapsingHeader("DDGI pages"))
        DrawPageBakeTool();
}

tcp::Result EditorApp::TcpProbe(const tcp::Action& a) {
    using tcp::Probe;
    if (a.probe != Probe::Status && a.mode != tcp::WorkMode::Active)
        return {"active_required"};
    if (a.probe != Probe::Status && m_dragVp >= 0)
        return {"busy"};
    switch (a.probe) {
    case Probe::Arm:
        ActivateTool(Tool::Probe);
        break;
    case Probe::Off:
        if (m_tool == Tool::Probe)
            ActivateTool(Tool::Select);
        break;
    case Probe::Set:
        m_probeLift = a.points[0];
        m_probeRadius = a.points[1];
        break;
    case Probe::Camera:
    case Probe::Place: {
        const bool camera = a.probe == Probe::Camera;
        const auto& rect = m_viewports[m_activeVp].rect;
        if (!camera && m_uiMode && !m_dockViewportVisible)
            return {"no_viewport"};
        const auto hit = camera
                             ? std::nullopt
                             : ProbeSurface(m_activeVp, rect.w * a.points[0], rect.h * a.points[1]);
        m_probeStatus = DropProbe(hit, camera);
        if (m_probeStatus)
            return {m_probeStatus};
        break;
    }
    default:
        break;
    }
    tcp::Result result;
    result.scene = m_tcpScene;
    const auto& scene = m_world->m_hierarchy;
    auto& info = result.data.emplace<tcp::ProbeInfo>();
    info.armed = m_tool == Tool::Probe;
    info.count = uint32_t(scene.tables.cubemaps.size());
    info.lift = m_probeLift;
    info.radius = m_probeRadius;
    if (m_selected != UINT32_MAX) {
        if (const auto* row = tour::FindCubemap(scene, m_selected)) {
            info.selected = m_selected;
            info.influence = row->cubemap.radius;
            const auto& v = scene.globalTransform[m_selected][3];
            info.position = {v.x, v.y, v.z};
        }
    }
    return result;
}
} // namespace editor
