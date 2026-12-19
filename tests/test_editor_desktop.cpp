// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_desktop.h"
#include "editor_property_form.h"
#include "editor_workspace.h"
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
    desktop.Hide();
    desktop.Layout(true, 30, 30);
    REQUIRE(!desktop.Left() && !desktop.Right());
    using editor::Workspace;
    Workspace workspace;
    REQUIRE(workspace.Attach(window));
    bool flags[Workspace::Count]{};
    Workspace::Flags visible{};
    for (int i = 0; i < Workspace::Count; ++i) {
        flags[i] = true;
        visible[i] = &flags[i];
    }
    auto layout = [&](bool enabled = true) {
        workspace.Arrange(visible, {0, 40, 1200, 762}, enabled, false);
    };
    workspace.Toolbar(true, 1, true);
    workspace.Status("Testing", true, .5f);
    layout();
    REQUIRE(FindWindowExW(owner, nullptr, TOOLBARCLASSNAMEW, nullptr));
    REQUIRE(FindWindowExW(owner, nullptr, WC_TABCONTROLW, nullptr));
    REQUIRE(FindWindowExW(owner, nullptr, STATUSCLASSNAMEW, nullptr));
    REQUIRE(workspace.Draw(Workspace::Inspector) && !workspace.Draw(Workspace::Material));
    const auto viewport = workspace.Stage();
    REQUIRE(viewport.x > 0 && viewport.w >= 270 && viewport.h > 100);
    auto inspector = workspace.Body(Workspace::Inspector);
    REQUIRE(inspector.usable() && inspector.x > viewport.x + viewport.w);
    workspace.Focus(Workspace::Material);
    layout();
    REQUIRE(!workspace.Draw(Workspace::Inspector) && workspace.Draw(Workspace::Material));
    workspace.MoveTool(Workspace::Inspector, Workspace::Left);
    layout();
    REQUIRE(workspace.Body(Workspace::Inspector).x == 0 && workspace.Draw(Workspace::Inspector));
    workspace.MoveTool(Workspace::Inspector, Workspace::Detached);
    layout();
    REQUIRE(workspace.Draw(Workspace::Inspector) && !workspace.Body(Workspace::Inspector).usable());
    const auto saved = workspace.Save();
    workspace.Reset();
    workspace.Restore(saved);
    REQUIRE(saved == workspace.Save());
    workspace.Restore("95 -32 876");
    REQUIRE(saved == workspace.Save());
    layout(false);
    REQUIRE(workspace.Stage().w == 1200 && !workspace.Body(Workspace::Assets).usable());
    workspace.Reset();
    layout();
    REQUIRE(workspace.Body(Workspace::Inspector).x == inspector.x);
    {
        editor::PropertyForm form;
        REQUIRE(form.Attach(owner));
        float value = 1;
        bool flag = false;
        int choice = 0;
        auto update = [&](unsigned node) {
            form.Begin(window, node);
            form.Push("camera");
            bool edited = form.Number("Near", &value, .1f, .01f, 10, "Clip distance");
            form.Check("Lock", &flag, nullptr);
            form.Combo("Type", &choice, "Perspective\0Ortho\0", nullptr);
            form.Pop();
            form.End();
            return edited;
        };
        REQUIRE(!update(0));
        HWND edit = FindWindowExW(owner, nullptr, L"Edit", nullptr);
        REQUIRE(edit);
        SetWindowTextW(edit, L"25");
        SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
        REQUIRE(update(0) && value == 10);
        REQUIRE(!update(0));
        SetWindowTextW(edit, L"2.5");
        SendMessageW(edit, WM_KEYDOWN, VK_ESCAPE, 0);
        REQUIRE(!update(0) && value == 10);
        SetWindowTextW(edit, L"NaN");
        SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
        REQUIRE(!update(0) && value == 10);
        auto lock = FindWindowExW(owner, nullptr, L"Button", L"Lock");
        REQUIRE(lock);
        SendMessageW(lock, BM_CLICK, 0, 0);
        update(0);
        REQUIRE(flag);
        auto combo = FindWindowExW(owner, nullptr, L"ComboBox", nullptr);
        REQUIRE(combo);
        SendMessageW(combo, CB_SETCURSEL, 1, 0);
        SendMessageW(owner, WM_COMMAND, MAKEWPARAM(0, CBN_SELCHANGE), LPARAM(combo));
        update(0);
        REQUIRE(choice == 1);
        SetWindowTextW(edit, L"2.5");
        SendMessageW(edit, WM_KEYDOWN, VK_RETURN, 0);
        REQUIRE(!update(1) && value == 10);
    }
    workspace.Detach();
    REQUIRE(!FindWindowExW(owner, nullptr, WC_TABCONTROLW, nullptr));
    desktop.Detach();
    REQUIRE(!GetMenu(owner) && !IsWindow(pane));
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
