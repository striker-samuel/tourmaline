// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "layout.h"

namespace editor::ui {
struct Workspace {
    Rect menu, toolbar, dock, status;
};
inline Workspace ArrangeWorkspace(Rect screen, float menuHeight, float statusHeight, bool visible) {
    Workspace w;
    Render(screen, Column({}, 0,
        Slot({Fill, menuHeight}, w.menu),
        Slot({Fill, visible ? 58.f : 0.f}, w.toolbar),
        Slot({}, w.dock),
        Slot({Fill, visible ? statusHeight : 0.f}, w.status)));
    return w;
}
} // namespace editor::ui
