// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "panel_windows.h"

#include "ui/editor_context.h"
#include "ui/layout.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <imgui.h>
#include <initializer_list>
#include <string_view>

namespace editor {
// The list and its callbacks live only through DrawAll. Keep window IDs
// stable for ImGui docking, and never allocate a registry or hash per frame.
class PanelRegistry {
  public:
    struct Panel {
        const char* title;
        bool& visible;
        std::function<void(EditorContext&)> draw;
        std::function<void()> settings{};
        std::function<void()> header{};
    };

    static void DrawAll(EditorContext& context,
                        std::initializer_list<Panel> panels,
                        std::string_view focus = {},
                        ui::PanelWindows* windows = nullptr,
                        const std::function<bool(std::string_view)>& include = {}) {
        for (const auto& panel : panels) {
            IM_ASSERT(panel.title && *panel.title);
#ifndef NDEBUG
            for (auto* p = panels.begin(); p != &panel; ++p)
                IM_ASSERT(std::string_view(p->title) != panel.title && "Duplicate panel title");
#endif
            if (!panel.visible || (include && !include(panel.title)))
                continue;
            if (focus == panel.title)
                ImGui::SetNextWindowFocus();
            if (windows)
                windows->prepare(panel.title);
            // The workspace may re-open a whole dock at once. Let explicit
            // panel requests and saved tab choices decide which panel gets focus.
            if (ImGui::Begin(panel.title, &panel.visible, ImGuiWindowFlags_NoFocusOnAppearing)) {
                const auto pos = ImGui::GetCursorScreenPos();
                const auto size = ImGui::GetContentRegionAvail();
                const float side = panel.settings ? ImGui::GetFrameHeight() : 0.f;
                const auto header =
                    ui::Row({ui::Fill, side},
                            0,
                            ui::Widget({},
                                       [&](ui::Rect r) {
                                           if (panel.header) {
                                               ImGui::SetCursorScreenPos({r.x, r.y});
                                               ImGui::SetNextItemWidth(std::max(
                                                   1.f, r.w - ImGui::GetStyle().ItemSpacing.x));
                                               panel.header();
                                           }
                                       }),
                            ui::Widget({side, side}, [&](ui::Rect gear) {
                                if (panel.settings) {
                                    ImGui::SetCursorScreenPos({gear.x, gear.y});
                                    DrawSettings(panel, side);
                                }
                            }));
                ui::Render(
                    {pos.x, pos.y, size.x, size.y},
                    ui::Column({},
                               panel.settings ? uint16_t(ImGui::GetStyle().ItemSpacing.y) : 0,
                               header,
                               ui::Widget({}, [&](ui::Rect body) {
                                   if (panel.visible) {
                                       ImGui::SetCursorScreenPos({body.x, body.y});
                                       panel.draw(context);
                                   }
                               })));
            }
            ImGui::End();
        }
    }

  private:
    static void DrawSettings(const Panel& panel, float side) {
        ImGui::PushID(panel.title);
        ImGui::InvisibleButton("##panel_gear", ImVec2(side, side));
        const ImVec2 lo = ImGui::GetItemRectMin();
        const ImVec2 center(lo.x + side * 0.5f, lo.y + side * 0.5f);
        const float r = side * 0.23f;
        ImDrawList* dl = ImGui::GetWindowDrawList();
        const ImU32 color = ImGui::GetColorU32(ImGuiCol_Text);
        dl->AddCircle(center, r, color, 12, 1.5f);
        dl->AddCircleFilled(center, r * 0.28f, color, 8);
        for (int k = 0; k < 8; ++k) {
            const float a = float(k) * 0.78539816339f;
            const ImVec2 u(cosf(a), sinf(a));
            dl->AddLine(
                ImVec2(center.x + u.x * r, center.y + u.y * r),
                ImVec2(center.x + u.x * (r + side * 0.12f), center.y + u.y * (r + side * 0.12f)),
                color,
                1.4f);
        }
        if (ImGui::IsItemHovered())
            ImGui::SetTooltip("%s settings", panel.title);
        if (ImGui::IsItemClicked())
            ImGui::OpenPopup("##panel_settings");
        if (ImGui::BeginPopup("##panel_settings")) {
            if (panel.settings) {
                panel.settings();
                ImGui::Separator();
            }
            if (ImGui::MenuItem("Close panel"))
                panel.visible = false;
            ImGui::EndPopup();
        }
        ImGui::PopID();
    }
};
} // namespace editor
