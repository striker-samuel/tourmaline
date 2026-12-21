// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "ui/commands.h"
#include "ui/workspace.h"
#include <cstdlib>

using namespace editor::ui;
static void check(bool ok) {
    if (!ok)
        std::abort();
}
static void TestSearch() {
    using A = PaletteAction;
    bool seen[size_t(A::Count)]{};
    for (const auto& entry : kPaletteCommands) {
        check(!seen[size_t(entry.action)]);
        seen[size_t(entry.action)] = true;
        check(entry.name[0] && entry.category[0]);
    }
    const auto top = [](const char* query) {
        const auto results = SearchCommands(query, {});
        check(!results.empty());
        return results.front().command->action;
    };
    check(top("  MATERIAL  show ") == A::ShowMaterial);
    check(top("ctrl+shift+c") == A::ExportProject);
    check(top("wrlmp") == A::ShowWorldMap);
    check(top("pivot") == A::ShowTools);
    check(top("redo") == A::Redo);
    check(top("terrain sculpt") == A::ToggleTerrainBrush);
    check(top("point scatter") == A::ToggleScatterBrush);
    check(top("world channels") == A::PaintWorldChannels);
    check(top("transpose") == A::Transpose);
    check(SearchCommands("zzyyxx", {}).empty());
    auto rows = SearchCommands("", {A::ShowWorldMap, A::ShowMaterial});
    check(rows.size() == std::size(kPaletteCommands));
    check(rows[0].command->action == A::ShowWorldMap && rows[1].command->action == A::ShowMaterial);
    rows.resize(3);
    rows[0].unavailable = "Busy";
    check(StepCommand(rows, -1, 1) == 1 && StepCommand(rows, 1, -1) == 2 &&
          StepCommand(rows, 2, 1) == 1);
    rows[1].unavailable = rows[2].unavailable = "Busy";
    check(StepCommand(rows, 1, 1) == -1 && StepCommand({}, -1, 1) == -1);
}

int main() {
    TestSearch();
    // Saved 2452 px layout, with Outliner, Inspector and World Map all
    // beside the viewport. Restoring it at 1920 formerly reset every dock.
    const float saved = 555 + 573 + 568;
    const auto fit = DockSideScale(1920, 0, saved, 12, 240);
    check(fit > 0 && 1920 - 12 - saved * fit >= 240);
    check(DockSideScale(2452, 0, saved, 12, 240) == 1);
    check(DockSideScale(648, 1080, 490, 4, 160) < 1);
    check(DockSideScale(0, 100, 0, 4, 160) == 1);
    for (float w : {180.f, 540.f, 780.f, 910.f, 1280.f, 1920.f, 3840.f}) {
        const auto b = ToolbarSlots({-23, 20, w, 48});
        check(b.tools.x + b.tools.w <= b.more.x && b.more.x + b.more.w <= b.search.x);
        check(b.search.x + b.search.w <= w - 23 && b.search.w >= 34);
        const auto rail = PanelWidths(w);
        check((1.f - rail.left) * (1.f - rail.right) >= .479f);
    }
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
    Render({0, 0, 500, 46},
           Row({},
               8,
               Row({Fit, 46}, 3, Slot({49, 46}, left), Slot({49, 46}, middle)),
               Slot({}, last)));
    check(left.x == 0 && middle.x == 52 && last.x == 109 && last.w == 391);
    int calls = 0;
    Rect right;
    Render(
        {10, 20, 200, 80},
        Row({},
            4,
            Widget({50, Fill},
                   [&](Rect r) {
                       check(r.x == 10 && r.w == 50 && r.h == 80);
                       ++calls;
                       ArrangeWorkspace(r, 10, 12, false);
                   }),
            Column(
                {}, 2, Widget({Fill, 20}, [&](Rect) { check(++calls == 2); }), Slot({}, right))));
    check(calls == 2 && right.x == 64 && right.y == 42 && right.w == 146 && right.h == 58);
}
