// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_app.h"
#if defined(DS_DEBUG_VIZ)
#include <imgui.h>

namespace editor {
namespace {
using lighting::Mode;
void ramp(ImDrawList* dl, ImVec2 a, float length) {
    // Match DsCountHeat in deferredshadow.hlsli.
    constexpr ImU32 stops[] = {IM_COL32(8, 8, 26, 255),
                               IM_COL32(5, 77, 217, 255),
                               IM_COL32(13, 204, 217, 255),
                               IM_COL32(51, 230, 51, 255),
                               IM_COL32(250, 230, 26, 255),
                               IM_COL32(242, 31, 20, 255)};
    const float width = length / 5.f;
    for (int i = 0; i < 5; ++i)
        dl->AddRectFilledMultiColor({a.x + i * width, a.y},
                                    {a.x + (i + 1) * width, a.y + 9},
                                    stops[i],
                                    stops[i + 1],
                                    stops[i + 1],
                                    stops[i]);
}
void ramp(int ceiling) {
    const float width = ImGui::GetContentRegionAvail().x / 5.f;
    ramp(ImGui::GetWindowDrawList(), ImGui::GetCursorScreenPos(), width * 5);
    ImGui::Dummy({width * 5, 9});
    ImGui::Text("0");
    ImGui::SameLine(width * 2.35f);
    ImGui::Text("%.1f", ceiling * .5);
    ImGui::SameLine(width * 5 - 17);
    ImGui::Text("%d", ceiling);
}
void drawPaths(const tour::ProceduralPaths& paths) {
    if (!ImGui::BeginTable("proceduralPaths", 2, ImGuiTableFlags_SizingStretchSame))
        return;
    auto group = [](const char* name, tour::ProceduralPaths::Count paths, const char* other) {
        ImGui::TableNextColumn();
        const char* route = paths.mesh ? (paths.fallback ? "Mixed" : "Task/mesh")
                                       : (paths.fallback ? other : "Off");
        ImGui::Text("%s  %s", name, route);
        ImGui::SetItemTooltip("Camera layers in the last timed frame, before GPU culling.\n"
                              "Task/mesh  %u     %s  %u",
                              paths.mesh,
                              other,
                              paths.fallback);
    };
    group("Trees", paths.trees, "Indexed");
    group("Cards", paths.cards, "Indexed");
    group("Opaque", paths.opaque, "Indexed");
    group("Scatter", paths.scatter, "Vertex");
    ImGui::EndTable();
}

void drawTimings(const lighting::History& h,
                 bool& proceduralOnly,
                 const tour::ProceduralPaths& paths) {
    ImGui::TextDisabled("Vulkan timestamps   |   Last 120 frames");
    ImGui::SetItemTooltip("Repeated names are summed per frame. Passes can overlap.\n"
                          "Confirm frame time with diagnostics off.");
    ImGui::Checkbox("Procedural passes", &proceduralOnly);
    ImGui::SetItemTooltip("Show placement, terrain and shared shadow and main passes.\n"
                          "The shared passes also draw other geometry.");
    if (!h.newest) {
        ImGui::TextDisabled("Timestamps unavailable");
        return;
    }
    if (ImGui::GetContentRegionAvail().x >
        ImGui::CalcTextSize("Procedural passes     Frame 99999999").x + ImGui::GetFrameHeight())
        ImGui::SameLine();
    ImGui::TextDisabled("Frame %llu", static_cast<unsigned long long>(h.newest));
    if (proceduralOnly)
        drawPaths(paths);
    if (!ImGui::BeginTable("intervals",
                           4,
                           ImGuiTableFlags_RowBg | ImGuiTableFlags_ScrollY |
                               ImGuiTableFlags_Resizable,
                           {0, std::clamp(ImGui::GetContentRegionAvail().y, 180.f, 460.f)}))
        return;
    const float timeWidth = ImGui::CalcTextSize("99.999").x + 2;
    ImGui::TableSetupColumn("Pass (ms)");
    ImGui::TableSetupColumn(
        "N", ImGuiTableColumnFlags_WidthFixed, ImGui::CalcTextSize("120").x + 2);
    ImGui::TableSetupColumn("p50", ImGuiTableColumnFlags_WidthFixed, timeWidth);
    ImGui::TableSetupColumn("p95", ImGuiTableColumnFlags_WidthFixed, timeWidth);
    ImGui::TableSetupScrollFreeze(0, 2);
    ImGui::TableHeadersRow();
    auto row = [&](const std::string& name) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        // Keep the exact timer key in the tooltip for TCP and capture tools.
        ImGui::TextWrapped("%s", name == "GPUSceneCascadeBuild" ? "Cascade build" : name.c_str());
        // Keep the row height while avoiding a 120-frame sort off screen.
        if (!ImGui::IsItemVisible())
            return;
        auto it = h.rows.find(name);
        auto s = it == h.rows.end() ? lighting::Timing{} : it->second.stats(h.newest);
        ImGui::SetItemTooltip("%s   |   Last valid frame %llu",
                              name.c_str(),
                              static_cast<unsigned long long>(s.latest));
        ImGui::TableNextColumn();
        ImGui::Text("%zu", s.count);
        ImGui::TableNextColumn();
        if (s.count)
            ImGui::Text("%.3f", s.median);
        else
            ImGui::TextDisabled("N/A");
        ImGui::TableNextColumn();
        if (s.count)
            ImGui::Text("%.3f", s.p95);
        else
            ImGui::TextDisabled("N/A");
    };
    row("Frame");
    for (auto& [key, series] : h.rows)
        if (key != "Frame" && (!proceduralOnly || lighting::proceduralInterval(key)))
            row(key);
    ImGui::EndTable();
}
} // namespace
void EditorApp::SetLightingMode(lighting::Mode mode) {
    auto& report = m_lightReport;
    if (mode == Mode::Compare && !report.session.pinned())
        return;
    if (mode != Mode::Off && m_rayPanel)
        SetRayInspection(nullptr);
    report.select(mode);
    m_dsTileVizMode = tour::DsDebugViz::Off;
    report.open = report.active();
    if (report.active()) {
        ActiveViewMode() = ViewMode::Lit;
        m_litView = 0;
    } else if (m_wysiwyg) {
        m_wysiwyg->SetDsTileObserver(nullptr);
    }
}
void EditorApp::DrawLightingLegend(ImDrawList* dl, const ViewportRect& rect) {
    const auto& report = m_lightReport;
    if (!report.session.current.frame || rect.w < 250 || rect.h < 115)
        return;
    const auto a = OverlayScreenPx(rect.x + 12, rect.y + rect.h - 73);
    auto label = [&](float x, float y, const char* text, ImU32 color = IM_COL32_WHITE) {
        dl->AddText({a.x + x, a.y + y}, color, text);
    };
    dl->AddRectFilled(a, {a.x + 222, a.y + 61}, IM_COL32(19, 22, 27, 232), 4.f);
    if (report.mode == Mode::Compare) {
        label(9, 5, "Light footprint");
        label(9, 30, "+ Added", IM_COL32(87, 238, 130, 255));
        label(84, 30, "- Lost", IM_COL32(255, 131, 64, 255));
        label(149, 30, "= Kept", IM_COL32(116, 188, 255, 255));
    } else if (report.mode == Mode::Visibility) {
        label(9, 5, "Selected light visibility");
        label(9,
              30,
              report.session.current.scoped() ? "Black shadow / white lit"
                                              : "No local light selected");
    } else {
        const bool outline = report.mode == Mode::Affected && report.session.current.scoped();
        label(9, 5, "Lights / tile");
        if (outline)
            label(105, 5, "Selected", IM_COL32(255, 226, 43, 255));
        // Match the over-budget corner mark in the shader. Place the key
        // above the scale so the midpoint can carry its actual light count.
        if (report.ceiling < int(smvk::kDsMaxLightsPerTile)) {
            dl->AddTriangleFilled({a.x + 173, a.y + 10},
                                  {a.x + 182, a.y + 10},
                                  {a.x + 173, a.y + 19},
                                  IM_COL32(255, 0, 255, 255));
            const auto overflow = ">" + std::to_string(report.ceiling);
            label(185, 5, overflow.c_str(), IM_COL32(255, 133, 250, 255));
        }
        ramp(dl, {a.x + 9, a.y + 26}, 204);
        const int steps = std::min(report.ceiling, 4);
        for (int i = 0; i <= steps; ++i) {
            const int count = (report.ceiling * i + steps / 2) / steps;
            const auto tick = std::to_string(count);
            const float width = ImGui::CalcTextSize(tick.c_str()).x;
            const float x = 9 + 204.f * count / report.ceiling;
            label(std::clamp(x - width * .5f, 9.f, 213.f - width), 37, tick.c_str());
        }
    }
}

