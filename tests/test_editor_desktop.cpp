// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_desktop.h"
#include "editor_graph_canvas.h"
#include "editor_map_canvas.h"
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
        float savedValue = 0;
        int choice = 0;
        auto update = [&](unsigned node) {
            form.Begin(window, node);
            form.Push("camera");
            if (form.Action("Save"))
                savedValue = value;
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
        edit = FindWindowExW(owner, nullptr, L"Edit", nullptr);
        auto save = FindWindowExW(owner, nullptr, L"Button", L"Save");
        REQUIRE(edit && save);
        SetWindowTextW(edit, L"3.5");
        SendMessageW(owner, WM_COMMAND, MAKEWPARAM(0, EN_KILLFOCUS), LPARAM(edit));
        SendMessageW(save, BM_CLICK, 0, 0);
        REQUIRE(update(1) && value == 3.5f && savedValue == 0);
        REQUIRE(!update(1) && savedValue == 3.5f);
    }
    {
        namespace native = editor::native;
        using namespace editor::graphui;
        native::Attach(window);
        bool show = true;
        tour::Document graph;
        graph.nodes[1] = {1, "Emitter", {{"out", "float", tour::PortDirection::Output}}};
        graph.nodes[2] = {2, "Sprites", {{"in", "float", tour::PortDirection::Input}}};
        CanvasState canvas;
        canvas.positions = {{1, {30, 40}}, {2, {400, 40}}};
        int undo = 0;
        HWND host{};
        auto frame = [&]() {
            native::FrameStart(false);
            if (!native::Begin("Graph", &show, 920, 540, 280, {0, 0, 920, 540}))
                return false;
            host = HWND(native::Owner());
            DrawCanvas(graph, canvas, "test", {-1, -1}, [&]() { ++undo; });
            native::End();
            native::FrameEnd();
            return true;
        };
        REQUIRE(frame() && host);
        HWND surface = FindWindowExW(host, nullptr, L"Tourmaline.Tool", nullptr);
        HWND view = FindWindowExW(surface, nullptr, L"Tourmaline.Canvas", nullptr);
        REQUIRE(surface && view);
        auto clickCanvas = [&](int x, int y) {
            SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(x, y));
            SendMessageW(view, WM_LBUTTONUP, 0, MAKELPARAM(x, y));
        };
        clickCanvas(80, 85);
        REQUIRE(frame() && frame() && canvas.selectedNode == 1);
        auto clickTool = [&](const wchar_t* text) {
            HWND h = FindWindowExW(surface, nullptr, L"Button", text);
            if (!h)
                return false;
            SendMessageW(h, BM_CLICK, 0, 0);
            return frame();
        };
        REQUIRE(clickTool(L"+ Box") && canvas.annotations.size() == 1 && undo == 1);
        REQUIRE(clickTool(L"Isolate") && canvas.hidden.contains(2));
        REQUIRE(frame() && clickTool(L"Show all") && canvas.hidden.empty());
        REQUIRE(clickTool(L"Simple") && canvas.Mode(1) == Plugs::Simple);
        REQUIRE(clickTool(L"+ Note") && canvas.editBox == -2);
        REQUIRE(canvas.annotations.size() == 1 && undo == 1);
        SendMessageW(host, WM_CLOSE, 0, 0);
        REQUIRE(!frame() && !show);
        native::FrameStart(false);
        bool modal = true;
        REQUIRE(native::BeginModal("Task", modal, 600, 400));
        auto dialog = HWND(native::Owner());
        REQUIRE(!IsWindowEnabled(owner) && native::Blocking());
        auto& page = *editor::PropertyForm::Current();
        page.Progress(.25f);
        page.Readonly("log", "Test\nSecond line", true);
        char filter[64]{};
        auto list = [&]() {
            page.Filter("Search", filter, sizeof filter);
            return page.List(
                "actions", {{"Name", 200}}, {{"one", {"First"}}, {"two", {"Second"}}}, 5, true);
        };
        REQUIRE(!list().changed);
        page.Swatch("Color", 0x112233);
        native::End();
        native::FrameEnd();
        auto formControl = FindWindowExW(dialog, nullptr, L"STATIC", nullptr);
        auto listControl = FindWindowExW(formControl, nullptr, WC_LISTVIEWW, nullptr);
        auto search = FindWindowExW(formControl, nullptr, L"EDIT", nullptr);
        while (search && (GetWindowLongPtrW(search, GWL_STYLE) & ES_READONLY))
            search = FindWindowExW(formControl, search, L"EDIT", nullptr);
        REQUIRE(listControl && search && ListView_GetItemCount(listControl) == 2);
        auto sync = [&]() {
            native::FrameStart(false);
            if (!native::BeginModal("Task", modal, 600, 400))
                return native::Selection{};
            auto event = list();
            native::End();
            native::FrameEnd();
            return event;
        };
        SetWindowTextW(search, L"input");
        SendMessageW(search, WM_KEYDOWN, VK_DOWN, 0);
        sync();
        REQUIRE(std::string(filter) == "input");
        SendMessageW(search, WM_KEYDOWN, VK_RETURN, 0);
        auto chosen = sync();
        REQUIRE(chosen.activate && chosen.key == "two" && sync().selected == "two");
        REQUIRE(!sync().activate);
        SendMessageW(dialog, WM_CLOSE, 0, 0);
        native::FrameStart(false);
        REQUIRE(!native::BeginModal("Task", modal, 600, 400) && !modal);
        native::FrameEnd();
        REQUIRE(IsWindowEnabled(owner) && !native::Blocking());
        namespace map = editor::mapui;
        map::State state;
        state.tool = map::Tool::Pin;
        bool painting = false, showMap = true, escaped = false;
        auto mapFrame = [&]() {
            native::FrameStart(false);
            if (!native::Begin("Map", &showMap, 920, 540, 280, {0, 0, 920, 540}))
                return false;
            host = HWND(native::Owner());
            map::Canvas c{state};
            const map::Bounds bounds{{-200, -200}, {200, 200}};
            bool drawn = c.begin(bounds, {0, 0});
            if (drawn) {
                auto sample = [](glm::vec2 p) { return p.x + p.y; };
                map::relief(
                    c, bounds, -400, 400, std::nullopt, sample, [](glm::vec2, glm::vec3 color) {
                        return color;
                    });
                c.grid();
                c.camera({0, 0}, {1, 0});
                c.finish({0, 0}, [&](glm::vec2 p) { return std::optional<float>(sample(p)); });
                painting = c.painting;
                escaped = c.input.escape;
            }
            native::End();
            native::FrameEnd();
            return drawn;
        };
        REQUIRE(mapFrame());
        surface = FindWindowExW(host, nullptr, L"Tourmaline.Tool", nullptr);
        view = FindWindowExW(surface, nullptr, L"Tourmaline.Canvas", nullptr);
        REQUIRE(surface && view);
        clickCanvas(80, 85);
        REQUIRE(mapFrame() && mapFrame() && state.pin);
        const auto pin = state.pin;
        SendMessageW(view, WM_LBUTTONDOWN, MK_LBUTTON, MAKELPARAM(65, 65));
        SendMessageW(view, WM_MOUSEMOVE, MK_LBUTTON, MAKELPARAM(140, 90));
        SendMessageW(view, WM_LBUTTONUP, 0, MAKELPARAM(65, 65));
        REQUIRE(mapFrame() && mapFrame() && state.pin == pin);
        state.tool = map::Tool::Sculpt;
        clickCanvas(80, 85);
        REQUIRE(mapFrame() && painting);
        REQUIRE(mapFrame() && !painting);
        SendMessageW(view, WM_KEYDOWN, VK_ESCAPE, 0);
        REQUIRE(mapFrame() && escaped);
        REQUIRE(mapFrame() && !escaped);
        native::Detach();
        REQUIRE(!IsWindow(host) && !IsWindow(view));
    }
    workspace.Detach();
    REQUIRE(!FindWindowExW(owner, nullptr, WC_TABCONTROLW, nullptr));
    desktop.Detach();
    REQUIRE(!GetMenu(owner) && !IsWindow(pane));
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}
