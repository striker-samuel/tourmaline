// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_native_window.h"
#ifdef EDITOR_NATIVE_TOOLS
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <SDL3/SDL.h>
#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <cstdarg>
#include <cstdio>
#include <d2d1.h>
#include <d3d11.h>
#include <dcomp.h>
#include <deque>
#include <dwrite.h>
#include <map>
#include <utility>
#include <vector>
#include <windowsx.h>
#include <wrl/client.h>
namespace editor::native {
using Microsoft::WRL::ComPtr;
std::wstring Wide(std::string_view text) {
    auto n = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    std::wstring out(n, 0);
    if (n)
        MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), out.data(), n);
    return out;
}
namespace {
HWND owner{};
ComPtr<ID2D1Factory> factory;
ComPtr<IDWriteFactory> write;
constexpr wchar_t toolClass[] = L"Tourmaline.Tool";
constexpr wchar_t canvasClass[] = L"Tourmaline.Canvas";
D2D1_POINT_2F xy(Point p) {
    return {p.x, p.y};
}
int Scale(HWND h, int n) {
    return MulDiv(n, int(GetDpiForWindow(h)), 96);
}
HWND Widget(HWND parent, const wchar_t* type, const wchar_t* label, DWORD style) {
    HWND w = CreateWindowExW(0,
                             type,
                             label,
                             WS_CHILD | WS_CLIPSIBLINGS | style,
                             0,
                             0,
                             1,
                             1,
                             parent,
                             nullptr,
                             GetModuleHandleW(nullptr),
                             nullptr);
    SendMessageW(w, WM_SETFONT, WPARAM(GetStockObject(DEFAULT_GUI_FONT)), 0);
    return w;
}
void Place(HWND h, int x, int y, int w, int height) {
    RECT r{};
    GetWindowRect(h, &r);
    MapWindowPoints(nullptr, GetParent(h), reinterpret_cast<POINT*>(&r), 2);
    if (r.left != x || r.top != y || r.right - r.left != w || r.bottom - r.top != height ||
        !(GetWindowLongPtrW(h, GWL_STYLE) & WS_VISIBLE))
        SetWindowPos(h, nullptr, x, y, w, height, SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
}
} // namespace
struct Drawing::State {
    HWND root{}, canvas{}, hint{}, tip{};
    std::string command;
    std::wstring caption, lastCaption;
    struct Action {
        HWND hwnd{};
        std::wstring help;
    };
    std::map<std::string, Action> actions;
    std::map<std::string, float> widths;
    std::map<int, ComPtr<IDWriteTextFormat>> formats;
    ComPtr<ID2D1RenderTarget> target;
    ComPtr<ID2D1SolidColorBrush> brush;
    ComPtr<ID2D1Bitmap> raster;
    std::deque<Pointer> queue;
    Pointer input;
    Point prev{}, anchor{};
    bool del = false, drawn = false;
    char shortcut = 0;
    int x = 0, y = 0, w = 0, h = 0;
    HCURSOR cursor{};
    void Reset() {
        input = {};
        prev = {};
        queue.clear();
        command.clear();
        del = false;
        shortcut = 0;
    }
    void Flush() {
        queue.push_back(input);
        input.click = input.right = input.twice = input.released = input.escape = false;
        input.wheel = 0;
    }
    static LRESULT CALLBACK Proc(HWND hwnd, UINT m, WPARAM wp, LPARAM lp) {
        auto* p = reinterpret_cast<State*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (m == WM_NCCREATE) {
            p = static_cast<State*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, LONG_PTR(p));
        }
        if (!p)
            return DefWindowProcW(hwnd, m, wp, lp);
        auto& i = p->input;
        auto move = [&](int x, int y) {
            i.mouse = {float(x), float(y)};
            RECT rc{};
            GetClientRect(hwnd, &rc);
            i.hover = PtInRect(&rc, {x, y}) != 0;
            i.ctrl = GetKeyState(VK_CONTROL) < 0;
            i.alt = GetKeyState(VK_MENU) < 0;
            i.shift = GetKeyState(VK_SHIFT) < 0;
            i.drag = {i.mouse.x - p->anchor.x, i.mouse.y - p->anchor.y};
            if (i.down)
                i.dragMaxSquared =
                    std::max(i.dragMaxSquared, i.drag.x * i.drag.x + i.drag.y * i.drag.y);
        };
        switch (m) {
        case WM_ERASEBKGND:
            return 1;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT && p->cursor) {
                SetCursor(p->cursor);
                return TRUE;
            }
            break;
        case WM_MOUSEMOVE: {
            move(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            TRACKMOUSEEVENT t{sizeof(t), TME_LEAVE, hwnd, 0};
            TrackMouseEvent(&t);
            return 0;
        }
        case WM_MOUSELEAVE:
            i.hover = false;
            return 0;
        case WM_MOUSEWHEEL: {
            POINT pos{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pos);
            move(pos.x, pos.y);
            i.wheel += float(GET_WHEEL_DELTA_WPARAM(wp)) / WHEEL_DELTA;
            return 0;
        }
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
        case WM_MBUTTONDOWN:
        case WM_RBUTTONDOWN:
            SetFocus(hwnd);
            move(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (m == WM_MBUTTONDOWN) {
                p->prev = i.mouse;
                i.middle = true;
                SetCapture(hwnd);
            } else if (m == WM_RBUTTONDOWN) {
                i.right = i.rightDown = true;
                p->prev = i.mouse;
                SetCapture(hwnd);
            } else {
                i.dragMaxSquared = 0;
                i.down = i.click = true;
                i.twice = m == WM_LBUTTONDBLCLK;
                p->anchor = i.mouse;
                i.drag = {};
                SetCapture(hwnd);
            }
            p->Flush();
            return 0;
        case WM_LBUTTONUP:
        case WM_RBUTTONUP:
        case WM_MBUTTONUP:
            move(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (m == WM_LBUTTONUP) {
                i.released = i.down;
                i.down = false;
            } else if (m == WM_RBUTTONUP)
                i.rightDown = false;
            else
                i.middle = false;
            p->Flush();
            if (!i.down && !i.middle && !i.rightDown && GetCapture() == hwnd)
                ReleaseCapture();
            return 0;
        case WM_CAPTURECHANGED:
            if (i.down || i.middle || i.rightDown) {
                i.down = i.middle = i.rightDown = false;
                i.escape = true;
                p->Flush();
            }
            return 0;
        case WM_KEYDOWN:
            // Only the canvas consumes document keys. Edit controls keep their own shortcuts.
            if (!(lp & (1L << 30)) && GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) >= 0 &&
                (wp == 'S' || wp == 'Y' || wp == 'Z'))
                p->shortcut = wp == 'Z' && GetKeyState(VK_SHIFT) < 0 ? 'Y' : char(wp);
            if (wp == VK_ESCAPE)
                i.escape = true;
            if (wp == VK_DELETE || wp == VK_BACK)
                p->del = true;
            return 0;
        }
        return DefWindowProcW(hwnd, m, wp, lp);
    }
    void Prepare() {
        RECT rc{};
        GetClientRect(root, &rc);
        w = rc.right;
        h = rc.bottom;
        x = y = Scale(root, 4);
        drawn = false;
    }
    void Open(HWND frame) {
        root = frame;
        canvas = CreateWindowExW(0,
                                 canvasClass,
                                 L"",
                                 WS_CHILD | WS_CLIPSIBLINGS | WS_TABSTOP,
                                 0,
                                 0,
                                 1,
                                 1,
                                 root,
                                 nullptr,
                                 GetModuleHandleW(nullptr),
                                 this);
        hint =
            Widget(root, L"STATIC", L"", SS_LEFT | SS_CENTERIMAGE | SS_NOPREFIX | SS_ENDELLIPSIS);
        tip = CreateWindowExW(WS_EX_TOPMOST,
                              TOOLTIPS_CLASSW,
                              nullptr,
                              TTS_ALWAYSTIP | TTS_NOPREFIX | WS_POPUP,
                              0,
                              0,
                              0,
                              0,
                              root,
                              nullptr,
                              GetModuleHandleW(nullptr),
                              nullptr);
        SendMessageW(tip, TTM_SETMAXTIPWIDTH, 0, 360);
    }
    void Resize() {
        auto size = D2D1::SizeU(w, h);
        if (target &&
            (target->GetPixelSize().width != size.width ||
             target->GetPixelSize().height != size.height) &&
            FAILED(static_cast<ID2D1HwndRenderTarget*>(target.Get())->Resize(size))) {
            raster.Reset();
            brush.Reset();
            target.Reset();
        }
        if (!target && factory) {
            ComPtr<ID2D1HwndRenderTarget> window;
            auto props = D2D1::RenderTargetProperties();
            props.dpiX = props.dpiY = 96;
            if (SUCCEEDED(factory->CreateHwndRenderTarget(
                    props,
                    D2D1::HwndRenderTargetProperties(
                        canvas, size, D2D1_PRESENT_OPTIONS_IMMEDIATELY),
                    &window))) {
                target = window;
                if (FAILED(target->CreateSolidColorBrush(D2D1::ColorF(0), &brush)))
                    target.Reset();
            }
        }
    }
    ID2D1Brush* Color(uint32_t c) {
        brush->SetColor(D2D1::ColorF((c & 255) / 255.f,
                                     ((c >> 8) & 255) / 255.f,
                                     ((c >> 16) & 255) / 255.f,
                                     (c >> 24) / 255.f));
        return brush.Get();
    }
    IDWriteTextFormat* Font(float size) {
        int key = int(std::round(size * 4));
        auto& format = formats[key];
        if (!format && write)
            write->CreateTextFormat(L"Segoe UI",
                                    nullptr,
                                    DWRITE_FONT_WEIGHT_MEDIUM,
                                    DWRITE_FONT_STYLE_NORMAL,
                                    DWRITE_FONT_STRETCH_NORMAL,
                                    float(key) * .25f,
                                    L"",
                                    &format);
        return format.Get();
    }
    template <class F> void Path(Point start, uint32_t color, float thickness, F points) {
        if (!target)
            return;
        ComPtr<ID2D1PathGeometry> path;
        ComPtr<ID2D1GeometrySink> sink;
        if (FAILED(factory->CreatePathGeometry(&path)) || FAILED(path->Open(&sink)))
            return;
        sink->BeginFigure(xy(start),
                          thickness ? D2D1_FIGURE_BEGIN_HOLLOW : D2D1_FIGURE_BEGIN_FILLED);
        points(sink.Get());
        sink->EndFigure(thickness ? D2D1_FIGURE_END_OPEN : D2D1_FIGURE_END_CLOSED);
        if (FAILED(sink->Close()))
            return;
        if (thickness)
            target->DrawGeometry(path.Get(), Color(color), thickness);
        else
            target->FillGeometry(path.Get(), Color(color));
    }
};
bool Drawing::Button(const char* name, const char* help, bool checked, bool enabled) {
    auto& s = state;
    enabled = enabled && !PropertyForm::Current()->Disabled();
    auto& action = s.actions[name];
    const int height = Scale(s.root, 24), gap = Scale(s.root, 3);
    int width = int(Width(name)) + Scale(s.root, 16);
    if (!action.hwnd) {
        action.hwnd = Widget(s.root, L"BUTTON", Wide(name).c_str(), BS_CHECKBOX | BS_PUSHLIKE);
        action.help = Wide(help);
        TOOLINFOW t{sizeof(t)};
        t.hwnd = s.root;
        t.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        t.uId = UINT_PTR(action.hwnd);
        t.lpszText = action.help.data();
        SendMessageW(s.tip, TTM_ADDTOOLW, 0, LPARAM(&t));
    }
    if (s.x + width > s.w && s.x > Scale(s.root, 4)) {
        s.x = gap;
        s.y += height + gap;
    }
    Place(action.hwnd, s.x, s.y, width, height);
    s.x += width + gap;
    if (bool(IsWindowEnabled(action.hwnd)) != enabled)
        EnableWindow(action.hwnd, enabled);
    if (bool(SendMessageW(action.hwnd, BM_GETCHECK, 0, 0)) != checked)
        SendMessageW(action.hwnd, BM_SETCHECK, checked, 0);
    return enabled && s.command == name;
}
Point Drawing::Size() const {
    return {float(state.w), float(state.h)};
}
float Drawing::Width(const char* text) const {
    auto& s = state;
    if (!write || !text || !*text)
        return 0;
    if (s.widths.size() > 4096)
        s.widths.clear();
    auto [slot, fresh] = s.widths.try_emplace(text, 0.f);
    if (fresh) {
        auto t = Wide(text);
        ComPtr<IDWriteTextLayout> layout;
        if (auto* format = s.Font(15);
            format && SUCCEEDED(write->CreateTextLayout(
                          t.data(), UINT32(t.size()), format, 8192, 4096, &layout))) {
            DWRITE_TEXT_METRICS metrics{};
            if (SUCCEEDED(layout->GetMetrics(&metrics)))
                slot->second = metrics.widthIncludingTrailingWhitespace;
        }
    }
    return slot->second;
}
Pointer Drawing::Start() {
    auto& s = state;
    s.drawn = true;
    s.command.clear();
    s.cursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
    int top = s.actions.empty() ? 0 : s.y + Scale(s.root, 28), footer = Scale(s.root, 21);
    s.h = std::max(1, s.h - top - footer);
    s.w = std::max(1, s.w);
    Place(s.canvas, 0, top, s.w, s.h);
    Place(s.hint, Scale(s.root, 5), top + s.h, s.w, footer);
    s.Resize();
    if (s.target) {
        s.target->BeginDraw();
        s.target->Clear(D2D1::ColorF(0x151b23));
    }
    s.caption.clear();
    Pointer i;
    if (!s.queue.empty()) {
        i = s.queue.front();
        s.queue.pop_front();
    } else {
        i = s.input;
        s.input.wheel = 0;
        s.input.escape = false;
    }
    i.delta = {i.mouse.x - s.prev.x, i.mouse.y - s.prev.y};
    if (i.click || (!i.down && !i.released))
        i.drag = {};
    s.prev = i.mouse;
    if (PropertyForm::Current()->Disabled() || !IsWindowEnabled(GetParent(s.root)))
        return {};
    return i;
}
void Drawing::Finish() {
    if (state.target && FAILED(state.target->EndDraw())) {
        state.raster.Reset();
        state.brush.Reset();
        state.target.Reset();
    }
    if (state.caption.empty())
        state.caption = L"Middle drag to pan    \u2022    Wheel to zoom    \u2022    Shift-click "
                        L"to extend selection";
    if (state.caption != state.lastCaption) {
        state.lastCaption = state.caption;
        SetWindowTextW(state.hint, state.caption.c_str());
    }
    if (state.input.hover)
        SetCursor(state.cursor);
}
void Drawing::Hint(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    char line[1024]{};
    std::vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    state.caption = Wide(line);
}
void Drawing::MoveCursor(bool resize) {
    state.cursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(resize ? 32642 : 32646));
}
void Drawing::PushClipRect(Point a, Point b, bool) {
    if (state.target)
        state.target->PushAxisAlignedClip({a.x, a.y, b.x, b.y}, D2D1_ANTIALIAS_MODE_ALIASED);
}
void Drawing::PopClipRect() {
    if (state.target)
        state.target->PopAxisAlignedClip();
}
void Drawing::AddRectFilled(Point p, Point q, uint32_t c, float radius) {
    if (state.target)
        state.target->FillRoundedRectangle({{p.x, p.y, q.x, q.y}, radius, radius}, state.Color(c));
}
void Drawing::AddRect(Point p, Point q, uint32_t c, float radius, int, float thickness) {
    if (state.target)
        state.target->DrawRoundedRectangle(
            {{p.x, p.y, q.x, q.y}, radius, radius}, state.Color(c), thickness);
}
void Drawing::AddCircle(Point p, float radius, uint32_t c, int, float thickness) {
    if (state.target)
        state.target->DrawEllipse({xy(p), radius, radius}, state.Color(c), thickness);
}
void Drawing::AddCircleFilled(Point p, float radius, uint32_t c) {
    if (state.target)
        state.target->FillEllipse({xy(p), radius, radius}, state.Color(c));
}
void Drawing::AddLine(Point p, Point q, uint32_t c, float thickness) {
    if (state.target)
        state.target->DrawLine(xy(p), xy(q), state.Color(c), thickness);
}
void Drawing::Raster(Point a, Point b, const uint32_t* rgba, int w, int h) {
    if (!state.target || !rgba || w < 2 || h < 2)
        return;
    auto& bitmap = state.raster;
    const auto size = D2D1::SizeU(w, h);
    if (bitmap && (bitmap->GetPixelSize().width != size.width ||
                   bitmap->GetPixelSize().height != size.height))
        bitmap.Reset();
    if (!bitmap) {
        const auto props = D2D1::BitmapProperties(
            D2D1::PixelFormat(DXGI_FORMAT_R8G8B8A8_UNORM, D2D1_ALPHA_MODE_IGNORE));
        if (FAILED(state.target->CreateBitmap(size, rgba, w * 4, props, &bitmap)))
            return;
    } else if (FAILED(bitmap->CopyFromMemory(nullptr, rgba, w * 4)))
        return;
    state.target->DrawBitmap(bitmap.Get(),
                             {a.x, a.y, b.x, b.y},
                             1.f,
                             D2D1_BITMAP_INTERPOLATION_MODE_LINEAR,
                             {.5f, .5f, float(w) - .5f, float(h) - .5f});
}
void Drawing::AddQuad(Point a, Point b, Point c, Point d, uint32_t color, float thickness) {
    AddLine(a, b, color, thickness);
    AddLine(b, c, color, thickness);
    AddLine(c, d, color, thickness);
    AddLine(d, a, color, thickness);
}
void Drawing::AddTriangleFilled(Point p, Point q, Point r, uint32_t c) {
    state.Path(p, c, 0, [&](auto* sink) {
        sink->AddLine(xy(q));
        sink->AddLine(xy(r));
    });
}
void Drawing::AddBezierCubic(Point a, Point b, Point c, Point d, uint32_t color, float thickness) {
    state.Path(a, color, thickness, [&](auto* sink) { sink->AddBezier({xy(b), xy(c), xy(d)}); });
}
void Drawing::AddText(float size, Point p, uint32_t color, const char* text, float wrap) {
    if (!state.target)
        return;
    auto* f = state.Font(size);
    if (!f)
        return;
    auto t = Wide(text);
    state.target->DrawText(t.data(),
                           UINT32(t.size()),
                           f,
                           {p.x, p.y - 2, p.x + (wrap ? wrap : 16384), p.y + 4096},
                           state.Color(color));
}
namespace {
// DirectComposition puts an alpha layer above the Vulkan client and below
// child windows. It never takes focus, captures input or reads the swapchain.
struct ViewportLayer {
    ComPtr<ID3D11Device> graphics;
    ComPtr<IDCompositionDevice> compositor;
    ComPtr<IDCompositionTarget> target;
    ComPtr<IDCompositionVisual> visual;
    ComPtr<IDCompositionSurface> pixels;
    Drawing::State state;
    Drawing draw{state};
    bool begun = false;
    HRESULT Open() {
        if (!factory || !owner)
            return E_FAIL;
        HRESULT result = D3D11CreateDevice(nullptr,
                                           D3D_DRIVER_TYPE_HARDWARE,
                                           nullptr,
                                           D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                           nullptr,
                                           0,
                                           D3D11_SDK_VERSION,
                                           &graphics,
                                           nullptr,
                                           nullptr);
        if (FAILED(result))
            return result;
        ComPtr<IDXGIDevice> dxgi;
        if (FAILED(result = graphics.As(&dxgi)))
            return result;
        if (FAILED(result = DCompositionCreateDevice(dxgi.Get(), IID_PPV_ARGS(&compositor))))
            return result;
        if (FAILED(result = compositor->CreateTargetForHwnd(owner, FALSE, &target)))
            return result;
        if (FAILED(result = compositor->CreateVisual(&visual)))
            return result;
        return target->SetRoot(visual.Get());
    }
    HRESULT Start(int w, int h) {
        HRESULT result;
        if (w != state.w || h != state.h || !pixels) {
            pixels.Reset();
            if (FAILED(
                    result = compositor->CreateSurface(
                        w, h, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_ALPHA_MODE_PREMULTIPLIED, &pixels)))
                return result;
            if (FAILED(result = visual->SetContent(pixels.Get())))
                return result;
            state.w = w;
            state.h = h;
        }
        POINT offset{};
        ComPtr<IDXGISurface> surface;
        if (FAILED(result = pixels->BeginDraw(nullptr, IID_PPV_ARGS(&surface), &offset)))
            return result;
        begun = true;
        const auto props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM, D2D1_ALPHA_MODE_PREMULTIPLIED),
            96,
            96);
        if (FAILED(result = factory->CreateDxgiSurfaceRenderTarget(
                       surface.Get(), &props, &state.target)))
            return result;
        if (FAILED(result = state.target->CreateSolidColorBrush(D2D1::ColorF(0), &state.brush))) {
            state.target.Reset();
            return result;
        }
        state.target->BeginDraw();
        state.target->SetTransform(D2D1::Matrix3x2F::Translation(float(offset.x), float(offset.y)));
        state.target->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        state.target->Clear(D2D1::ColorF(0, 0.f));
        return S_OK;
    }
    HRESULT Finish() {
        if (!begun)
            return S_OK;
        begun = false;
        HRESULT status = state.target ? state.target->EndDraw() : E_FAIL;
        state.brush.Reset();
        state.target.Reset();
        HRESULT end = pixels->EndDraw();
        if (FAILED(status))
            return status;
        if (FAILED(end))
            return end;
        return compositor->Commit();
    }
    ~ViewportLayer() {
        Finish();
    }
};
std::unique_ptr<ViewportLayer> overlay;
int cooldown = 0;
} // namespace
Drawing* Viewport() {
    return &overlay->draw;
}
bool BeginViewport(int width, int height) {
    if (!overlay)
        overlay = std::make_unique<ViewportLayer>();
    if (width <= 0 || height <= 0)
        return false;
    if (cooldown > 0) {
        --cooldown;
        return false;
    }
    HRESULT result = S_OK;
    if (!overlay->visual)
        result = overlay->Open();
    if (SUCCEEDED(result))
        result = overlay->Start(width, height);
    if (FAILED(result)) {
        SDL_Log("Editor viewport overlay failed to start (0x%08lx)", result);
        overlay = std::make_unique<ViewportLayer>();
        cooldown = 120;
        return false;
    }
    return true;
}
bool EndViewport() {
    if (!overlay)
        return false;
    HRESULT result = overlay->Finish();
    if (FAILED(result)) {
        SDL_Log("Editor viewport overlay failed to present (0x%08lx)", result);
        overlay.reset();
        return false;
    }
    return true;
}
bool OwnsPointer() {
    POINT cursor{};
    return owner && GetCursorPos(&cursor) && WindowFromPoint(cursor) == owner;
}
bool HasKeyboard() {
    return owner && GetFocus() == owner;
}
int PickMode(const char* const* names, int count, unsigned checked) {
    if (!owner)
        return -1;
    auto menu = CreatePopupMenu();
    if (!menu)
        return -1;
    for (int i = 0; i < count; ++i) {
        if (!names[i])
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
        else
            AppendMenuW(menu,
                        MF_STRING | ((checked & (1u << i)) ? MF_CHECKED : 0),
                        i + 1,
                        Wide(names[i]).c_str());
    }
    POINT cursor{};
    GetCursorPos(&cursor);
    int id = TrackPopupMenu(menu,
                            TPM_RETURNCMD | TPM_NONOTIFY | TPM_RIGHTBUTTON,
                            cursor.x,
                            cursor.y,
                            0,
                            owner,
                            nullptr);
    DestroyMenu(menu);
    return id - 1;
}

