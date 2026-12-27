// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include <optional>

namespace tour::ui {
struct PenSample {
    float pressure{1.f};
    bool eraser{};
};

// UI thread only. Read the axes that accompanied an ImGui position or
// button event, even when ImGui defers consuming it until another frame.
std::optional<PenSample> PenAtEvent(unsigned eventId);

// Current axes for a stationary tip or a tool preview. Includes native
// panel windows whose input never reaches the main scene.
std::optional<PenSample> CurrentPen();
} // namespace tour::ui
