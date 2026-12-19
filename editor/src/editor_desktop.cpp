// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_desktop.h"
#include <algorithm>
#include <cstdarg>
#include <cstdio>
#include <utility>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <CommCtrl.h>
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_video.h>
#include <windowsx.h>
#else
#include <imgui.h>
#endif

namespace editor {
#ifdef _WIN32
namespace {
std::wstring Wide(const std::string& value) {
    int n = MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), nullptr, 0);
    std::wstring out(n, 0);
    if (n)
        MultiByteToWideChar(CP_UTF8, 0, value.data(), int(value.size()), out.data(), n);
    return out;
}
constexpr UINT MenuBase = 12000;
constexpr UINT_PTR SubclassId = 0x746d;
enum Widget {
    TreeId = 101,
    Start,
    Graph,
    Pause,
    Step,
    Restart,
    Orbit,
    Zoom,
    Rate,
    Status,
    TreeTab,
    LabTab,
    LeftDock,
    RightDock,
    FloatDock,
    CloseDock,
    Reset,
    Frame
};
struct Entry {
    enum Type { Menu, End, Item, Divider, Info } type;
    std::string text, key;
    bool enabled = false, checked = false;
    bool operator==(const Entry&) const = default;
};
constexpr wchar_t DockClass[] = L"Tourmaline.NativeDock";
} // namespace
struct Desktop::Host {
    HWND owner = nullptr, pane = nullptr;
    HMENU menu = nullptr;
    std::vector<Entry> current, next;
    std::vector<std::string> paths;
    std::string action, dispatch;
    Action event = Action::None;
    Control* control = nullptr;
    Dock dock = Dock::Right;
    bool open = false, labTab = false, drag = false, blocked = false, updating = false,
         shown = false;
    int width = 285, actual = 0, selection = -1;
    const void* treeWorld = nullptr;
    unsigned long long revision = 0;
    unsigned treeCount = 0, treeSelection = UINT32_MAX;
    std::vector<HTREEITEM> nodes;
    std::string status;
    std::vector<HWND> labControls;
    HWND tree = nullptr;
    int Scale(int n) const {
        return MulDiv(n, int(GetDpiForWindow(owner)), 96);
    }
    void Arrange() {
        if (!pane)
            return;
        RECT rect{};
        GetClientRect(pane, &rect);
        const int border = Scale(8), w = std::max(1, int(rect.right) - 2 * border), h = Scale(28),
                  gap = Scale(5);
        auto place = [&](int id, int x, int y, int width, int height) {
            MoveWindow(
                GetDlgItem(pane, id), x + border, y, std::max(width, 1), std::max(height, 1), TRUE);
        };
        int y = border;
        int b = (w - 3 * gap) / 4;
        place(LeftDock, 0, y, b, h);
        place(RightDock, b + gap, y, b, h);
        place(FloatDock, 2 * (b + gap), y, b, h);
        place(CloseDock, 3 * (b + gap), y, b, h);
        y += h + gap;
        b = (w - gap) / 2;
        place(TreeTab, 0, y, b, h);
        place(LabTab, b + gap, y, b, h);
        y += h + 2 * gap;
        place(TreeId, 0, y, w, int(rect.bottom) - y - h - 2 * border);
        place(Frame, 0, int(rect.bottom) - h - border, w, h);
        ShowWindow(tree, labTab ? SW_HIDE : SW_SHOWNA);
        ShowWindow(GetDlgItem(pane, Frame), labTab ? SW_HIDE : SW_SHOWNA);
        for (auto child : labControls)
            ShowWindow(child, labTab ? SW_SHOWNA : SW_HIDE);
        place(Start, 0, y, w, h);
        y += h + gap;
        place(Graph, 0, y, w, h);
        y += h + gap;
        place(Pause, 0, y, b, h);
        place(Step, b + gap, y, b, h);
        y += h + gap;
        place(Restart, 0, y, w, h);
        y += h + gap;
        for (int id : {Orbit, Zoom, Rate}) {
            place(id + 100, 0, y, w, h - gap);
            y += h - gap;
            place(id, 0, y, w, h);
            y += h + gap;
        }
        place(Reset, 0, y, w, h);
        y += h + gap;
        place(Status, 0, y, w, 3 * h);
        InvalidateRect(pane, nullptr, TRUE);
    }
    void InitControls() {
        auto add = [&](int id,
                       const wchar_t* text,
                       const wchar_t* klass = L"BUTTON",
                       DWORD flags = BS_PUSHBUTTON) {
            HWND widget = CreateWindowExW(0,
                                          klass,
                                          text,
                                          WS_CHILD | WS_VISIBLE | WS_TABSTOP | flags,
                                          0,
                                          0,
                                          1,
                                          1,
                                          pane,
                                          reinterpret_cast<HMENU>(INT_PTR(id)),
                                          GetModuleHandleW(nullptr),
                                          nullptr);
            SendMessageW(widget, WM_SETFONT, WPARAM(GetStockObject(DEFAULT_GUI_FONT)), 0);
            if ((id >= Start && id <= Status) || id == Reset || id >= Orbit + 100)
                labControls.push_back(widget);
            return widget;
        };
        add(LeftDock, L"Left");
        add(RightDock, L"Right");
        add(FloatDock, L"Float");
        add(CloseDock, L"Hide");
        add(TreeTab, L"Scene");
        add(LabTab, L"Particle lab");
        tree =
            add(TreeId,
                L"",
                WC_TREEVIEWW,
                TVS_HASBUTTONS | TVS_HASLINES | TVS_LINESATROOT | TVS_SHOWSELALWAYS | WS_VSCROLL);
        add(Frame, L"Frame selection");
        add(Start, L"Start comparison");
        add(Graph, L"Procedural graph");
        add(Pause, L"Pause");
        add(Step, L"Step 1/60 s");
        add(Restart, L"Restart simulation");
        const auto slider = [&](int id, const wchar_t* label, int min, int max, int value) {
            add(id + 100, label, L"STATIC", SS_LEFT);
            auto hwnd = add(id, L"", TRACKBAR_CLASSW, TBS_HORZ | TBS_NOTICKS | TBS_TOOLTIPS);
            SendMessageW(hwnd, TBM_SETRANGE, TRUE, MAKELONG(min, max));
            SendMessageW(hwnd, TBM_SETPOS, TRUE, value);
        };
        slider(Orbit, L"Orbit (degrees)", -180, 180, 0);
        slider(Zoom, L"Zoom (%)", 25, 400, 100);
        slider(Rate, L"Lab speed (%)", 10, 200, 100);
        add(Reset, L"Reset camera and speed");
        add(Status, L"", L"STATIC", SS_LEFT);
        Arrange();
    }
    void SetSide(Dock side) {
        if (!pane || dock == side)
            return;
        ShowWindow(pane, SW_HIDE);
        shown = false;
        dock = side;
        if (side == Dock::Floating) {
            SetParent(pane, nullptr);
            SetWindowLongPtrW(pane,
                              GWL_STYLE,
                              WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN);
            SetWindowLongPtrW(pane, GWLP_HWNDPARENT, LONG_PTR(owner));
            RECT r{};
            GetWindowRect(owner, &r);
            SetWindowPos(pane,
                         HWND_TOP,
                         r.left + Scale(60),
                         r.top + Scale(80),
                         Scale(width),
                         Scale(620),
                         SWP_FRAMECHANGED | SWP_NOACTIVATE);
        } else {
            SetWindowLongPtrW(pane, GWL_STYLE, WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN);
            SetParent(pane, owner);
            SetWindowPos(pane,
                         nullptr,
                         0,
                         0,
                         0,
                         0,
                         SWP_FRAMECHANGED | SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOMOVE |
                             SWP_NOSIZE);
        }
        actual = 0;
        Arrange();
    }
    static LRESULT CALLBACK
    OwnerProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR ptr) {
        auto& self = *reinterpret_cast<Host*>(ptr);
        if (msg == WM_COMMAND && !l && LOWORD(w) >= MenuBase) {
            auto index = size_t(LOWORD(w) - MenuBase);
            if (index < self.current.size() && self.current[index].type == Entry::Item) {
                if (!self.blocked && self.current[index].enabled)
                    self.action = self.current[index].key;
                return 0;
            }
        }
        if (msg == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, OwnerProc, id);
            self.owner = nullptr;
            self.menu = nullptr;
        }
        return DefSubclassProc(hwnd, msg, w, l);
    }
    static LRESULT CALLBACK PaneProc(HWND hwnd, UINT msg, WPARAM w, LPARAM l) {
        if (msg == WM_NCCREATE) {
            auto* create = reinterpret_cast<CREATESTRUCTW*>(l);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, LONG_PTR(create->lpCreateParams));
        }
        auto self = reinterpret_cast<Host*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self)
            return DefWindowProcW(hwnd, msg, w, l);
        auto& h = *self;
        auto& c = *h.control;
        auto atSplitter = [&] {
            if (h.dock == Dock::Floating)
                return false;
            RECT r{};
            POINT p{};
            GetClientRect(hwnd, &r);
            GetCursorPos(&p);
            ScreenToClient(hwnd, &p);
            return h.dock == Dock::Left ? p.x >= r.right - h.Scale(7) : p.x < h.Scale(7);
        };
        switch (msg) {
        case WM_SIZE:
            h.Arrange();
            return 0;
        case WM_CLOSE:
            h.open = false;
            return 0;
        case WM_GETMINMAXINFO: {
            auto& info = *reinterpret_cast<MINMAXINFO*>(l);
            info.ptMinTrackSize = {h.Scale(240), h.Scale(530)};
            return 0;
        }
        case WM_SETCURSOR:
            if (LOWORD(l) == HTCLIENT && HWND(w) == hwnd && atSplitter()) {
                SetCursor(LoadCursor(nullptr, IDC_SIZEWE));
                return TRUE;
            }
            break;
        case WM_LBUTTONDOWN:
            if (atSplitter()) {
                h.drag = true;
                SetCapture(hwnd);
            }
            return 0;
        case WM_MOUSEMOVE:
            if (h.drag) {
                POINT p{};
                GetCursorPos(&p);
                ScreenToClient(h.owner, &p);
                RECT r{};
                GetClientRect(h.owner, &r);
                int width = h.dock == Dock::Left ? p.x : r.right - p.x;
                h.width = std::clamp(MulDiv(width, 96, int(GetDpiForWindow(h.owner))), 230, 650);
            }
            return 0;
        case WM_LBUTTONUP:
            if (h.drag)
                ReleaseCapture();
            h.drag = false;
            return 0;
        case WM_CAPTURECHANGED:
            h.drag = false;
            return 0;
        case WM_NOTIFY: {
            auto* header = reinterpret_cast<NMHDR*>(l);
            if (header->idFrom == TreeId && !h.updating && header->code == TVN_SELCHANGEDW)
                h.selection = int(reinterpret_cast<NMTREEVIEWW*>(l)->itemNew.lParam);
            if (header->idFrom == TreeId && header->code == NM_DBLCLK)
                h.event = Action::Frame;
            break;
        }
        case WM_HSCROLL: {
            const auto bar = HWND(l);
            const int pos = int(SendMessageW(bar, TBM_GETPOS, 0, 0));
            if (GetDlgCtrlID(bar) == Orbit)
                c.orbit = float(pos);
            if (GetDlgCtrlID(bar) == Zoom)
                c.zoom = pos * .01f;
            if (GetDlgCtrlID(bar) == Rate)
                c.rate = pos * .01f;
            return 0;
        }
        case WM_COMMAND:
            if (HIWORD(w) != BN_CLICKED)
                break;
            switch (LOWORD(w)) {
            case TreeTab:
                h.labTab = false;
                h.Arrange();
                break;
            case LabTab:
                h.labTab = true;
                h.Arrange();
                break;
            case LeftDock:
                h.SetSide(Dock::Left);
                break;
            case RightDock:
                h.SetSide(Dock::Right);
                break;
            case FloatDock:
                h.SetSide(Dock::Floating);
                break;
            case CloseDock:
                h.open = false;
                break;
            case Start:
                h.event = Action::Lab;
                break;
            case Graph:
                h.event = Action::Graph;
                break;
            case Frame:
                h.event = Action::Frame;
                break;
            case Pause:
                c.paused = !c.paused;
                break;
            case Restart:
                c.reset = true;
                break;
            case Step:
                c.paused = c.step = true;
                break;
            case Reset:
                c.orbit = 0;
                c.zoom = c.rate = 1;
                for (int id : {Orbit, Zoom, Rate})
                    SendDlgItemMessageW(hwnd, id, TBM_SETPOS, TRUE, id == Orbit ? 0 : 100);
                break;
            }
            return 0;
        case WM_NCDESTROY:
            h.pane = nullptr;
            break;
        }
        return DefWindowProcW(hwnd, msg, w, l);
    }
    ~Host() {
        if (owner) {
            RemoveWindowSubclass(owner, OwnerProc, SubclassId);
            if (menu && GetMenu(owner) == menu)
                SetMenu(owner, nullptr);
        }
        if (menu)
            DestroyMenu(menu);
        if (pane)
            DestroyWindow(pane);
    }
};
bool Desktop::Attach(SDL_Window* window) {
    if (!window)
        return false;
    auto h = std::make_shared<Host>();
    h->owner = static_cast<HWND>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    h->control = &control;
    if (!h->owner || !SetWindowSubclass(h->owner, Host::OwnerProc, SubclassId, DWORD_PTR(h.get())))
        return false;
    INITCOMMONCONTROLSEX init{sizeof(INITCOMMONCONTROLSEX), ICC_TREEVIEW_CLASSES | ICC_BAR_CLASSES};
    InitCommonControlsEx(&init);
    WNDCLASSEXW wc{sizeof(WNDCLASSEXW)};
    wc.hInstance = GetModuleHandleW(nullptr);
    wc.lpfnWndProc = Host::PaneProc;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
    wc.lpszClassName = DockClass;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;
    h->pane = CreateWindowExW(WS_EX_TOOLWINDOW | WS_EX_CONTROLPARENT,
                              DockClass,
                              L"Tourmaline workspace",
                              WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN,
                              0,
                              0,
                              1,
                              1,
                              h->owner,
                              nullptr,
                              wc.hInstance,
                              h.get());
    if (!h->pane)
        return false;
    h->InitControls();
    host = std::move(h);
    if (control.lab)
        ShowLab();
    return true;
}
void Desktop::Detach() {
    host.reset();
}
void Desktop::ShowTree() {
    if (host) {
        host->open = true;
        host->labTab = false;
        host->Arrange();
    }
}
void Desktop::ShowLab() {
    if (host) {
        host->open = true;
        host->labTab = true;
        host->Arrange();
    }
}
void Desktop::Hide() {
    if (host)
        host->open = false;
}
bool Desktop::Visible() const {
    return host && host->open;
}
bool Desktop::Sizing() const {
    return host && host->drag;
}
void Desktop::SetDock(Dock side) {
    if (host) {
        host->open = true;
        host->SetSide(side);
    }
}
Desktop::Dock Desktop::Side() const {
    return host ? host->dock : Dock::Right;
}
int Desktop::Left() const {
    return host && host->dock == Dock::Left ? host->actual : 0;
}
int Desktop::Right() const {
    return host && host->dock == Dock::Right ? host->actual : 0;
}
int Desktop::TakeSelection() {
    return host ? std::exchange(host->selection, -1) : -1;
}
Desktop::Action Desktop::TakeAction() {
    return host ? std::exchange(host->event, Action::None) : Action::None;
}
void Desktop::Layout(bool panels, int top, int bottom) {
    if (!host || !host->pane)
        return;
    auto& h = *host;
    RECT rect{};
    GetClientRect(h.owner, &rect);
    bool show = h.open && panels && rect.right > 520 && rect.bottom > top + bottom + 120;
    const int width =
        show && h.dock != Dock::Floating ? std::min(h.Scale(h.width), int(rect.right) * 2 / 5) : 0;
    if (width) {
        RECT old{};
        GetWindowRect(h.pane, &old);
        MapWindowPoints(nullptr, h.owner, reinterpret_cast<POINT*>(&old), 2);
        int x = h.dock == Dock::Right ? rect.right - width : 0;
        int height = rect.bottom - top - bottom;
        if (!h.shown || x != old.left || old.top != top || old.right - old.left != width ||
            old.bottom - old.top != height)
            SetWindowPos(h.pane, HWND_TOP, x, top, width, height, SWP_NOACTIVATE);
    }
    h.actual = width;
    if (show != h.shown) {
        ShowWindow(h.pane, show ? SW_SHOWNA : SW_HIDE);
        h.shown = show;
    }
    if (show) {
        if (bool(IsWindowEnabled(h.pane)) == h.blocked)
            EnableWindow(h.pane, !h.blocked);
        auto status = control.status + std::to_string(control.paused) + std::to_string(control.lab);
        if (h.status != status) {
            h.status = status;
            SetDlgItemTextW(h.pane, Start, control.lab ? L"Stop comparison" : L"Start comparison");
            SetDlgItemTextW(h.pane, Pause, control.paused ? L"Play" : L"Pause");
            SetDlgItemTextW(h.pane, Status, Wide(control.status).c_str());
        }
    }
}
void Desktop::Tree(const void* world,
                   unsigned long long revision,
                   unsigned count,
                   unsigned selected,
                   const std::function<std::string(unsigned)>& name,
                   const std::function<int(unsigned)>& parent) {
    if (!host || !host->open || host->labTab)
        return;
    auto& h = *host;
    h.updating = true;
    if (h.treeWorld != world || h.treeCount != count || h.revision != revision) {
        h.revision = revision;
        h.treeWorld = world;
        h.treeCount = count;
        SendMessageW(h.tree, WM_SETREDRAW, FALSE, 0);
        TreeView_DeleteAllItems(h.tree);
        h.nodes.assign(count, nullptr);
        for (unsigned i = 0; i < count; ++i) {
            auto label = Wide(name(i));
            if (label.empty())
                continue;
            int p = parent(i);
            TVINSERTSTRUCTW item{};
            item.hParent = p >= 0 && unsigned(p) < i && h.nodes[p] ? h.nodes[p] : TVI_ROOT;
            item.hInsertAfter = TVI_LAST;
            item.item.mask = TVIF_TEXT | TVIF_PARAM;
            item.item.lParam = LPARAM(i);
            item.item.pszText = label.data();
            h.nodes[i] = HTREEITEM(SendMessageW(h.tree, TVM_INSERTITEMW, 0, LPARAM(&item)));
        }
        if (count && h.nodes[0])
            TreeView_Expand(h.tree, h.nodes[0], TVE_EXPAND);
        h.treeSelection = UINT32_MAX;
        SendMessageW(h.tree, WM_SETREDRAW, TRUE, 0);
        InvalidateRect(h.tree, nullptr, TRUE);
    }
    if (selected != h.treeSelection) {
        h.treeSelection = selected;
        auto item = selected < count ? h.nodes[selected] : nullptr;
        TreeView_SelectItem(h.tree, item);
        if (item)
            TreeView_EnsureVisible(h.tree, item);
    }
    h.updating = false;
}
bool Desktop::BeginFrame(bool blocked) {
    if (!host)
        return false;
    host->blocked = blocked;
    host->dispatch = std::exchange(host->action, {});
    host->paths.clear();
    host->next.clear();
    return true;
}
bool Desktop::BeginMenu(const char* label, bool enabled) {
    if (!host || !enabled)
        return false;
    host->next.push_back({Entry::Menu, label, {}, true});
    host->paths.push_back((host->paths.empty() ? "" : host->paths.back()) + std::string(label) +
                          "/");
    return true;
}
void Desktop::EndMenu() {
    host->next.push_back({Entry::End});
    host->paths.pop_back();
}
bool Desktop::MenuItem(const char* label, const char* keys, bool checked, bool enabled) {
    auto key = host->paths.back() + label;
    auto text = std::string(label);
    if (keys && *keys)
        text += "\t" + std::string(keys);
    host->next.push_back({Entry::Item, text, key, enabled, checked});
    if (host->blocked || host->dispatch != key)
        return false;
    host->dispatch.clear();
    return enabled;
}
void Desktop::Separator() {
    host->next.push_back({Entry::Divider});
}
void Desktop::Publish() {
    if (!host || host->current == host->next)
        return;
    HMENU root = CreateMenu();
    if (!root)
        return;
    std::vector<HMENU> stack{root};
    for (size_t i = 0; i < host->next.size(); ++i) {
        auto& e = host->next[i];
        auto parent = stack.back();
        if (e.type == Entry::Menu) {
            auto child = CreatePopupMenu();
            AppendMenuW(parent, MF_POPUP, UINT_PTR(child), Wide(e.text).c_str());
            stack.push_back(child);
        } else if (e.type == Entry::End) {
            stack.pop_back();
        } else if (e.type == Entry::Divider) {
            AppendMenuW(parent, MF_SEPARATOR, 0, nullptr);
        } else {
            auto text = Wide(e.text);
            AppendMenuW(parent,
                        MF_STRING | (e.enabled ? 0 : MF_GRAYED) | (e.checked ? MF_CHECKED : 0),
                        MenuBase + i,
                        text.c_str());
        }
    }
    if (!SetMenu(host->owner, root)) {
        DestroyMenu(root);
        return;
    }
    if (host->menu)
        DestroyMenu(host->menu);
    host->menu = root;
    host->current.swap(host->next);
    DrawMenuBar(host->owner);
}
#else
bool Desktop::Attach(SDL_Window*) {
    return false;
}
void Desktop::Detach() {}
void Desktop::Layout(bool, int, int) {}
void Desktop::Tree(const void*,
                   unsigned long long,
                   unsigned,
                   unsigned,
                   const std::function<std::string(unsigned)>&,
                   const std::function<int(unsigned)>&) {}
