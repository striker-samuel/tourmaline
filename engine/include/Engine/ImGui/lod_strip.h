// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <imgui.h>

#include <algorithm>
#include <cmath>
#include <span>

namespace tour::ui {

struct LodRegion {
    const char* label;
    ImU32 color;
};

// One more region than boundaries. Distances increase from left to right.
// All interaction state lives under the caller's ID, including the scale
// frozen on mouse-down so moving the last handle cannot move its own axis.
inline bool LodStrip(const char* id,
                     std::span<float> ends,
                     std::span<const LodRegion> regions,
                     float maximum,
                     float gap = 1.f) {
    if (ends.empty() || regions.size() != ends.size() + 1 || gap <= 0.f ||
        maximum < gap * ends.size())
        return false;
    ImGui::PushID(id);
    const auto low = [&](size_t i) { return i ? ends[i - 1] + gap : gap; };
    const auto high = [&](size_t i) {
        return i + 1 < ends.size() ? ends[i + 1] - gap : maximum;
    };
    bool changed = false;
    for (size_t i = 0; i < ends.size(); ++i) {
        const float maxEnd = maximum - gap * float(ends.size() - i - 1);
        const float value = std::clamp(std::isfinite(ends[i]) ? ends[i] : low(i), low(i), maxEnd);
        changed |= ends[i] != value;
        ends[i] = value;
    }

    auto* state = ImGui::GetStateStorage();
    const auto activeKey = ImGui::GetID("handle");
    const auto scaleKey = ImGui::GetID("scale");
    const float font = ImGui::GetFontSize();
    const float width = std::max(1.f, ImGui::GetContentRegionAvail().x);
    const float height = font * 2.4f;
    const ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("strip", ImVec2(width, height));
    const bool active = ImGui::IsItemActive();
    const float fit = std::min(maximum, ends.back() * 1.3f);
    if (!active || ImGui::IsItemActivated())
        state->SetFloat(scaleKey, fit);
    const float scale = state->GetFloat(scaleKey, fit);
    const auto x = [&](size_t i) { return pos.x + width * ends[i] / scale; };
    const float mouse = ImGui::GetIO().MousePos.x;
    int handle = -1;
    if (ImGui::IsItemHovered() || ImGui::IsItemActivated()) {
        float nearest = font * .65f;
        for (size_t i = 0; i < ends.size(); ++i) {
            const float dx = std::abs(mouse - x(i));
            if (dx < nearest) {
                nearest = dx;
                handle = int(i);
            }
        }
    }
    if (ImGui::IsItemActivated())
        state->SetInt(activeKey, handle);
    if (active)
        handle = state->GetInt(activeKey, -1);
    if (handle >= 0 && size_t(handle) < ends.size()) {
        ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
        if (active && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 0.f)) {
            const float value = std::clamp((mouse - pos.x) * scale / width,
                                           low(handle), std::min(scale, high(handle)));
            changed |= value != ends[handle];
            ends[handle] = value;
        }
        ImGui::SetTooltip("%s ends at %.1f m", regions[handle].label, ends[handle]);
    }

    auto* draw = ImGui::GetWindowDrawList();
    const float bottom = pos.y + height;
    const ImU32 white = IM_COL32(255, 255, 255, 255);
    float left = pos.x;
    for (size_t i = 0; i < regions.size(); ++i) {
        const float right = i < ends.size() ? x(i) : pos.x + width;
        draw->AddRectFilled({left, pos.y}, {right, bottom}, regions[i].color);
        const auto size = ImGui::CalcTextSize(regions[i].label);
        if (right - left > size.x + font)
            draw->AddText({(left + right - size.x) * .5f, pos.y + (height - size.y) * .5f},
                          white, regions[i].label);
        left = right;
    }
    for (size_t i = 0; i < ends.size(); ++i) {
        const float center = x(i);
        const float grip = font * .24f;
        const ImU32 color = handle == int(i) ? IM_COL32(255, 218, 110, 255) : white;
        draw->AddLine({center, pos.y}, {center, bottom}, color, 2.f);
        draw->AddTriangleFilled({center - grip, pos.y}, {center + grip, pos.y},
                                {center, pos.y + grip * 1.5f}, color);
    }
    ImGui::PopID();
    return changed;
}

} // namespace tour::ui
