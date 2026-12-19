// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#ifdef _WIN32
#include "editor_app.h"
#include "editor_property_form.h"
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_video.h>
#include <algorithm>
#include <filesystem>
#include <unordered_set>
#include <utility>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <CommCtrl.h>
#include <windowsx.h>

namespace editor {
namespace {
constexpr wchar_t PanelClass[] = L"Tourmaline.NativeTool";
enum Widget { Filter = 1, NonDag, Build, Tree, Clear, Copy, LogText, CountText };
std::wstring Wide(std::string_view text) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    std::wstring out(n, 0);
    if (n)
        MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), out.data(), n);
    return out;
}
struct Key {
    enum Kind {
        None,
        Node,
        Sun,
        World,
        Profile,
        Camera,
        Material,
        Image,
        Terrain,
        Folder
    } kind = None;
    unsigned id = 0;
    bool operator==(const Key&) const = default;
};
Key NonDagKey(int type, unsigned id) {
    return {type == 0   ? Key::Image
            : type == 1 ? Key::Material
            : type == 2 ? Key::Terrain
                        : Key::Sun,
            id};
}
struct Panel {
    HWND window = nullptr;
    bool floating = false, close = false;
    HWND Child(int id) const {
        return GetDlgItem(window, id);
    }
    HWND Add(int id, const wchar_t* type, const wchar_t* caption, DWORD style) {
        auto child = CreateWindowExW(0,
                                     type,
                                     caption,
                                     WS_CHILD | WS_VISIBLE | style,
                                     0,
                                     0,
                                     1,
                                     1,
                                     window,
                                     HMENU(INT_PTR(id)),
                                     GetModuleHandleW(nullptr),
                                     nullptr);
        if (child)
            SendMessageW(child, WM_SETFONT, WPARAM(GetStockObject(DEFAULT_GUI_FONT)), 0);
        return child;
    }
    void Layout(HWND owner,
                Workspace::Rect r,
                bool detach,
                bool enabled,
                bool blocked,
                bool& visible) {
        if (std::exchange(close, false))
            visible = false;
        if (!visible || !enabled || (!detach && !r.usable())) {
            if (GetWindowLongPtrW(window, GWL_STYLE) & WS_VISIBLE)
                ShowWindow(window, SW_HIDE);
            return;
        }
        if (bool(IsWindowEnabled(window)) == blocked)
            EnableWindow(window, !blocked);
        if (floating != detach) {
            ShowWindow(window, SW_HIDE);
            const DWORD scrolling = GetWindowLongW(window, GWL_STYLE) & WS_VSCROLL;
            if (detach) {
                SetParent(window, nullptr);
                SetWindowLongPtrW(window,
                                  GWL_STYLE,
                                  scrolling | WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME |
                                      WS_CLIPCHILDREN);
                SetWindowLongPtrW(window, GWLP_HWNDPARENT, LONG_PTR(owner));
                RECT bounds{};
                GetWindowRect(owner, &bounds);
                SetWindowPos(window,
                             HWND_TOP,
                             bounds.left + 100,
                             bounds.top + 120,
                             500,
                             540,
                             SWP_FRAMECHANGED | SWP_NOACTIVATE);
            } else {
                SetWindowLongPtrW(
                    window, GWL_STYLE, scrolling | WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN);
                SetParent(window, owner);
                SetWindowPos(window,
                             nullptr,
                             r.x,
                             r.y,
                             r.w,
                             r.h,
                             SWP_FRAMECHANGED | SWP_NOZORDER | SWP_NOACTIVATE);
            }
            floating = detach;
        }
        if (!floating) {
            RECT old{};
            GetWindowRect(window, &old);
            MapWindowPoints(nullptr, owner, reinterpret_cast<POINT*>(&old), 2);
            if (old.left != r.x || old.top != r.y || old.right - old.left != r.w ||
                old.bottom - old.top != r.h)
                MoveWindow(window, r.x, r.y, r.w, r.h, TRUE);
        }
        if (!(GetWindowLongPtrW(window, GWL_STYLE) & WS_VISIBLE))
            ShowWindow(window, SW_SHOWNA);
    }
    void Resize(bool hierarchy) {
        RECT r{};
        GetClientRect(window, &r);
        int h = MulDiv(26, GetDpiForWindow(window), 96);
        const int gap = 4, w = std::max(1, int(r.right) - 2 * gap);
        auto place = [&](int id, int x, int y, int width, int height) {
            if (auto c = Child(id))
                MoveWindow(c, x + gap, y + gap, std::max(1, width), std::max(1, height), TRUE);
        };
        if (hierarchy) {
            place(Filter, 0, 0, w, h);
            place(NonDag, 0, h + gap, w / 2, h);
            place(Build, w / 2, h + gap, w / 2, h);
            place(Tree, 0, 2 * (h + gap), w, int(r.bottom) - 2 * h - 4 * gap);
        } else {
            place(Clear, 0, 0, 70, h);
            place(Copy, 74, 0, 78, h);
            place(CountText, 160, 4, w - 160, h);
            place(LogText, 0, h + gap, w, int(r.bottom) - h - 3 * gap);
        }
    }
};
} // namespace
struct EditorApp::NativeTools {
    HWND owner = nullptr, tree = nullptr;
    Panel outliner, console, inspector, material, options;
    PropertyForm form, materialForm, optionsForm;
    bool updating = false, rebuild = true, openBuild = false, clear = false, toggle = false;
    bool ctrl = false, shift = false;
    Key pending{}, selected{}, drag{}, drop{}, from{};
    const void* world = nullptr;
    uint64_t revision = 0;
    size_t nodes = 0, images = 0, materials = 0;
    std::string exports;
    std::vector<Key> keys;
    std::vector<std::string> lines;
    std::vector<HTREEITEM> handles;
    std::unordered_set<unsigned> highlighted;
    Key Read(HTREEITEM item) const {
        if (!item)
            return {};
        TVITEMW info{};
        info.hItem = item;
        info.mask = TVIF_PARAM;
        if (!SendMessageW(tree, TVM_GETITEMW, 0, LPARAM(&info)) ||
            size_t(info.lParam) >= keys.size())
            return {};
        return keys[size_t(info.lParam)];
    }
    HTREEITEM Hit() const {
        TVHITTESTINFO hit{};
        GetCursorPos(&hit.pt);
        ScreenToClient(tree, &hit.pt);
        return TreeView_HitTest(tree, &hit);
    }
    void Pick(Key key) {
        if (key.kind == Key::None || key.kind == Key::Folder)
            return;
        pending = key;
        ctrl = GetKeyState(VK_CONTROL) < 0;
        shift = GetKeyState(VK_SHIFT) < 0;
    }
    static LRESULT CALLBACK Proc(HWND hwnd, UINT m, WPARAM w, LPARAM l) {
        if (m == WM_NCCREATE)
            SetWindowLongPtrW(
                hwnd, GWLP_USERDATA, LONG_PTR(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
        auto self = reinterpret_cast<NativeTools*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self)
            return DefWindowProcW(hwnd, m, w, l);
        auto& t = *self;
        bool hierarchy = hwnd == t.outliner.window || GetDlgCtrlID(hwnd) == 901;
        bool properties = hwnd == t.inspector.window || GetDlgCtrlID(hwnd) == 903;
        bool material = hwnd == t.material.window || GetDlgCtrlID(hwnd) == 904;
        bool options = hwnd == t.options.window || GetDlgCtrlID(hwnd) == 905;
        auto& panel = options      ? t.options
                      : material   ? t.material
                      : properties ? t.inspector
                      : hierarchy  ? t.outliner
                                   : t.console;
        switch (m) {
        case WM_SIZE:
            if (panel.window && !properties && !material && !options)
                panel.Resize(hierarchy);
            return 0;
        case WM_CLOSE:
            panel.close = true;
            return 0;
        case WM_COMMAND:
            if (LOWORD(w) == Filter && HIWORD(w) == EN_CHANGE)
                t.rebuild = true;
            if (HIWORD(w) == BN_CLICKED) {
                switch (LOWORD(w)) {
                case NonDag:
                    t.toggle = true;
                    break;
                case Build:
                    t.openBuild = true;
                    break;
                case Clear:
                    t.clear = true;
                    break;
                case Copy: {
                    auto edit = panel.Child(LogText);
                    DWORD start = 0, end = 0;
                    SendMessageW(edit, EM_GETSEL, WPARAM(&start), LPARAM(&end));
                    SendMessageW(edit, EM_SETSEL, 0, -1);
                    SendMessageW(edit, WM_COPY, 0, 0);
                    SendMessageW(edit, EM_SETSEL, start, end);
                    break;
                }
                }
            }
            return 0;
        case WM_NOTIFY: {
            auto header = reinterpret_cast<NMHDR*>(l);
            if (t.updating || header->hwndFrom != t.tree)
                break;
            if (header->code == TVN_SELCHANGEDW) {
                auto info = reinterpret_cast<NMTREEVIEWW*>(l);
                if (info->action == TVC_BYKEYBOARD)
                    t.Pick(t.Read(info->itemNew.hItem));
            } else if (header->code == NM_CLICK) {
                TVHITTESTINFO hit{};
                GetCursorPos(&hit.pt);
                ScreenToClient(t.tree, &hit.pt);
                auto item = TreeView_HitTest(t.tree, &hit);
                if (item && (hit.flags & TVHT_ONITEM))
                    t.Pick(t.Read(item));
            } else if (header->code == TVN_BEGINDRAGW) {
                auto k = t.Read(reinterpret_cast<NMTREEVIEWW*>(l)->itemNew.hItem);
                if (k.kind == Key::Node) {
                    t.drag = k;
                    SetCapture(hwnd);
                }
            } else if (header->code == NM_CUSTOMDRAW) {
                auto draw = reinterpret_cast<NMTVCUSTOMDRAW*>(l);
                if (draw->nmcd.dwDrawStage == CDDS_PREPAINT)
                    return CDRF_NOTIFYITEMDRAW;
                if (draw->nmcd.dwDrawStage == CDDS_ITEMPREPAINT &&
                    size_t(draw->nmcd.lItemlParam) < t.keys.size()) {
                    auto key = t.keys[size_t(draw->nmcd.lItemlParam)];
                    if (key.kind == Key::Node && t.highlighted.contains(key.id)) {
                        draw->clrText = GetSysColor(COLOR_HIGHLIGHTTEXT);
                        draw->clrTextBk = GetSysColor(COLOR_HIGHLIGHT);
                    }
                }
                return CDRF_DODEFAULT;
            }
            break;
        }
        case WM_MOUSEMOVE:
            if (t.drag.kind == Key::Node)
                TreeView_SelectDropTarget(t.tree, t.Hit());
            return 0;
        case WM_LBUTTONUP:
            if (t.drag.kind == Key::Node) {
                t.from = t.drag;
                t.drop = t.Read(t.Hit());
                ReleaseCapture();
            }
            return 0;
        case WM_CAPTURECHANGED:
            if (t.tree)
                TreeView_SelectDropTarget(t.tree, nullptr);
            t.drag = {};
            return 0;
        }
        return DefWindowProcW(hwnd, m, w, l);
    }
    bool Attach(SDL_Window* window) {
        owner = HWND(SDL_GetPointerProperty(
            SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
        WNDCLASSEXW wc{sizeof(wc)};
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.lpfnWndProc = Proc;
        wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
        wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
        wc.lpszClassName = PanelClass;
        if (!owner || (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS))
            return false;
        auto create = [&](Panel& p, int id, const wchar_t* label) {
            p.window = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_CONTROLPARENT,
                                       PanelClass,
                                       label,
                                       WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS |
                                           (id >= 903 ? WS_VSCROLL : 0),
                                       0,
                                       0,
                                       1,
                                       1,
                                       owner,
                                       HMENU(INT_PTR(id)),
                                       wc.hInstance,
                                       this);
            return p.window != nullptr;
        };
        if (!create(outliner, 901, L"Outliner") || !create(console, 902, L"Console") ||
            !create(inspector, 903, L"Inspector") || !form.Attach(inspector.window) ||
            !create(material, 904, L"Material") || !materialForm.Attach(material.window) ||
            !create(options, 905, L"Options") || !optionsForm.Attach(options.window))
            return false;
        auto search = outliner.Add(Filter, L"EDIT", L"", WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL);
        if (!search || !outliner.Add(NonDag, L"BUTTON", L"Non-DAG", BS_CHECKBOX) ||
            !outliner.Add(Build, L"BUTTON", L"Build / Export", BS_PUSHBUTTON))
            return false;
        SendMessageW(search, EM_SETCUEBANNER, TRUE, LPARAM(L"Filter scene..."));
        SendMessageW(search, EM_SETLIMITTEXT, 127, 0);
        tree = outliner.Add(Tree,
                            WC_TREEVIEWW,
                            L"",
                            TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT | TVS_SHOWSELALWAYS |
                                WS_TABSTOP | WS_BORDER);
        if (!tree || !console.Add(Clear, L"BUTTON", L"Clear", BS_PUSHBUTTON) ||
            !console.Add(Copy, L"BUTTON", L"Copy all", BS_PUSHBUTTON) ||
            !console.Add(CountText, L"STATIC", L"", SS_LEFT) ||
            !console.Add(LogText,
                         L"EDIT",
                         L"",
                         WS_HSCROLL | WS_VSCROLL | ES_AUTOHSCROLL | ES_AUTOVSCROLL | ES_MULTILINE |
                             ES_READONLY | WS_BORDER))
            return false;
        SendMessageW(tree, CCM_SETUNICODEFORMAT, TRUE, 0);
        outliner.Resize(true);
        console.Resize(false);
        return true;
    }
    ~NativeTools() {
        optionsForm = {};
        if (options.window)
            DestroyWindow(options.window);
        materialForm = {};
        if (material.window)
            DestroyWindow(material.window);
        form = {};
        if (inspector.window)
            DestroyWindow(inspector.window);
        if (console.window)
            DestroyWindow(console.window);
        if (outliner.window)
            DestroyWindow(outliner.window);
    }
    void LogView(EditorApp& app) {
        if (std::exchange(clear, false))
            app.m_consoleLines.clear();
        if (lines == app.m_consoleLines)
            return;
        auto edit = console.Child(LogText);
        DWORD begin = 0, end = 0;
        SendMessageW(edit, EM_GETSEL, WPARAM(&begin), LPARAM(&end));
        SCROLLINFO si{sizeof(si), SIF_ALL};
        GetScrollInfo(edit, SB_VERT, &si);
        bool follow = si.nPos + int(si.nPage) >= si.nMax && begin == end;
        int first = int(SendMessageW(edit, EM_GETFIRSTVISIBLELINE, 0, 0));
        lines = app.m_consoleLines;
        std::string text;
        for (auto& line : lines)
            text += line + "\r\n";
        SetWindowTextW(edit, Wide(text).c_str());
        if (follow)
            SendMessageW(edit, WM_VSCROLL, SB_BOTTOM, 0);
        else {
            SendMessageW(edit, EM_SETSEL, begin, end);
            SendMessageW(edit, EM_LINESCROLL, 0, first);
        }
        SetWindowTextW(console.Child(CountText),
                       (std::to_wstring(lines.size()) + L" lines").c_str());
    }
    void Hierarchy(EditorApp& app) {
        const auto* scene = app.m_world ? &app.m_world->m_hierarchy : nullptr;
        const auto count = scene ? scene->hierarchy.size() : 0;
        auto& recipes = app.m_projectExportRecipes;
        bool busy = app.m_bakeRunning || app.m_cookRunning || app.m_dccPublishRunning;
        bool project = !app.m_projectRoot.empty();
        if (std::exchange(toggle, false)) {
            app.m_showNonDag = !app.m_showNonDag;
            rebuild = true;
        }
        if (std::exchange(openBuild, false) && project && !busy)
            app.OpenProjectExportWindow();
        auto valid = [&](unsigned id) {
            return id < count && tour::IsLiveSlot(*scene, id) && !app.m_deletedNodes.contains(id);
        };
        std::string profiles = app.m_projectExportGuid;
        for (auto& row : recipes)
            profiles += row.guid + row.name;
        if (world != app.m_world.get() || revision != app.m_sceneChangeRevision || nodes != count ||
            exports != profiles) {
            pending = {};
            from = {};
            drop = {};
            rebuild = true;
            world = app.m_world.get();
            revision = app.m_sceneChangeRevision;
            nodes = count;
            exports = profiles;
        }
        if (from.kind == Key::Node && drop.kind == Key::Node && valid(from.id) && valid(drop.id)) {
            bool cycle = false;
            int p = int(drop.id);
            for (size_t n = 0; p >= 0 && size_t(p) < count && n <= count; ++n) {
                if (unsigned(p) == from.id || n == count) {
                    cycle = true;
                    break;
                }
                p = scene->hierarchy[p].parent;
            }
            if (!cycle && unsigned(scene->hierarchy[from.id].parent) != drop.id) {
                EditCmd cmd{};
                cmd.verb = EditVerb::Parent;
                cmd.node = from.id;
                cmd.node2 = drop.id;
                cmd.beforeParent = uint32_t(scene->hierarchy[from.id].parent);
                app.Do(cmd);
                rebuild = true;
            }
        }
        drop = from = {};
        const auto pick = std::exchange(pending, Key{});
        switch (pick.kind) {
        case Key::Node:
            if (valid(pick.id)) {
                if (shift) {
                    app.m_outlinerOrder.clear();
                    for (auto it = TreeView_GetRoot(tree); it;
                         it = TreeView_GetNextVisible(tree, it)) {
                        auto row = Read(it);
                        if (row.kind == Key::Node)
                            app.m_outlinerOrder.push_back(row.id);
                    }
                    app.SelectRange(pick.id);
                } else if (ctrl)
                    app.ToggleSelection(pick.id);
                else
                    app.SetSelection(pick.id);
            }
            break;
        case Key::Sun:
            app.SelectNonDag(NonDagKind::Sun, 0);
            break;
        case Key::World:
            app.SelectWorldNode();
            break;
        case Key::Camera:
            if (pick.id < app.m_editorCams.size()) {
                auto& view = app.m_viewports[app.m_activeVp];
                view.camIdx = int(pick.id);
                view.boundNode = -1;
            }
            break;
        case Key::Image:
            app.SelectNonDag(NonDagKind::Image, pick.id);
            break;
        case Key::Material:
            app.SelectNonDag(NonDagKind::Material, pick.id);
            break;
        case Key::Terrain:
            app.SelectNonDag(NonDagKind::Terrain, pick.id);
            break;
        case Key::Profile:
            if (pick.id < recipes.size() && !busy) {
                auto guid = recipes[pick.id].guid;
                app.m_showProjectExportWindow = true;
                if (app.m_projectExportDirty && app.m_projectExportGuid != guid)
                    app.m_projectExportStatus =
                        "Save or discard this draft before switching profiles.";
                else if (!app.m_projectExportDirty)
                    app.LoadProjectExportRecipe(guid);
                rebuild = true;
            }
            break;
        default:
            break;
        }
        auto& panel = outliner;
        if (bool(IsWindowEnabled(panel.Child(Build))) != (project && !busy))
            EnableWindow(panel.Child(Build), project && !busy);
        if (bool(SendMessageW(panel.Child(NonDag), BM_GETCHECK, 0, 0)) != app.m_showNonDag)
            SendMessageW(panel.Child(NonDag), BM_SETCHECK, app.m_showNonDag, 0);
        auto materialCount = app.m_world ? app.m_world->materialLocations.size() : 0;
        if (images != app.m_images.size() || materials != materialCount) {
            images = app.m_images.size();
            materials = materialCount;
            rebuild = true;
        }
        updating = true;
        if (rebuild) {
            std::unordered_set<unsigned> expanded;
            for (size_t i = 0; i < keys.size(); ++i)
                if (keys[i].kind == Key::Node &&
                    (TreeView_GetItemState(tree, handles[i], TVIS_EXPANDED) & TVIS_EXPANDED))
                    expanded.insert(keys[i].id);
            wchar_t query[128]{};
            GetWindowTextW(panel.Child(Filter), query, int(std::size(query)));
            const bool filter = *query != 0;
            SendMessageW(tree, WM_SETREDRAW, FALSE, 0);
            TreeView_DeleteAllItems(tree);
            handles.clear();
            keys.clear();
            auto add = [&](HTREEITEM parent, Key key, std::string label) -> HTREEITEM {
                auto title = Wide(label);
                if (filter && key.kind != Key::Folder &&
                    FindNLSStringEx(LOCALE_NAME_USER_DEFAULT,
                                    FIND_FROMSTART | NORM_IGNORECASE,
                                    title.c_str(),
                                    -1,
                                    query,
                                    -1,
                                    nullptr,
                                    nullptr,
                                    nullptr,
                                    0) < 0)
                    return nullptr;
                TVINSERTSTRUCTW item{};
                item.hParent = parent ? parent : TVI_ROOT;
                item.hInsertAfter = TVI_LAST;
                item.item.mask = TVIF_TEXT | TVIF_PARAM;
                item.item.lParam = LPARAM(keys.size());
                item.item.pszText = title.data();
                auto handle = HTREEITEM(SendMessageW(tree, TVM_INSERTITEMW, 0, LPARAM(&item)));
                if (handle) {
                    keys.push_back(key);
                    handles.push_back(handle);
                }
                return handle;
            };
            if (project) {
                auto root = add(nullptr, {Key::Folder}, "Export settings");
                for (unsigned i = 0; i < recipes.size(); ++i) {
                    const auto& row = recipes[i];
                    add(root,
                        {Key::Profile, i},
                        std::filesystem::path(row.name).stem().string() +
                            (row.guid == app.m_projectExportGuid ? " [active]" : ""));
                }
                TreeView_Expand(tree, root, TVE_EXPAND);
            }
            if (scene) {
                add(nullptr, {Key::Sun}, "Sun [environment]");
                add(nullptr, {Key::World}, "World [globals]");
                // Walk hierarchy order, including parents created after their children.
                std::vector<std::pair<unsigned, HTREEITEM>> stack;
                for (size_t n = count; n > 0; --n)
                    if (scene->hierarchy[n - 1].parent < 0)
                        stack.emplace_back(unsigned(n - 1), nullptr);
                while (!stack.empty()) {
                    auto [id, parent] = stack.back();
                    stack.pop_back();
                    if (!valid(id))
                        continue;
                    std::string name = tour::getNodeName(*scene, int(id));
                    if (name.empty())
                        name = "Node " + std::to_string(id);
                    if (auto light = app.FindNodeLight(id)) {
                        using Type = tour::SceneLight::Type;
                        name += light->type == Type::Sun           ? " [sun]"
                                : light->type == Type::Directional ? " [directional]"
                                : light->type == Type::Spot        ? " [spot]"
                                                                   : " [point]";
                    }
                    if (FindCamera(*scene, id))
                        name += " [camera]";
                    if (FindCubemap(*scene, id))
                        name += " [cube]";
                    if (FindGiVolume(*scene, id))
                        name += " [GI]";
                    if (FindMesh(*scene, id))
                        name += " [mesh]";
                    if (app.IsRefPlaceholder(id))
                        name += " [ref]";
                    else if (IsLocatorNode(*scene, id))
                        name += " [locator]";
                    if (tour::IsStaticSubtreeRoot(*scene, int(id)))
                        name += " [static]";
                    if (!tour::IsVisibleNode(*scene, int(id)))
                        name += " [hidden]";
                    bool disabled = app.m_disabledRefRoots.contains(id);
                    if (disabled)
                        name += " [reference disabled]";
                    auto handle = add(filter ? nullptr : parent, {Key::Node, id}, name);
                    if (disabled)
                        continue;
                    auto start = stack.size();
                    for (int i = scene->hierarchy[id].firstChild; i >= 0 && size_t(i) < count;
                         i = scene->hierarchy[i].nextSibling)
                        stack.emplace_back(unsigned(i), handle);
                    std::reverse(stack.begin() + start, stack.end());
                }
            }
            if (app.m_showNonDag) {
                std::vector<NonDagEntry> entries;
                app.CollectNonDagEntries(entries);
                auto root = add(nullptr, {Key::Folder}, "Non-DAG");
                for (auto& e : entries)
                    add(root, NonDagKey(int(e.kind), e.index), e.label);
                for (unsigned i = 0; i < app.m_editorCams.size(); ++i)
                    add(root, {Key::Camera, i}, "[editor] " + app.m_editorCams[i].name);
                TreeView_Expand(tree, root, TVE_EXPAND);
            }
            for (size_t i = 0; i < keys.size(); ++i)
                if (keys[i].kind == Key::Node && expanded.contains(keys[i].id))
                    TreeView_Expand(tree, handles[i], TVE_EXPAND);
            SendMessageW(tree, WM_SETREDRAW, TRUE, 0);
            InvalidateRect(tree, nullptr, TRUE);
        }
        Key target{};
        if (app.m_worldSelected)
            target = {Key::World};
        else if (app.m_nonDagSel.valid)
            target = NonDagKey(int(app.m_nonDagSel.kind), app.m_nonDagSel.index);
        else if (valid(app.m_selected))
            target = {Key::Node, app.m_selected};
        if (rebuild || target != selected || app.m_revealNode != UINT32_MAX ||
            pick.kind == Key::Node) {
            selected = target;
            auto it = std::find(keys.begin(), keys.end(), target);
            auto handle = it == keys.end() ? nullptr : handles[size_t(it - keys.begin())];
            TreeView_SelectItem(tree, handle);
            if (handle)
                TreeView_EnsureVisible(tree, handle);
            app.m_revealNode = UINT32_MAX;
        }
        if (rebuild || highlighted.size() != app.m_selection.size() ||
            !std::all_of(app.m_selection.begin(), app.m_selection.end(), [&](unsigned i) {
                return highlighted.contains(i);
            })) {
            highlighted.clear();
            highlighted.insert(app.m_selection.begin(), app.m_selection.end());
            InvalidateRect(tree, nullptr, FALSE);
        }
        updating = rebuild = false;
    }
};
bool EditorApp::InitNativeTools() {
    m_nativeTools = std::make_shared<NativeTools>();
    return m_nativeTools->Attach(GetWindow());
}
bool EditorApp::UpdateNativeTools(bool show, bool blocked) {
    auto& t = *m_nativeTools;
    auto place = [&](Panel& p, Workspace::Tool id, bool& visible) {
        bool active = show && m_workspace.Draw(id);
        p.Layout(t.owner,
                 m_workspace.Body(id),
                 m_workspace.settings.dock[id] == Workspace::Detached,
                 active,
                 blocked,
                 visible);
        return active && visible;
    };
    t.options.Layout(t.owner, {}, true, true, blocked, m_showRenderSettingsPanel);
    if (m_showRenderSettingsPanel) {
        auto& form = t.optionsForm;
        form.Begin(m_world.get(), 0);
        if (form.Group("Workspace")) {
            form.Check("Ground grid", &m_showGrid, nullptr);
            form.Check("Selection wire overlay", &m_wireOverlay, nullptr);
            form.Check("Light gizmos", &m_showLightGizmos, nullptr);
            form.Check("Camera frustums", &m_showCameraGizmos, nullptr);
            form.Check("GI volume boxes", &m_showGiVolumeGizmos, nullptr);
            form.Check("Cubemap capture markers", &m_showCubemapGizmos, nullptr);
        }
        DrawRenderSettingsPanel();
        form.End();
    }
    if (place(t.outliner, Workspace::Outliner, m_showOutlinerPanel))
        t.Hierarchy(*this);
    if (place(t.console, Workspace::Console, m_showConsolePanel))
        t.LogView(*this);
    if (place(t.material, Workspace::Material, m_showMaterialPanel)) {
        t.materialForm.Begin(m_world.get(), m_matEditorSel);
        DrawMaterialEditor();
        t.materialForm.End();
    }
    const bool sun = m_nonDagSel.valid && m_nonDagSel.kind == NonDagKind::Sun;
    const bool nodePage = m_world && m_assetsSel.empty() &&
                          (!m_nonDagSel.valid || sun || m_materialFocus != UINT32_MAX);
    if (!nodePage) {
        if (GetWindowLongPtrW(t.inspector.window, GWL_STYLE) & WS_VISIBLE)
            ShowWindow(t.inspector.window, SW_HIDE);
        return false;
    }
    if (place(t.inspector, Workspace::Inspector, m_showInspectorPanel)) {
        t.form.Begin(m_world.get(),
                     m_worldSelected                 ? (uint64_t(3) << 32)
                     : m_materialFocus != UINT32_MAX ? (uint64_t(2) << 32) | m_materialFocus
                     : sun                           ? (uint64_t(1) << 32) | m_envCurrent
                                                     : m_selected);
        DrawInspector();
        t.form.End();
    }
    return true;
}
} // namespace editor
#endif
