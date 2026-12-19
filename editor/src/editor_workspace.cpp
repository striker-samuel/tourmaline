// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_workspace.h"
#include <algorithm>
#include <sstream>
#include <utility>
#include <vector>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <CommCtrl.h>
#ifdef _MSC_VER
#pragma comment(                                                                                   \
    linker,                                                                                        \
    "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")
#endif
#include <SDL3/SDL_properties.h>
#include <SDL3/SDL_video.h>
#endif

namespace editor {
Workspace::Tool Workspace::Find(std::string_view title) {
    auto it = std::find(Labels.begin(), Labels.end(), title);
    return Tool(it - Labels.begin());
}
void Workspace::Reset() {
    settings = {};
    initialized = false;
    focus = Count;
}
void Workspace::Restore(const std::string& value) {
    std::istringstream in(value);
    Settings parsed;
    int n;
    for (auto& d : parsed.extent)
        if (!(in >> d) || d < 72 || d > 1600)
            return;
    for (auto& s : parsed.dock) {
        if (!(in >> n) || n < 0 || n > Detached)
            return;
        s = Side(n);
    }
    for (auto& t : parsed.tab) {
        if (!(in >> n) || n < 0 || n >= Count)
            return;
        t = Tool(n);
    }
    in >> std::ws;
    if (in.eof())
        settings = parsed;
}
std::string Workspace::Save() const {
    std::ostringstream out;
    for (auto v : settings.extent)
        out << v << ' ';
    for (auto v : settings.dock)
        out << int(v) << ' ';
    for (auto v : settings.tab)
        out << int(v) << ' ';
    return out.str();
}
void Workspace::Focus(Tool t) {
    if (t == Count)
        return;
    const auto side = settings.dock[t];
    if (side != Detached)
        settings.tab[side] = t;
    focus = t;
}
void Workspace::MoveTool(Tool t, Side s) {
    if (t == Count)
        return;
    settings.dock[t] = s;
    Focus(t);
}
Workspace::Rect Workspace::Body(Tool t) const {
    if (t == Count || settings.dock[t] == Detached)
        return {};
    return bodies[settings.dock[t]];
}
bool Workspace::Draw(Tool t) const {
    if (!host || t == Count || settings.dock[t] == Detached)
        return true;
    return settings.tab[settings.dock[t]] == t && Body(t).usable();
}
#ifdef _WIN32
namespace {
constexpr UINT_PTR WorkspaceId = 0x7477;
constexpr int Base = 8100;
constexpr wchar_t GripName[] = L"Tourmaline.WorkspaceSplitter";
std::wstring Wide(std::string_view text) {
    int length = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    std::wstring out(length, 0);
    if (length)
        MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), out.data(), length);
    return out;
}
void Place(HWND hwnd, Workspace::Rect r) {
    if (!hwnd)
        return;
    bool shown = (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_VISIBLE) != 0;
    if (!r.usable()) {
        if (shown)
            ShowWindow(hwnd, SW_HIDE);
        return;
    }
    RECT old{};
    GetWindowRect(hwnd, &old);
    MapWindowPoints(nullptr, GetParent(hwnd), reinterpret_cast<POINT*>(&old), 2);
    if (!shown || r.x != old.left || r.y != old.top || r.w != old.right - old.left ||
        r.h != old.bottom - old.top)
        SetWindowPos(
            hwnd, nullptr, r.x, r.y, r.w, r.h, SWP_NOACTIVATE | SWP_NOZORDER | SWP_SHOWWINDOW);
}
} // namespace
struct Workspace::Host {
    Workspace* model = nullptr;
    HWND owner = nullptr, toolbar = nullptr, status = nullptr, task = nullptr, progress = nullptr;
    std::array<HWND, SideCount> tabs{}, grips{};
    std::array<std::vector<Tool>, SideCount> lists;
    Side drag = Detached;
    POINT anchor{};
    int initial = 0;
    Tool close = Count;
    Command pending = None;
    bool blocked = false;
    unsigned lastMask = ~0u;
    int lastProgress = -2;
    std::string message;
    int Scale(int n) const {
        return MulDiv(n, int(GetDpiForWindow(owner)), 96);
    }
    static LRESULT CALLBACK Grip(HWND hwnd, UINT m, WPARAM w, LPARAM l) {
        if (m == WM_NCCREATE)
            SetWindowLongPtrW(
                hwnd, GWLP_USERDATA, LONG_PTR(reinterpret_cast<CREATESTRUCTW*>(l)->lpCreateParams));
        auto self = reinterpret_cast<Host*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!self)
            return DefWindowProcW(hwnd, m, w, l);
        auto& h = *self;
        auto side = Side(GetDlgCtrlID(hwnd) - Base - 100);
        switch (m) {
        case WM_SETCURSOR:
            SetCursor(LoadCursor(nullptr, side == Bottom ? IDC_SIZENS : IDC_SIZEWE));
            return TRUE;
        case WM_LBUTTONDBLCLK:
            h.model->settings.extent[side] = Settings{}.extent[side];
            return 0;
        case WM_LBUTTONDOWN:
            if (!h.blocked) {
                h.drag = side;
                h.initial = h.model->settings.extent[side];
                GetCursorPos(&h.anchor);
                SetCapture(hwnd);
            }
            return 0;
        case WM_MOUSEMOVE:
            if (h.drag == side) {
                POINT p{};
                GetCursorPos(&p);
                int delta = side == Bottom ? h.anchor.y - p.y
                            : side == Left ? p.x - h.anchor.x
                                           : h.anchor.x - p.x;
                h.model->settings.extent[side] =
                    std::clamp(h.initial + MulDiv(delta, 96, int(GetDpiForWindow(h.owner))),
                               side == Bottom ? 80 : 150,
                               1600);
            }
            return 0;
        case WM_LBUTTONUP:
            if (GetCapture() == hwnd)
                ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            h.drag = Detached;
            return 0;
        }
        return DefWindowProcW(hwnd, m, w, l);
    }
    void Context(Side side) {
        POINT p{};
        GetCursorPos(&p);
        TCHITTESTINFO hit{};
        hit.pt = p;
        ScreenToClient(tabs[side], &hit.pt);
        int i = TabCtrl_HitTest(tabs[side], &hit);
        auto& items = lists[side];
        if (i < 0 || size_t(i) >= items.size())
            return;
        Tool tool = items[i];
        HMENU popup = CreatePopupMenu();
        if (!popup)
            return;
        const wchar_t* labels[] = {L"Dock left", L"Dock right", L"Dock below", L"Float"};
        for (int j = 0; j <= Detached; ++j)
            AppendMenuW(popup, MF_STRING | (j == side ? MF_CHECKED : 0), j + 1, labels[j]);
        AppendMenuW(popup, MF_SEPARATOR, 0, nullptr);
        AppendMenuW(popup, MF_STRING, 6, L"Close");
        int id =
            TrackPopupMenu(popup, TPM_RETURNCMD | TPM_RIGHTBUTTON, p.x, p.y, 0, owner, nullptr);
        DestroyMenu(popup);
        if (id == 6)
            close = tool;
        if (id >= 1 && id <= 4)
            model->MoveTool(tool, Side(id - 1));
    }
    static LRESULT CALLBACK
    Messages(HWND hwnd, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR data) {
        auto& h = *reinterpret_cast<Host*>(data);
        if (m == WM_KEYDOWN && w == 'K' && GetKeyState(VK_CONTROL) < 0 &&
            GetKeyState(VK_SHIFT) >= 0 && GetKeyState(VK_MENU) >= 0 && !h.blocked) {
            h.pending = Commands;
            return 0;
        }
        if (m == WM_COMMAND && LOWORD(w) >= Base && LOWORD(w) < Base + None &&
            (HWND(l) == h.toolbar || HWND(l) == h.task)) {
            if (!h.blocked)
                h.pending = Command(LOWORD(w) - Base);
            SetFocus(hwnd);
            return 0;
        }
        if (m == WM_NOTIFY && l && !h.blocked) {
            auto info = reinterpret_cast<NMHDR*>(l);
            for (int i = 0; i < SideCount; ++i)
                if (info->hwndFrom == h.tabs[i]) {
                    if (info->code == TCN_SELCHANGE) {
                        int n = TabCtrl_GetCurSel(h.tabs[i]);
                        if (n >= 0 && size_t(n) < h.lists[i].size())
                            h.model->Focus(h.lists[i][n]);
                        SetFocus(hwnd);
                    } else if (info->code == NM_RCLICK)
                        h.Context(Side(i));
                    break;
                }
        }
        if (m == WM_NCDESTROY) {
            RemoveWindowSubclass(hwnd, Messages, id);
            h.owner = nullptr;
        }
        return DefSubclassProc(hwnd, m, w, l);
    }
    ~Host() {
        if (!owner)
            return;
        RemoveWindowSubclass(owner, Messages, WorkspaceId);
        for (auto c : tabs)
            if (c)
                DestroyWindow(c);
        for (auto c : grips)
            if (c)
                DestroyWindow(c);
        for (auto c : {toolbar, status, task, progress})
            if (c)
                DestroyWindow(c);
    }
    void Sync(Side side, const std::vector<Tool>& tools, Rect r, Rect grip) {
        auto hwnd = tabs[side];
        if (lists[side] != tools) {
            lists[side] = tools;
            TabCtrl_DeleteAllItems(hwnd);
            for (auto t : tools) {
                auto title = Wide(Labels[t]);
                TCITEMW item{};
                item.mask = TCIF_TEXT;
                item.pszText = title.data();
                SendMessageW(hwnd, TCM_INSERTITEMW, TabCtrl_GetItemCount(hwnd), LPARAM(&item));
            }
        }
        if (!tools.empty()) {
            auto it = std::find(tools.begin(), tools.end(), model->settings.tab[side]);
            int selected = it == tools.end() ? 0 : int(it - tools.begin());
            model->settings.tab[side] = tools[selected];
            if (TabCtrl_GetCurSel(hwnd) != selected)
                TabCtrl_SetCurSel(hwnd, selected);
        }
        Place(hwnd, r);
        Place(grips[side], grip);
    }
};
bool Workspace::Attach(SDL_Window* window) {
    if (!window)
        return false;
    auto h = std::make_shared<Host>();
    h->model = this;
    h->owner = HWND(SDL_GetPointerProperty(
        SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    INITCOMMONCONTROLSEX init{sizeof(init), ICC_TAB_CLASSES | ICC_BAR_CLASSES | ICC_PROGRESS_CLASS};
    if (!h->owner || !InitCommonControlsEx(&init) ||
        !SetWindowSubclass(h->owner, Host::Messages, WorkspaceId, DWORD_PTR(h.get())))
        return false;
    auto instance = GetModuleHandleW(nullptr);
    WNDCLASSEXW wc{sizeof(wc)};
    wc.hInstance = instance;
    wc.style = CS_DBLCLKS;
    wc.lpfnWndProc = Host::Grip;
    wc.hbrBackground = GetSysColorBrush(COLOR_3DSHADOW);
    wc.lpszClassName = GripName;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS)
        return false;
    auto make = [&](const wchar_t* name, int id, DWORD style, const wchar_t* label = L"") {
        HWND c = CreateWindowExW(0,
                                 name,
                                 label,
                                 WS_CHILD | WS_CLIPSIBLINGS | style,
                                 0,
                                 0,
                                 1,
                                 1,
                                 h->owner,
                                 HMENU(INT_PTR(Base + id)),
                                 instance,
                                 h.get());
        if (c)
            SendMessageW(c, WM_SETFONT, WPARAM(GetStockObject(DEFAULT_GUI_FONT)), 0);
        return c;
    };
    h->toolbar =
        make(TOOLBARCLASSNAMEW,
             40,
             CCS_NOPARENTALIGN | CCS_NORESIZE | CCS_NODIVIDER | TBSTYLE_LIST | TBSTYLE_TOOLTIPS);
    h->status = make(STATUSCLASSNAMEW, 41, CCS_NOPARENTALIGN | CCS_NORESIZE | SBARS_TOOLTIPS);
    h->task = make(L"BUTTON", Task, BS_PUSHBUTTON, L"Task");
    h->progress = make(PROGRESS_CLASSW, 42, PBS_SMOOTH);
    if (!h->toolbar || !h->task || !h->status || !h->progress)
        return false;
    for (int i = 0; i < SideCount; ++i) {
        h->tabs[i] = make(WC_TABCONTROLW, 50 + i, TCS_SINGLELINE | TCS_FOCUSNEVER | TCS_HOTTRACK);
        h->grips[i] = make(GripName, 100 + i, 0);
        if (!h->tabs[i] || !h->grips[i])
            return false;
    }
    SendMessageW(h->toolbar, TB_BUTTONSTRUCTSIZE, sizeof(TBBUTTON), 0);
    const wchar_t* names[] = {L"Mesh",
                              L"Face",
                              L"Vertex",
                              L"Frame",
                              L"Clear",
                              L"Move",
                              L"Rotate",
                              L"Scale",
                              L"Transpose",
                              L"Layout",
                              L"Lighting",
                              L"Test",
                              L"Profile",
                              L"Bake GI",
                              L"Graph",
                              L"Particle lab"};
    static_assert(std::size(names) == Task);
    for (int i = 0; i < Task; ++i) {
        TBBUTTON b{};
        if (i == Move || i == Layout || i == GI) {
            b.fsStyle = BTNS_SEP;
            SendMessageW(h->toolbar, TB_ADDBUTTONSW, 1, LPARAM(&b));
        }
        b.fsStyle = BTNS_AUTOSIZE | BTNS_SHOWTEXT;
        b.fsState = TBSTATE_ENABLED;
        b.iBitmap = I_IMAGENONE;
        b.idCommand = Base + i;
        b.iString = INT_PTR(names[i]);
        if (!SendMessageW(h->toolbar, TB_ADDBUTTONSW, 1, LPARAM(&b)))
            return false;
    }
    host = std::move(h);
    return true;
}
void Workspace::Detach() {
    host.reset();
}
bool Workspace::Dragging() const {
    return host && host->drag != Detached;
}
int Workspace::ToolbarHeight() const {
    return host ? host->Scale(30) : 0;
}
int Workspace::StatusHeight() const {
    return host ? host->Scale(24) : 0;
}
Workspace::Command Workspace::Toolbar(bool show, unsigned checks, bool giEnabled) {
    if (!host)
        return None;
    auto& h = *host;
    RECT client{};
    GetClientRect(h.owner, &client);
    Place(h.toolbar, show ? Rect{0, 0, int(client.right), ToolbarHeight()} : Rect{});
    if (!show) {
        for (auto c : {h.status, h.task, h.progress})
            Place(c, {});
    }
    unsigned mask = checks | (unsigned(giEnabled) << 24);
    if (mask != h.lastMask) {
        h.lastMask = mask;
        for (int i = 0; i < Task; ++i)
            SendMessageW(h.toolbar, TB_CHECKBUTTON, Base + i, MAKELONG((checks >> i) & 1, 0));
        SendMessageW(h.toolbar, TB_ENABLEBUTTON, Base + GI, MAKELONG(giEnabled, 0));
    }
    auto action = std::exchange(h.pending, None);
    return !show || h.blocked || (action == GI && !giEnabled) ? None : action;
}
void Workspace::Status(const std::string& text, bool task, float progress) {
    if (!host)
        return;
    auto& h = *host;
    RECT r{};
    GetClientRect(h.owner, &r);
    int ht = StatusHeight(), y = r.bottom - ht, x = r.right;
    int tw = task ? h.Scale(60) : 0;
    Place(h.task, {x - tw, y, tw, ht});
    x -= tw;
    int pw = progress >= 0 ? std::min(h.Scale(180), x / 3) : 0;
    Place(h.progress, {x - pw, y, pw, ht});
    int pos = int(100 * std::clamp(progress, 0.f, 1.f));
    if (pos != h.lastProgress) {
        SendMessageW(h.progress, PBM_SETPOS, pos, 0);
        h.lastProgress = pos;
    }
    Place(h.status, {0, y, x - pw, ht});
    if (h.message != text) {
        auto wide = Wide(text);
        SendMessageW(h.status, SB_SETTEXTW, SBT_NOTABPARSING, LPARAM(wide.c_str()));
        SendMessageW(h.status, SB_SETTIPTEXTW, 0, LPARAM(wide.c_str()));
        h.message = text;
    }
}
void Workspace::Arrange(Flags flags, Rect bounds, bool tools, bool blocked) {
    stage = bounds;
    bodies = {};
    if (!host)
        return;
    auto& h = *host;
    if (h.blocked != blocked) {
        h.blocked = blocked;
        for (auto c : h.tabs)
            EnableWindow(c, !blocked);
        EnableWindow(h.toolbar, !blocked);
        EnableWindow(h.task, !blocked);
    }
    if (h.close != Count)
        *flags[std::exchange(h.close, Count)] = false;
    std::array<std::vector<Tool>, SideCount> groups;
    for (int i = 0; i < Count; ++i) {
        bool on = *flags[i];
        if (on && initialized && !visible[i] && focus == Count)
            Focus(Tool(i));
        visible[i] = on;
        if (on && settings.dock[i] != Detached)
            groups[settings.dock[i]].push_back(Tool(i));
    }
    initialized = true;
    const int gap = h.Scale(5), head = h.Scale(24);
    const int columns = int(!groups[Left].empty()) + int(!groups[Right].empty());
    const int limit = std::max(0, (bounds.w - h.Scale(280)) / std::max(1, columns) - gap);
    for (auto side : {Left, Right, Bottom}) {
        Rect header{}, grip{};
        auto& items = groups[side];
        if (tools && !items.empty()) {
            auto& body = bodies[side];
            const int wanted = h.Scale(settings.extent[side]);
            if (side != Bottom && limit >= h.Scale(120) && stage.h > head + 4) {
                const int width = std::min(wanted, limit);
                const int x = side == Left ? stage.x : stage.x + stage.w - width;
                header = {x, stage.y, width, head};
                grip = {side == Left ? x + width : x - gap, stage.y, gap, stage.h};
                body = {x, stage.y + head, width, stage.h - head};
                if (side == Left)
                    stage.x += width + gap;
                stage.w -= width + gap;
            } else if (side == Bottom && stage.h >= h.Scale(360) && stage.w >= h.Scale(200)) {
                int high = std::min(wanted, stage.h / 3);
                const int y = stage.y + stage.h - high;
                header = {stage.x, y, stage.w, head};
                grip = {stage.x, y - gap, stage.w, gap};
                body = {stage.x, y + head, stage.w, high - head};
                stage.h -= high + gap;
            }
        }
        h.Sync(side, items, header, grip);
    }
    focus = Count;
}
#else
bool Workspace::Attach(SDL_Window*) {
    return false;
}
void Workspace::Detach() {}
bool Workspace::Dragging() const {
    return false;
}
int Workspace::ToolbarHeight() const {
    return 0;
}
int Workspace::StatusHeight() const {
    return 0;
}
Workspace::Command Workspace::Toolbar(bool, unsigned, bool) {
    return None;
}
void Workspace::Status(const std::string&, bool, float) {}
void Workspace::Arrange(Flags, Rect bounds, bool, bool) {
    stage = bounds;
}
#endif
} // namespace editor