void Desktop::ShowTree() {}
void Desktop::ShowLab() {}
void Desktop::Hide() {}
bool Desktop::Visible() const {
    return false;
}
bool Desktop::Sizing() const {
    return false;
}
void Desktop::SetDock(Dock) {}
Desktop::Dock Desktop::Side() const {
    return Dock::Right;
}
int Desktop::Left() const {
    return 0;
}
int Desktop::Right() const {
    return 0;
}
int Desktop::TakeSelection() {
    return -1;
}
Desktop::Action Desktop::TakeAction() {
    return Action::None;
}
bool Desktop::BeginFrame(bool) {
    return false;
}
bool Desktop::BeginMenu(const char* label, bool enabled) {
    return ImGui::BeginMenu(label, enabled);
}
void Desktop::EndMenu() {
    ImGui::EndMenu();
}
bool Desktop::MenuItem(const char* label, const char* keys, bool checked, bool enabled) {
    return ImGui::MenuItem(label, keys, checked, enabled);
}
void Desktop::Separator() {
    ImGui::Separator();
}
void Desktop::Publish() {}
#endif
bool Desktop::MenuItem(const char* label, const char* keys, bool* checked, bool enabled) {
    if (!MenuItem(label, keys, *checked, enabled))
        return false;
    *checked = !*checked;
    return true;
}
void Desktop::TextDisabled(const char* format, ...) {
    char label[512];
    va_list args;
    va_start(args, format);
    std::vsnprintf(label, sizeof(label), format, args);
    va_end(args);
#ifdef _WIN32
    if (host)
        host->next.push_back({Entry::Info, label});
#else
    ImGui::TextDisabled("%s", label);
#endif
}
} // namespace editor
