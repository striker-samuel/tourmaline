// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_native_window.h"
#ifndef EDITOR_NATIVE_TOOLS
#include <imgui.h>
#endif
#include <algorithm>
#include <cmath>
#include <cstdint>
namespace editor {
inline uint32_t MarkerColor(float hue, float saturation, int alpha) {
    auto channel = [&](float phase) {
        float v = std::clamp(std::abs(std::fmod(hue * 6 + phase, 6.f) - 3) - 1, 0.f, 1.f);
        return uint32_t(255.f * (1.f - saturation + saturation * v) + .5f);
    };
    return channel(0) | (channel(4) << 8) | (channel(2) << 16) | (uint32_t(alpha) << 24);
}
#ifdef EDITOR_NATIVE_TOOLS
using OverlayList = native::Drawing;
using OverlayPoint = native::Point;
inline OverlayList* StageDraw(bool = false) {
    return native::Viewport();
}
inline OverlayPoint StageOrigin() {
    return {};
}
#else
using OverlayList = ImDrawList;
using OverlayPoint = ImVec2;
inline OverlayList* StageDraw(bool foreground = false) {
    return foreground ? ImGui::GetForegroundDrawList() : ImGui::GetBackgroundDrawList();
}
inline OverlayPoint StageOrigin() {
    return ImGui::GetMainViewport()->Pos;
}
#endif
} // namespace editor
