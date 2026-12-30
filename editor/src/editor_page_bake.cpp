// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#include "editor_bake_progress.h"
#include "editor_ddgi_coverage.h"
#include <Engine/GI/ddgi_page.h>
#include <Engine/Rendergraph/terrain_hfield.h>
#include <Engine/Scene/spatial_volume.h>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <set>

namespace editor {
namespace {
using tcp::PageArea;
using tcp::PageOp;
using Key = smvk::ddgi::BakePageKey;

} // namespace

tcp::PageInfo EditorApp::PageAction(PageOp op, const tcp::PagePlan& p, float hour) {
    tcp::PageInfo info{};
    auto* renderer = m_wysiwyg.get();
    const auto status = [&] {
        info.hour = m_dayNight.hour;
        if (renderer) {
            info.registered = renderer->BakePageCount();
            info.pending = renderer->BakePendingCount();
            info.published = renderer->BakePublishedCount();
            info.key = renderer->BakeSolarKey();
            info.running = renderer->BakeEnabled();
            info.ready = renderer->BakeRayReady();
            if (op == PageOp::Status) {
                info.keys = renderer->BakeSolar() ? tour::gi::SolarKeyCount : 1;
                info.issue = renderer->BakeFault();
            }
        }
        return info;
    };
    if (op == PageOp::Status)
        return status();
    if (op == PageOp::Pause) {
        if (renderer)
            renderer->SetBakeEnabled(false);
        return status();
    }
    if (op == PageOp::Hour) {
        if (renderer && renderer->BakeBusy())
            info.issue = "busy";
        else {
            if (renderer && !renderer->BakeSolar() &&
                (!m_dayNight.enabled || m_dayNight.hour != hour))
                renderer->InvalidateBakeAll();
            m_dayNight.enabled = true;
            m_dayNight.playing = false;
            m_dayNight.hour = hour;
        }
        return status();
    }
    if (!m_world || !renderer || !m_wysiwygValid || m_previewUnlit) {
        info.issue = "lit_required";
        return status();
    }
    if (op != PageOp::Plan && (m_bakeRunning || m_cookRunning || m_gameSession.Active() ||
                               renderer->BakeBusy() || m_dragVp >= 0)) {
        info.issue = "busy";
        return status();
    }
    if (op == PageOp::Export) {
        namespace fs = std::filesystem;
        std::error_code ec;
        const auto project = fs::canonical(m_projectRoot, ec);
        if (m_projectRoot.empty() || ec ||
            fs::weakly_canonical(project / "bakes", ec) != project / "bakes" || ec) {
            info.issue = "project_required";
            return status();
        }
        fs::create_directory(project / "bakes", ec);
        if (ec) {
            info.issue = "create_failed";
            return status();
        }
        const auto path =
            "bakes/ddgi-" +
            std::to_string(std::chrono::system_clock::now().time_since_epoch().count());
        info.issue = renderer->ExportBakePages((project / path).generic_string());
        if (!info.issue) {
            m_pageExport = path;
            info.folder = path;
        }
        return status();
    }
    if (op == PageOp::Resume || op == PageOp::Refresh) {
        if (!renderer->BakePageCount())
            info.issue = "no_pages";
        else if (!renderer->BakeSolar() && m_dayNight.enabled && m_dayNight.playing)
            info.issue = "clock_playing";
        else {
            if (op == PageOp::Refresh)
                renderer->InvalidateBakeAll();
            renderer->SetBakeEnabled(renderer->BakePendingCount() != 0);
        }
        return status();
    }

    const float side = (tour::gi::kDdgiPageDim - 1) * tour::gi::DdgiPageSpacing(p.cascade);
    std::set<Key> pages;
    const auto coord = [side](float position) -> std::optional<int32_t> {
        const double cell = std::floor(double(position) / side);
        if (!std::isfinite(cell) || cell < INT32_MIN + 4 || cell > INT32_MAX - 4)
            return {};
        return int32_t(cell);
    };
    constexpr auto limitPages = smvk::ddgi::kDdgiMaxBakedPages;
    const bool landscape = p.area == PageArea::Landscape;
    const auto add = [&](glm::vec3 at, int radius) {
        const auto cx = coord(at.x), cz = coord(at.z);
        if (!cx || !cz)
            return;
        for (int dz = -radius; dz <= radius; ++dz) {
            for (int dx = -radius; dx <= radius; ++dx) {
                const int32_t x = *cx + dx, z = *cz + dz;
                float y = at.y;
                if (landscape) {
                    // Sample the probe footprint, including shared edges. A steep
                    // slope can cross several page planes inside one column.
                    const auto& field = m_world->terrainSource.hfield;
                    const auto& m = field.meta;
                    float low = INFINITY, high = -INFINITY;
                    for (uint32_t j = 0; j < tour::gi::kDdgiPageDim; ++j)
                        for (uint32_t i = 0; i < tour::gi::kDdgiPageDim; ++i) {
                            const float spacing = tour::gi::DdgiPageSpacing(p.cascade);
                            const float u = x * side + i * spacing, v = z * side + j * spacing;
                            if (u < m.originX || u >= m.originX + m.worldSize || v < m.originZ ||
                                v >= m.originZ + m.worldSize)
                                continue;
                            const float h = smvk::terrain::SampleHeight(field, u, v);
                            if (!std::isfinite(h)) {
                                info.issue = "invalid_volume";
                                return;
                            }
                            low = std::min(low, h);
                            high = std::max(high, h);
                        }
                    if (low <= high) {
                        info.issue = coverage::AddBox(
                            pages,
                            {double(x) * side, low, double(z) * side},
                            {(double(x) + 1) * side, double(high) + 1.6, (double(z) + 1) * side},
                            side,
                            uint32_t(p.cascade),
                            limitPages);
                        if (info.issue)
                            return;
                    }
                    continue;
                }
                if (p.area == PageArea::Terrain) {
                    const auto& field = m_world->terrainSource.hfield;
                    const float u = (float(x) + .5f) * side, v = (float(z) + .5f) * side;
                    const auto& m = field.meta;
                    if (u < m.originX || u >= m.originX + m.worldSize || v < m.originZ ||
                        v >= m.originZ + m.worldSize)
                        continue;
                    y = smvk::terrain::SampleHeight(field, u, v) + 1.6f;
                }
                if (auto cy = coord(y))
                    pages.insert({x, *cy, z, uint32_t(p.cascade)});
            }
        }
    };
    if (p.area == PageArea::Pins) {
        const auto& scene = m_world->m_hierarchy;
        for (const auto& row : scene.tables.cubemaps)
            if (row.node < scene.globalTransform.size() && !m_deletedNodes.contains(row.node))
                add(glm::vec3(scene.globalTransform[row.node][3]), 0);
    } else if ((landscape || p.area == PageArea::Terrain) && !m_landscape.loaded()) {
        info.issue = "no_terrain";
        return status();
    } else if (p.area != PageArea::Volumes) {
        add(ActiveCam().pivot(), p.radius);
        if (info.issue)
            return status();
    }
    if (landscape || p.area == PageArea::Volumes) {
        const auto& scene = m_world->m_hierarchy;
        for (uint32_t node = 0; node < scene.hierarchy.size(); ++node) {
            if (m_deletedNodes.contains(node) ||
                !std::string_view(tour::getNodeName(scene, int(node)))
                     .starts_with(coverage::Prefix))
                continue;
            if (node >= scene.globalTransform.size()) {
                info.issue = "invalid_volume";
                return status();
            }
            const auto box = tour::VolumeBoxFromGlobalTransform(scene.globalTransform[node]);
            if (!box.Valid()) {
                info.issue = "invalid_volume";
                return status();
            }
            glm::vec3 corners[8];
            tour::SpatialVolumeCorners(box, corners);
            auto lo = corners[0], hi = lo;
            for (const auto& corner : corners) {
                lo = glm::min(lo, corner);
                hi = glm::max(hi, corner);
            }
            info.issue = coverage::AddBox(pages,
                                          {lo.x, lo.y, lo.z},
                                          {hi.x, hi.y, hi.z},
                                          side,
                                          uint32_t(p.cascade),
                                          limitPages);
            if (info.issue)
                return status();
        }
        if (!landscape && pages.empty()) {
            info.issue = "no_volumes";
            return status();
        }
    }
    const std::vector<Key> keys(pages.begin(), pages.end());
    info.count = uint32_t(keys.size());
    for (const auto& key : keys)
        ++info.weather[renderer->PageClimate(key)];
    const uint64_t limit = uint64_t(p.budget) << 20;
    auto batch = renderer->PlanBakePages(keys, p.solar, limit);
    if (!batch.error && !p.solar && m_dayNight.enabled && m_dayNight.playing)
        batch.error = "clock_playing";
    if (!batch.error && op == PageOp::Start) {
        batch = renderer->StartBakePages(keys, p.solar, limit, p.iterations);
        if (!batch.error)
            m_pagePlan = p;
    }
    info.bytes = batch.bytes;
    info.slots = batch.slots;
    info.keys = batch.keys;
    info.added = batch.added;
    info.issue = batch.error;
    return status();
}

void EditorApp::DrawPageBakeTool() {
    ImGui::PushID("PageBake");
    auto& p = m_pagePlan;
    const auto state = PageAction(PageOp::Status, p);
    const auto run = [&](PageOp op) { m_pageIssue = PageAction(op, p).issue; };
    if (!m_wysiwygValid || m_previewUnlit) {
        if (ImGui::Button("Open Lit viewport"))
            m_viewports[0].viewMode = ViewMode::Lit;
        ImGui::TextWrapped("Keep Lit open for local GPU baking. A ray tracing scene is required.");
    }
    ImGui::BeginDisabled(state.running);
    ImGui::PushItemWidth(-116.f);
    int area = int(p.area);
    if (ImGui::Combo("Coverage",
                     &area,
                     "Camera pivot\0Follow terrain\0Reflection pins\0"
                     "DDGI volumes\0Terrain relief + all DDGI volumes\0")) {
        p.area = PageArea(area);
        if (p.area == PageArea::Pins || p.area == PageArea::Volumes)
            p.radius = 0;
    }
    ImGui::Combo("Spacing",
                 &p.cascade,
                 "2 m / fine\0"
                 "4 m / broad\0"
                 "16 m / district\0"
                 "192 m / island\0");
    if (p.area == PageArea::Volumes || p.area == PageArea::Landscape) {
        ImGui::TextWrapped("All SpatialVolume_DDGI_ boxes are included. Scale Y for building "
                           "height. Radius affects terrain only.");
        ImGui::BeginDisabled(!m_world || m_gameSession.Active() || m_cookRunning || m_bakeRunning);
        if (ImGui::Button("Add DDGI volume at pivot")) {
            EditCmd c{};
            c.verb = EditVerb::CreateTransform;
            c.node = UINT32_MAX;
            c.node2 = DefaultCreateParent();
            c.afterText = std::string(coverage::Prefix) +
                          std::to_string(m_world->m_hierarchy.hierarchy.size());
            c.afterVec = ActiveCam().target + glm::vec3(0.f, 7.f, 0.f);
            c.svec = glm::vec3(10.f, 14.f, 10.f);
            Do(c);
        }
        ImGui::EndDisabled();
    }
    if (p.area != PageArea::Pins && p.area != PageArea::Volumes)
        ImGui::SliderInt("Radius (pages)", &p.radius, 0, 4, "%d", ImGuiSliderFlags_AlwaysClamp);
    ImGui::SliderInt("Iterations", &p.iterations, 1, 64, "%d", ImGuiSliderFlags_AlwaysClamp);
    ImGui::DragInt("GPU cap (MiB)", &p.budget, 1, 1, 1024, "%d", ImGuiSliderFlags_AlwaysClamp);
    ImGui::Checkbox("Adaptive sun keys", &p.solar);
    const auto plan = PageAction(PageOp::Plan, p);
    if (plan.keys) {
        ImGui::Text("%u pages (+%u)  /  %.2f MiB", plan.count, plan.added, plan.bytes / 1048576.);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Total GPU pools after this request, including loaded pages.\n"
                              "Excludes the working volume and CPU snapshots.");
        ImGui::TextWrapped("%u sun key(s) per page. Local weather: %u clear, %u storm, %u heavy.",
                           plan.keys,
                           plan.weather[0],
                           plan.weather[1],
                           plan.weather[2]);
    }
    if (plan.issue && std::string_view(plan.issue) != "lit_required")
        ImGui::TextWrapped("%s", PageIssue(plan.issue));
    ImGui::BeginDisabled(plan.issue != nullptr);
    if (ImGui::Button("Bake area"))
        run(PageOp::Start);
    ImGui::EndDisabled();
    if (state.registered) {
        ImGui::SameLine();
        if (ImGui::Button("Refresh all"))
            run(PageOp::Refresh);
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("Rebuild all registered pages at the last accepted settings.");
    }
    float hour = state.hour;
    if (ImGui::SliderFloat(
            "Preview hour", &hour, 0.f, 23.99f, "%.2f", ImGuiSliderFlags_AlwaysClamp))
        m_pageIssue = PageAction(PageOp::Hour, p, hour).issue;
    ImGui::PopItemWidth();
    ImGui::EndDisabled();
    if (state.pending) {
        if (ImGui::Button(state.running ? "Pause bake" : "Update pending"))
            run(state.running ? PageOp::Pause : PageOp::Resume);
        ImGui::SameLine();
        ImGui::Text("%u pending", state.pending);
        if (state.running && !state.ready)
            ImGui::TextWrapped("Waiting for ray tracing geometry.");
        else if (state.running && state.keys > 1)
            ImGui::Text("Sun key %u / %u", state.key + 1, state.keys);
    }
    if (state.published) {
        ImGui::TextDisabled("%u available in memory", state.published);
        ImGui::BeginDisabled(state.running || state.pending || m_projectRoot.empty());
        if (ImGui::Button("Export pages"))
            run(PageOp::Export);
        ImGui::EndDisabled();
        if (!m_pageExport.empty())
            ImGui::TextWrapped("Last export: %s", m_pageExport.c_str());
    }
    if (const char* issue = state.issue ? state.issue : m_pageIssue)
        ImGui::TextWrapped("%s", PageIssue(issue));
    ImGui::PopID();
}

tcp::Result EditorApp::TcpPages(const tcp::Action& a) {
    const bool read = a.pages == PageOp::Status || a.pages == PageOp::Plan;
    if (!read && a.mode != tcp::WorkMode::Active)
        return {"active_required"};
    if (a.pages == PageOp::Export && !m_tcpConfig.projectWrites)
        return {"project_read_only"};
    const auto info = PageAction(a.pages, a.plan, a.points[0]);
    if (!read && info.issue)
        return {info.issue};
    tcp::Result result;
    result.scene = m_tcpScene;
    result.data = info;
    return result;
}
} // namespace editor
