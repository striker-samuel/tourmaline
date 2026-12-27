// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "layout.h"
#include <algorithm>

namespace editor::ui {
struct PanelFractions {
    float left, right;
};
// The right split is relative to the remaining stage after the left split.
inline PanelFractions PanelWidths(float width) {
    const float w = std::max(width, 1.f);
    const float left = std::min(w * .25f, std::clamp(.19f * w, 244.f, 420.f));
    const float right = std::min(w * .27f, std::clamp(.20f * w, 286.f, 470.f));
    return {left / w, right / (w - left)};
}
// Restore a usable center on a smaller display without replacing a saved
// arrangement. Respect deliberate splitter choices if they still fit.
inline float DockSideScale(float extent,
                           float previous,
                           float reserved,
                           float gaps,
                           float minimum) {
    const float available = extent - gaps;
    if (available <= 0 || reserved <= 0 || (extent >= previous && available - reserved >= minimum))
        return 1.f;
    return std::min(1.f, .52f * available / reserved);
}
struct Toolbar {
    Rect tools, more, search;
};
inline Toolbar ToolbarSlots(Rect bounds) {
    Toolbar t;
    const auto search = bounds.w > 1240 ? 230.f : bounds.w > 760 ? 124.f : 34.f;
    Render(bounds,
           Row({}, 6, Slot({}, t.tools), Slot({34, Fill}, t.more), Slot({search, Fill}, t.search)));
    return t;
}
struct Workspace {
    Rect menu, toolbar, dock, status;
};
inline Workspace ArrangeWorkspace(Rect screen, float menuHeight, float statusHeight, bool visible) {
    Workspace w;
    Render(screen,
           Column({},
                  0,
                  Slot({Fill, visible ? menuHeight : 0.f}, w.menu),
                  Slot({Fill, visible ? 58.f : 0.f}, w.toolbar),
                  Slot({}, w.dock),
                  Slot({Fill, visible ? statusHeight : 0.f}, w.status)));
    return w;
}
} // namespace editor::ui
