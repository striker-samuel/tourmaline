// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "ui/workspace.h"
#include <cstdlib>

using namespace editor::ui;
static void check(bool ok) {
    if (!ok)
        std::abort();
}
int main() {
    for (int i = 0; i < 1000; ++i) {
        const float width = 800.f + i;
        const auto w = ArrangeWorkspace({-100, 50, width, 600}, 22, 28, true);
        check(w.toolbar.y == 72 && w.toolbar.h == 58);
        check(w.dock.x == -100 && w.dock.y == 130 && w.dock.w == width);
        check(w.dock.h == 492 && w.status.y == 622 && w.status.h == 28);
        const auto hidden = ArrangeWorkspace({0, 0, width, 600}, 22, 28, false);
        check(hidden.dock.y == 22 && hidden.dock.h == 578);
    }
    const auto tiny = ArrangeWorkspace({}, 22, 28, true);
    check(tiny.dock.h >= 0);
    Rect left, middle, last;
    Render({0, 0, 500, 46}, Row({}, 8,
        Row({Fit, 46}, 3, Slot({49, 46}, left), Slot({49, 46}, middle)),
        Slot({}, last)));
    check(left.x == 0 && middle.x == 52 && last.x == 109 && last.w == 391);
    int calls = 0;
    Rect right;
    Render({10, 20, 200, 80}, Row({}, 4,
        Widget({50, Fill}, [&](Rect r) {
            check(r.x == 10 && r.w == 50 && r.h == 80);
            ++calls;
            ArrangeWorkspace(r, 10, 12, false);
        }),
        Column({}, 2, Widget({Fill, 20}, [&](Rect) { check(++calls == 2); }),
               Slot({}, right))));
    check(calls == 2 && right.x == 64 && right.y == 42 && right.w == 146 && right.h == 58);
}