namespace {
struct Tool {
    HWND h{}, body{}, canvasHost{};
    bool seen = false, closed = false, docked = false, hasSurface = false;
    PropertyForm form;
    Drawing::State surface;
    std::string menu, pending;
    std::vector<std::string> labels;
    HMENU choices{};
    bool selecting = false;

    ~Tool() {
        if (choices)
            DestroyMenu(choices);
        form = {};
        if (h)
            DestroyWindow(h);
    }
    static LRESULT CALLBACK Proc(HWND hwnd, UINT m, WPARAM wp, LPARAM lp) {
        auto* t = reinterpret_cast<Tool*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (m == WM_NCCREATE) {
            t = static_cast<Tool*>(reinterpret_cast<CREATESTRUCTW*>(lp)->lpCreateParams);
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, LONG_PTR(t));
        }
        if (!t)
            return DefWindowProcW(hwnd, m, wp, lp);
        if (m == WM_NCDESTROY && hwnd == t->h)
            t->h = nullptr;
        if (m == WM_CLOSE) {
            t->closed = true;
            ShowWindow(hwnd, SW_HIDE);
            return 0;
        }
        if (m == WM_GETMINMAXINFO) {
            auto* p = reinterpret_cast<MINMAXINFO*>(lp);
            p->ptMinTrackSize = {Scale(hwnd, t->hasSurface ? 560 : 240), Scale(hwnd, 200)};
            return 0;
        }
        if (m == WM_COMMAND && lp && HIWORD(wp) == BN_CLICKED) {
            for (auto& [key, action] : t->surface.actions)
                if (action.hwnd == HWND(lp)) {
                    t->surface.command = key;
                    SetFocus(t->surface.canvas);
                    return 0;
                }
        }
        return DefWindowProcW(hwnd, m, wp, lp);
    }
    bool Open(const char* title, int width, int height, int sidebar, Workspace::Rect dock) {
        hasSurface = sidebar > 0;
        docked = dock.usable();
        RECT rc{};
        GetWindowRect(owner, &rc);
        width = std::min<int>(rc.right - rc.left, Scale(owner, width));
        height = std::min<int>(rc.bottom - rc.top, Scale(owner, height));
        h = CreateWindowExW(docked ? 0 : WS_EX_TOOLWINDOW,
                            toolClass,
                            Wide(title).c_str(),
                            (docked ? WS_CHILD : WS_OVERLAPPEDWINDOW) | WS_CLIPCHILDREN |
                                WS_CLIPSIBLINGS,
                            rc.left + (rc.right - rc.left - width) / 2,
                            rc.top + (rc.bottom - rc.top - height) / 2,
                            width,
                            height,
                            owner,
                            nullptr,
                            GetModuleHandleW(nullptr),
                            this);
        if (!h)
            return false;
        body = Widget(h, L"STATIC", L"", WS_CLIPCHILDREN | WS_VSCROLL);
        if (!body || !form.Attach(body))
            return false;
        if (hasSurface) {
            canvasHost = CreateWindowExW(0,
                                         toolClass,
                                         L"",
                                         WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
                                         0,
                                         0,
                                         1,
                                         1,
                                         h,
                                         nullptr,
                                         GetModuleHandleW(nullptr),
                                         this);
            surface.Open(canvasHost);
            if (!surface.canvas || !surface.hint)
                return false;
        }
        return true;
    }
};
thread_local std::map<std::string, std::unique_ptr<Tool>> windows;
thread_local Tool* current = nullptr;
bool blocked = false;
Tool* modal = nullptr;
bool ownerDisabled = false;
void ReleaseOwner() {
    modal = nullptr;
    if (ownerDisabled && owner) {
        EnableWindow(owner, TRUE);
        SetActiveWindow(owner);
    }
    ownerDisabled = false;
}
} // namespace
void Attach(SDL_Window* w) {
    owner = static_cast<HWND>(SDL_GetPointerProperty(
        SDL_GetWindowProperties(w), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    auto reg = [](const wchar_t* name, WNDPROC proc) {
        WNDCLASSW cls{};
        cls.style = CS_DBLCLKS;
        cls.hCursor = LoadCursorW(nullptr, MAKEINTRESOURCEW(32512));
        cls.hInstance = GetModuleHandleW(nullptr);
        cls.hbrBackground = GetSysColorBrush(COLOR_BTNFACE);
        cls.lpfnWndProc = proc;
        cls.lpszClassName = name;
        RegisterClassW(&cls);
    };
    reg(toolClass, Tool::Proc);
    reg(canvasClass, Drawing::State::Proc);
    D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED, factory.GetAddressOf());
    DWriteCreateFactory(DWRITE_FACTORY_TYPE_SHARED,
                        __uuidof(IDWriteFactory),
                        reinterpret_cast<IUnknown**>(write.GetAddressOf()));
}
void Detach() {
    ReleaseOwner();
    current = nullptr;
    windows.clear();
    overlay.reset();
    cooldown = 0;
    factory.Reset();
    write.Reset();
    owner = nullptr;
}
void FrameStart(bool modal) {
    blocked = modal;
    for (auto& [name, t] : windows)
        t->seen = false;
}
bool Blocking() {
    return modal != nullptr;
}
bool BeginModal(const char* title, bool& requested, int width, int height) {
    if (!requested || blocked)
        return false;
    auto it = windows.find(title);
    if (modal && (it == windows.end() || it->second.get() != modal))
        return false;
    if (!Begin(title, &requested, width, height))
        return false;
    if (!modal) {
        modal = current;
        ownerDisabled = IsWindowEnabled(owner);
        if (ownerDisabled)
            EnableWindow(owner, FALSE);
        SetActiveWindow(modal->h);
        for (auto& [key, t] : windows)
            if (t.get() != modal)
                EnableWindow(t->h, FALSE);
    }
    return true;
}
void FrameEnd() {
    if (modal && !modal->seen)
        ReleaseOwner();
    for (auto& [name, t] : windows)
        if (!t->seen && IsWindowVisible(t->h)) {
            ShowWindow(t->h, SW_HIDE);
            t->surface.Reset();
            t->pending.clear();
            t->menu.clear();
            t->form.Begin(nullptr, 0);
            t->form.End();
        }
}
bool SceneDrop(const Selection& e, int x, int y, int width, int height) {
    POINT p{e.dropX, e.dropY};
    if (WindowFromPoint(p) != owner)
        return false;
    ScreenToClient(owner, &p);
    return p.x >= x && p.y >= y && p.x < x + width && p.y < y + height;
}
void* Owner() {
    return current ? current->h : owner;
}
bool Begin(const char* title,
           bool* open,
           int width,
           int height,
           int sidebar,
           Workspace::Rect dock) {
    if (!owner || current || !open || !*open)
        return false;
    auto& ptr = windows[title];
    if (ptr && ptr->docked != dock.usable())
        ptr.reset();
    if (!ptr) {
        ptr = std::make_unique<Tool>();
        if (!ptr->Open(title, width, height, sidebar, dock)) {
            windows.erase(title);
            SDL_Log("Could not create editor tool %s (%lu)", title, GetLastError());
            return false;
        }
    }
    auto& t = *ptr;
    if (t.closed) {
        *open = false;
        t.closed = false;
        t.surface.Reset();
        t.pending.clear();
        t.menu.clear();
        t.form.Begin(nullptr, 0);
        t.form.End();
        return false;
    }
    t.seen = true;
    bool disable = blocked || (modal && modal != &t);
    if (bool(IsWindowEnabled(t.h)) == disable)
        EnableWindow(t.h, !disable);
    if (t.docked)
        Place(t.h, dock.x, dock.y, dock.w, dock.h);
    else if (!(GetWindowLongPtrW(t.h, GWL_STYLE) & WS_VISIBLE))
        ShowWindow(t.h, disable ? SW_SHOWNOACTIVATE : SW_SHOW);
    if (IsIconic(t.h))
        return false;
    RECT rc{};
    GetClientRect(t.h, &rc);
    int left = 0, top = 0;
    if (t.hasSurface) {
        if (rc.right < Scale(t.h, 590)) {
            top = rc.bottom / 2;
            Place(t.canvasHost, 0, 0, rc.right, top);
        } else {
            left =
                std::max(1, int(rc.right) - std::min(Scale(t.h, sidebar), int(rc.right) * 2 / 5));
            Place(t.canvasHost, 0, 0, left, rc.bottom);
        }
        t.surface.Prepare();
    }
    Place(t.body, left, top, rc.right - left, rc.bottom - top);
    t.form.Begin(&t, 0);
    current = &t;
    return true;
}
void End() {
    if (!current)
        return;
    auto& t = *current;
    if (t.hasSurface && !t.surface.drawn) {
        for (auto& [name, a] : t.surface.actions)
            ShowWindow(a.hwnd, SW_HIDE);
        if (IsWindowVisible(t.surface.canvas))
            ShowWindow(t.surface.canvas, SW_HIDE);
        if (IsWindowVisible(t.surface.hint))
            ShowWindow(t.surface.hint, SW_HIDE);
        t.surface.Reset();
    }
    t.surface.del = false;
    t.surface.shortcut = 0;
    t.form.End();
    current = nullptr;
}
Drawing Surface() {
    return Drawing(current->surface);
}
bool Focused() {
    const HWND focus = GetFocus();
    return current && focus && (focus == current->h || IsChild(current->h, focus));
}
bool CtrlPressed(char key) {
    return current && current->surface.shortcut == key && GetFocus() == current->surface.canvas &&
           !current->form.Disabled();
}
bool DeletePressed() {
    return current && current->surface.del && GetFocus() == current->surface.canvas;
}
bool Confirm(const char* question) {
    return MessageBoxW(HWND(Owner()),
                       Wide(question).c_str(),
                       L"Tourmaline",
                       MB_YESNO | MB_DEFBUTTON2 | MB_ICONWARNING) == IDYES;
}
void Clipboard(const char* value) {
    SDL_SetClipboardText(value);
}
bool Menu(const char* label, const char* preview, bool context) {
    auto& t = *current;
    t.selecting = t.menu == label && !t.pending.empty();
    std::string text = label;
    if (preview)
        text = text.starts_with("##") ? preview : text + " - " + preview;
    bool request = !context && t.form.Action((text + "  \xe2\x96\xbe").c_str());
    if (!request && !t.selecting && (!context || t.menu != label))
        return false;
    t.labels.clear();
    t.menu = label;
    if (!t.selecting)
        t.choices = CreatePopupMenu();
    return true;
}
void Context(const char* label) {
    current->menu = label;
    current->pending.clear();
}
void Category(const char* title) {
    if (current->choices)
        AppendMenuW(current->choices, MF_STRING | MF_DISABLED, 0, Wide(title).c_str());
}
bool Item(const char* name, bool checked, bool enabled) {
    auto& t = *current;
    if (t.selecting)
        return enabled && t.pending == name;
    t.labels.emplace_back(name);
    auto label = t.labels.back();
    label.resize(std::min(label.size(), label.find("##")));
    if (t.choices)
        AppendMenuW(t.choices,
                    MF_STRING | (enabled ? 0 : MF_GRAYED) | (checked ? MF_CHECKED : 0),
                    t.labels.size(),
                    Wide(label).c_str());
    return false;
}
void EndMenu() {
    auto& t = *current;
    t.pending.clear();
    if (t.choices) {
        POINT pos{};
        GetCursorPos(&pos);
        auto id =
            TrackPopupMenu(t.choices, TPM_RETURNCMD | TPM_NONOTIFY, pos.x, pos.y, 0, t.h, nullptr);
        if (id && size_t(id) <= t.labels.size())
            t.pending = t.labels[id - 1];
        DestroyMenu(t.choices);
        t.choices = nullptr;
    }
    if (t.pending.empty())
        t.menu.clear();
    t.selecting = false;
}
} // namespace editor::native
#endif