void EditorApp::DrawLightingReport() {
    auto& r = m_lightReport;
    auto& s = r.session;
    const auto* vp = ImGui::GetMainViewport();
    const float panelWidth = std::clamp(vp->WorkSize.x * .19f, 325.f, 395.f);
    ImGui::SetNextWindowSize({panelWidth, std::clamp(vp->WorkSize.y - 94.f, 220.f, 875.f)},
                             ImGuiCond_FirstUseEver);
    ImGui::SetNextWindowPos({vp->WorkPos.x + vp->WorkSize.x - panelWidth - 10, vp->WorkPos.y + 76},
                            ImGuiCond_FirstUseEver);
    m_panelWindows.prepare("Lighting cost", false);
    const bool visible = ImGui::Begin("Lighting cost", &r.open);
    if (visible && r.open) {
        DrawLightViewControls();
        const char* choices[] = {"Off", "Lighting cost", "Affected tiles", "Compare", "Visibility"};
        ImGui::SetNextItemWidth(-64);
        if (ImGui::BeginCombo("##lighting", choices[int(r.mode)])) {
            for (int i = 0; i < 5; ++i) {
                ImGui::BeginDisabled(i == int(Mode::Compare) && !s.pinned());
                if (ImGui::Selectable(choices[i], int(r.mode) == i))
                    SetLightingMode(Mode(i));
                ImGui::EndDisabled();
            }
            ImGui::EndCombo();
        }
        ImGui::SameLine();
        if (ImGui::Button("F1 Lit"))
            SetLightingMode(r.mode);
        ImGui::Checkbox("Overlay on lit", &r.overlay);
        if (r.mode != Mode::Visibility) {
            ImGui::SameLine();
            ImGui::Checkbox("Count glyphs", &r.glyphs);
            ImGui::SetNextItemWidth(-118);
            ImGui::SliderInt("Heat ceiling",
                             &r.ceiling,
                             1,
                             int(smvk::kDsMaxLightsPerTile),
                             "%d",
                             ImGuiSliderFlags_AlwaysClamp);
            if (r.mode == Mode::Compare) {
                ImGui::TextColored({.36f, .93f, .51f, 1}, "+ Added");
                ImGui::SameLine();
                ImGui::TextColored({1, .47f, .27f, 1}, "- Removed");
                ImGui::SameLine();
                ImGui::TextColored({.42f, .75f, 1, 1}, "= Retained");
            } else {
                ramp(r.ceiling);
                ImGui::TextColored({1, .53f, .95f, 1}, "Magenta corner above ceiling");
            }
        }
        if (r.mode != Mode::Compare && r.mode != Mode::Visibility)
            ImGui::TextDisabled("Lights per 8 x 8 tile");
        if (r.mode == Mode::Affected)
            ImGui::TextColored({1, .89f, .17f, 1}, "Yellow outline: selected light");
        if (r.mode == Mode::Visibility)
            ImGui::TextDisabled("Shadow visibility of the selected light");
        if ((r.mode == Mode::Affected || r.mode == Mode::Visibility) && !s.current.scoped())
            ImGui::TextWrapped("Select a dynamic point or spot light in the Outliner.");
        bool details = r.readback;
        if (ImGui::Checkbox("CPU readback", &details))
            r.setReadback(details);
        ImGui::SameLine();
        ImGui::TextDisabled("Stats, hover, compare");
        const auto& live = s.live;
        const auto& t = live.token;
        const auto& v = t.view;
        const auto& p = live.stats;
        if (!s.reason.empty() && (!s.current.frame || r.readback))
            ImGui::TextWrapped("%s", s.reason.c_str());
        if (!p.tiles) {
            if (r.readback && s.current.frame)
                ImGui::TextDisabled("Waiting for a completed frame");
        } else {
            ImGui::SeparatorText("Final lists");
            ImGui::Text("%u x %u   |   Frame %llu   |   Age %llu",
                        v.width,
                        v.height,
                        (unsigned long long)t.frame,
                        (unsigned long long)(m_frameCounter + 1 - t.frame));
            ImGui::Text("%u tiles     %llu light-tile pairs", p.tiles, (unsigned long long)p.pairs);
            ImGui::Text("Mean %.2f     p95 %u     Max %u", p.mean(), p.p95, p.peak);
            if (p.negative)
                ImGui::TextColored(
                    {1, .42f, .19f, 1}, "%u negative candidate differences", p.negative);
            ImGui::SeparatorText("Selected light");
            if (t.scoped()) {
                ImGui::Text("Node %u   |   Sorted index %u", v.node, t.sorted);
                ImGui::Text("%u / %u tiles (%.2f%%)     %u overlap",
                            p.affected,
                            p.tiles,
                            p.percent(),
                            p.overlap);
            } else
                ImGui::TextWrapped(
                    "%s",
                    v.node == lighting::missing
                        ? "Select a dynamic point or spot light in the Outliner."
                        : "Unavailable. Check light type, bake flag and light limit.");
            ImGui::BeginDisabled(!t.scoped());
            if (ImGui::Button(s.pinned() ? "Replace baseline" : "Pin baseline"))
                s.pin();
            ImGui::EndDisabled();
            ImGui::SameLine();
            ImGui::BeginDisabled(!s.pinned());
            if (ImGui::Button("Compare"))
                SetLightingMode(Mode::Compare);
            ImGui::SameLine();
            if (ImGui::Button("Clear")) {
                s.clear();
                if (r.mode == Mode::Compare)
                    SetLightingMode(Mode::Affected);
            }
            ImGui::EndDisabled();
            if (s.pinned()) {
                const auto& base = s.base.stats;
                ImGui::Text("Baseline %llu    %u tiles    Net %+d",
                            (unsigned long long)s.base.token.frame,
                            base.affected,
                            s.delta.net());
                ImGui::Text("+ %u   - %u   = %u", s.delta.added, s.delta.removed, s.delta.retained);
                ImGui::Text("Overlap %+d    Pairs %+lld",
                            int(p.overlap) - int(base.overlap),
                            (long long)p.pairs - (long long)base.pairs);
                ImGui::TextDisabled("Scene animation can change the result.");
            }
            ImGui::SeparatorText("Tile under cursor");
            const auto mouse = ImGui::GetMousePos();
            auto a = m_wysiwygLiveRectMin, b = m_wysiwygLiveRectMax;
            if (m_dockViewportHovered && mouse.x >= a.x && mouse.y >= a.y && mouse.x < b.x &&
                mouse.y < b.y && r.words.size() == p.tiles) {
                uint32_t x =
                    std::min(v.width - 1, uint32_t((mouse.x - a.x) * v.width / (b.x - a.x))) / 8;
                uint32_t y =
                    std::min(v.height - 1, uint32_t((mouse.y - a.y) * v.height / (b.y - a.y))) / 8;
                const auto q = lighting::unpack(r.words[y * v.columns() + x]);
                ImGui::Text("(%u, %u)   Approx %u   Accurate %u   Final %u",
                            x,
                            y,
                            q.approximate,
                            q.accurate,
                            q.final);
                ImGui::Text("Difference %+lld    Selected %s",
                            (long long)q.difference(),
                            !t.scoped() ? "N/A"
                            : q.member  ? "yes"
                                        : "no");
            } else
                ImGui::TextDisabled("Hover the live view for tile counts");
        }
        ImGui::Separator();
        if (ImGui::Checkbox("Performance", &r.performance))
            r.resetTimings();
        ImGui::SameLine();
        ImGui::TextDisabled("Tiles %llu KiB", (unsigned long long)((r.bytes + 1023) / 1024));
        ImGui::SetItemTooltip("Allocated tile buffers across all flights.\n"
                              "%llu skipped readbacks",
                              (unsigned long long)s.skipped);
        if (r.performance)
            drawTimings(r.history, r.proceduralOnly, r.paths);
        else
            ImGui::TextDisabled("Detailed GPU timing off");
    }
    ImGui::End();
    if (!r.open)
        SetLightingMode(Mode::Off);
}
} // namespace editor
#endif
