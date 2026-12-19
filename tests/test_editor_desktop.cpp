// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_desktop.h"
#include <Windows.h>

#include <CommCtrl.h>
#include <SDL3/SDL.h>
#include <cstdio>

#define REQUIRE(x)                                                                                 \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            std::fprintf(stderr, "line %d: %s\n", __LINE__, #x);                                   \
            return 1;                                                                              \
        }                                                                                          \
    } while (false)

int main() {
    using editor::Desktop;
    REQUIRE(SDL_Init(SDL_INIT_VIDEO));
    auto window = SDL_CreateWindow("Desktop test", 1230, 850, SDL_WINDOW_HIDDEN);
    REQUIRE(window);
    HWND owner = HWND(SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    Desktop desktop;
    REQUIRE(desktop.Attach(window));
    bool checked = false;
    auto build = [&](bool blocked, bool enabled) {
        desktop.BeginFrame(blocked);
        desktop.BeginMenu("Window");
        desktop.MenuItem("Lab", nullptr, &checked, enabled);
        desktop.EndMenu();
        desktop.Publish();
    };
    build(false, true);
    auto menu = GetMenu(owner);
    REQUIRE(menu && GetMenuItemCount(menu) == 1);
    auto id = GetMenuItemID(GetSubMenu(menu, 0), 0);
    REQUIRE(id != UINT(-1));
    build(false, true);
    REQUIRE(menu == GetMenu(owner));
    SendMessageW(owner, WM_COMMAND, id, 0);
    REQUIRE(!checked);
    build(false, true);
    REQUIRE(checked);
    build(true, true);
    SendMessageW(owner, WM_COMMAND, id, 0);
    build(false, true);
    REQUIRE(checked);
    SendMessageW(owner, WM_COMMAND, id, 0);
    build(false, false);
    REQUIRE(checked);
    desktop.ShowLab();
    desktop.Layout(true, 30, 30);
    auto pane = FindWindowExW(owner, nullptr, L"Tourmaline.NativeDock", nullptr);
    REQUIRE(pane && desktop.Right() > 0 && !desktop.Left());
    auto click = [&](const wchar_t* name) {
        HWND button = FindWindowExW(pane, nullptr, L"Button", name);
        if (button)
            SendMessageW(button, BM_CLICK, 0, 0);
        return button != nullptr;
    };
    REQUIRE(click(L"Pause") && desktop.control.paused);
    REQUIRE(click(L"Step 1/60 s") && desktop.control.step);
    REQUIRE(click(L"Restart simulation") && desktop.control.reset);
    desktop.SetDock(Desktop::Dock::Floating);
    desktop.Layout(true, 30, 30);
    REQUIRE(!desktop.Left() && !desktop.Right() && GetWindow(pane, GW_OWNER) == owner);
    desktop.SetDock(Desktop::Dock::Left);
    desktop.Layout(true, 30, 30);
    REQUIRE(desktop.Left() > 0 && !desktop.Right() && IsChild(owner, pane));
    desktop.ShowTree();
    auto tree = FindWindowExW(pane, nullptr, WC_TREEVIEWW, nullptr);
    auto refresh = [&](unsigned revision) {
        desktop.Tree(
            window,
            revision,
            3,
            1,
            [&](unsigned n) { return n == 2 && !revision ? std::string{} : std::to_string(n); },
            [](unsigned i) { return i ? 0 : -1; });
    };
    refresh(0);
    REQUIRE(tree && TreeView_GetCount(tree) == 2 && desktop.TakeSelection() == -1);
    refresh(1);
    REQUIRE(TreeView_GetCount(tree) == 3);
    TreeView_SelectItem(tree, TreeView_GetRoot(tree));
    REQUIRE(desktop.TakeSelection() == 0);
    desktop.Detach();
    REQUIRE(!GetMenu(owner) && !IsWindow(pane));
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
