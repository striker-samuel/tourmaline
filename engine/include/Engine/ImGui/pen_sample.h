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
} // namespace tour::ui
