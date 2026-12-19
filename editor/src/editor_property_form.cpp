// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#ifdef _WIN32
#include "editor_property_form.h"
#include <algorithm>
#include <charconv>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <CommCtrl.h>

namespace editor {
namespace {
thread_local PropertyForm* active = nullptr;
std::wstring Wide(std::string_view text) {
    int n = MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), nullptr, 0);
    std::wstring out(n, 0);
    if (n)
        MultiByteToWideChar(CP_UTF8, 0, text.data(), int(text.size()), out.data(), n);
    return out;
}
std::string TextOf(HWND h) {
    std::wstring buf(GetWindowTextLengthW(h) + 1, 0);
    int n = GetWindowTextW(h, buf.data(), int(buf.size()));
    std::string out(WideCharToMultiByte(CP_UTF8, 0, buf.data(), n, nullptr, 0, nullptr, nullptr),
                    0);
    if (!out.empty())
        WideCharToMultiByte(
            CP_UTF8, 0, buf.data(), n, out.data(), int(out.size()), nullptr, nullptr);
    return out;
}
void Set(HWND child, const std::string& value) {
    auto wide = Wide(value);
    SetWindowTextW(child, wide.c_str());
}
std::string Format(const char* fmt, va_list args) {
    char line[2048]{};
    std::vsnprintf(line, sizeof(line), fmt, args);
    return line;
}
template <class T> bool Parse(const std::string& text, T& v) {
    if (text.empty())
        return false;
    auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, v);
    return result.ec == std::errc{} && result.ptr == end && std::isfinite(v);
}
template <class T> std::string Decimal(T v) {
    char buf[64]{};
    if (v == 0)
        return "0";
    auto r = std::to_chars(buf, buf + sizeof(buf), v);
    return std::string(buf, r.ptr);
}
} // namespace
struct PropertyForm::Impl {
    struct Row {
        Impl* form = nullptr;
        Kind type = Kind::Caption;
        HWND label = nullptr, control = nullptr;
        std::string key, shown, value;
        std::wstring hint;
        std::vector<std::string> options;
        int selection = -1;
        float speed = 0;
        bool seen = false, dirty = false;
        RECT rect{};
        ~Row() {
            if (control && type != Kind::Caption)
                RemoveWindowSubclass(control, Input, 1);
            if (IsWindow(control))
                DestroyWindow(control);
            if (IsWindow(label))
                DestroyWindow(label);
        }
    };
    HWND parent = nullptr, tip = nullptr;
    const void* document = nullptr;
    uint64_t page = 0;
    int y = 0, offset = 0, width = 0, height = 0, step = 0, depth = 0, indent = 0;
    bool changed = false, sync = false;
    Row* last = nullptr;
    std::vector<bool> disable;
    std::vector<std::string> scopes;
    std::unordered_set<std::string> expanded;
    std::unordered_map<std::string, std::unique_ptr<Row>> rows;
    std::unordered_map<std::string, std::string> commits, queuedActions;
    std::unordered_map<std::string, unsigned> occurrence;
    int Scale(int v) const {
        return MulDiv(v, int(GetDpiForWindow(parent)), 96);
    }
    void Commit(Row& r) {
        if (!sync && r.dirty) {
            commits[r.key] = TextOf(r.control);
            r.dirty = false;
        }
    }
    void Scroll(int pos) {
        SCROLLINFO info{sizeof(info), SIF_RANGE | SIF_PAGE | SIF_POS};
        GetScrollInfo(parent, SB_VERT, &info);
        offset = std::clamp(pos, 0, std::max(0, info.nMax - int(info.nPage) + 1));
        SetScrollPos(parent, SB_VERT, offset, TRUE);
    }
    static LRESULT CALLBACK Input(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR data) {
        auto& row = *reinterpret_cast<Row*>(data);
        auto& form = *row.form;
        if (m == WM_GETDLGCODE)
            return DLGC_WANTALLKEYS;
        if (m == WM_MOUSEWHEEL && row.type != Kind::Choice)
            return SendMessageW(form.parent, m, w, l);
        if (m == WM_KEYDOWN) {
            if (w == VK_TAB) {
                auto next = GetNextDlgTabItem(form.parent, h, GetKeyState(VK_SHIFT) < 0);
                if (next)
                    SetFocus(next);
                return 0;
            }
            if (row.type == Kind::Multiline && w == VK_RETURN && GetKeyState(VK_CONTROL) >= 0)
                return DefSubclassProc(h, m, w, l);
            if (row.type == Kind::Text || row.type == Kind::Multiline || row.type == Kind::Number ||
                row.type == Kind::Mask) {
                if (w == VK_RETURN || w == VK_ESCAPE) {
                    if (w == VK_ESCAPE) {
                        Set(h, row.value);
                        row.dirty = false;
                    } else
                        form.Commit(row);
                    SetFocus(form.parent);
                    return 0;
                }
                if (row.type == Kind::Number && (w == VK_UP || w == VK_DOWN)) {
                    float n;
                    if (Parse(TextOf(h), n)) {
                        n += (w == VK_UP ? 1.f : -1.f) * row.speed *
                             (GetKeyState(VK_SHIFT) < 0 ? 10.f : 1.f);
                        Set(h, Decimal(n));
                        form.Commit(row);
                        SendMessageW(h, EM_SETSEL, 0, -1);
                    }
                    return 0;
                }
            }
        }
        if (m == WM_CHAR &&
            (w == VK_TAB || (w == VK_RETURN && row.type != Kind::Multiline) || w == VK_ESCAPE))
            return 0;
        if (m == WM_NCDESTROY) {
            RemoveWindowSubclass(h, Input, id);
            row.control = nullptr;
        }
        return DefSubclassProc(h, m, w, l);
    }
    static LRESULT CALLBACK
    Parent(HWND h, UINT m, WPARAM w, LPARAM l, UINT_PTR id, DWORD_PTR data) {
        auto& f = *reinterpret_cast<Impl*>(data);
        if (m == WM_COMMAND && l && !f.sync) {
            DWORD_PTR p = 0;
            if (GetWindowSubclass(HWND(l), Input, 1, &p)) {
                auto& r = *reinterpret_cast<Row*>(p);
                int code = HIWORD(w);
                if (code == BN_CLICKED && (r.type == Kind::Action || r.type == Kind::Boolean))
                    // A click that moved focus out of an edit must see the
                    // committed value even when Save precedes that field on the page.
                    (f.commits.empty() ? f.commits : f.queuedActions)[r.key] = "click";
                else if (r.type == Kind::Choice && code == CBN_SELCHANGE)
                    f.commits[r.key] = std::to_string(SendMessageW(r.control, CB_GETCURSEL, 0, 0));
                else if (code == EN_CHANGE)
                    r.dirty = true;
                else if (code == EN_KILLFOCUS)
                    f.Commit(r);
                return 0;
            }
        }
        if (m == WM_MOUSEWHEEL) {
            f.Scroll(f.offset - GET_WHEEL_DELTA_WPARAM(w) * f.step * 3 / WHEEL_DELTA);
            return 0;
        }
        if (m == WM_VSCROLL && !l) {
            SCROLLINFO info{sizeof(info), SIF_TRACKPOS};
            GetScrollInfo(h, SB_VERT, &info);
            switch (LOWORD(w)) {
            case SB_LINEDOWN:
                f.Scroll(f.offset + f.step);
                break;
            case SB_LINEUP:
                f.Scroll(f.offset - f.step);
                break;
            case SB_PAGEDOWN:
                f.Scroll(f.offset + f.height);
                break;
            case SB_PAGEUP:
                f.Scroll(f.offset - f.height);
                break;
            case SB_THUMBTRACK:
            case SB_THUMBPOSITION:
                f.Scroll(info.nTrackPos);
                break;
            case SB_TOP:
                f.Scroll(0);
                break;
            case SB_BOTTOM:
                f.Scroll(INT_MAX);
                break;
            }
            return 0;
        }
        if (m == WM_NCDESTROY) {
            RemoveWindowSubclass(h, Parent, id);
            f.parent = nullptr;
        }
        return DefSubclassProc(h, m, w, l);
    }
    ~Impl() {
        sync = true;
        if (parent)
            RemoveWindowSubclass(parent, Parent, 1);
        rows.clear();
        if (tip)
            DestroyWindow(tip);
    }
    std::string Key(const char* name) const {
        return scopes.back() + "/" + name;
    }
    void Help(Row& r, const char* text) {
        auto value = Wide(text ? text : "");
        if (value == r.hint)
            return;
        r.hint = std::move(value);
        for (HWND child : {r.control, r.label})
            if (child) {
                TOOLINFOW info{sizeof(info)};
                info.hwnd = parent;
                info.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
                info.uId = UINT_PTR(child);
                info.lpszText = r.hint.data();
                SendMessageW(tip, TTM_DELTOOLW, 0, LPARAM(&info));
                if (!r.hint.empty())
                    SendMessageW(tip, TTM_ADDTOOLW, 0, LPARAM(&info));
            }
    }
    Row& Add(Kind type, const char* label, const char* hint) {
        changed = false;
        auto raw = Key(type == Kind::Caption ? "" : label) + "/" + std::to_string(int(type));
        // Repeated rows inside a component have distinct owners.
        auto key = raw + "#" + std::to_string(occurrence[raw]++);
        auto& slot = rows[key];
        bool create = !slot;
        const bool pair = type != Kind::Multiline && label[0] != '#' && type != Kind::Action &&
                          type != Kind::Caption && type != Kind::Boolean;
        std::string name(label);
        if (auto pos = name.find("##"); pos != std::string::npos)
            name.resize(pos);
        if (create) {
            slot = std::make_unique<Row>();
            auto& row = *slot;
            row.key = key;
            row.type = type;
            row.form = this;
            auto add = [&](const wchar_t* klass, DWORD style) {
                HWND c = CreateWindowExW(0,
                                         klass,
                                         L"",
                                         WS_CHILD | WS_CLIPSIBLINGS | style,
                                         0,
                                         0,
                                         1,
                                         1,
                                         parent,
                                         nullptr,
                                         GetModuleHandleW(nullptr),
                                         nullptr);
                SendMessageW(c, WM_SETFONT, WPARAM(GetStockObject(DEFAULT_GUI_FONT)), 0);
                return c;
            };
            if (pair) {
                row.label = add(L"STATIC", SS_LEFT | SS_NOPREFIX | SS_CENTERIMAGE | SS_ENDELLIPSIS);
                Set(row.label, name);
            }
            if (type == Kind::Caption)
                row.control = add(L"STATIC", SS_LEFT | SS_NOPREFIX);
            else if (type == Kind::Action || type == Kind::Boolean)
                row.control = add(
                    L"BUTTON", WS_TABSTOP | (type == Kind::Boolean ? BS_CHECKBOX : BS_PUSHBUTTON));
            else if (type == Kind::Choice)
                row.control = add(L"COMBOBOX", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL);
            else if (type == Kind::Multiline)
                row.control = add(L"EDIT",
                                  WS_TABSTOP | WS_BORDER | WS_VSCROLL | ES_MULTILINE |
                                      ES_WANTRETURN | ES_AUTOVSCROLL);
            else
                row.control = add(L"EDIT", WS_TABSTOP | WS_BORDER | ES_AUTOHSCROLL);
            if (type == Kind::Action || type == Kind::Boolean)
                Set(row.control, name);
            if (type != Kind::Caption)
                SetWindowSubclass(row.control, Input, 1, DWORD_PTR(&row));
            if (hint)
                Help(row, hint);
        }
        auto& row = *slot;
        row.seen = true;
        last = &row;
        bool enable = depth == 0;
        if (bool(IsWindowEnabled(row.control)) != enable)
            EnableWindow(row.control, enable);
        int x = Scale(8 + indent * 10), w = std::max(1, width - x - Scale(8)), h = step - Scale(4);
        if (type == Kind::Multiline)
            h = step * 7;
        const bool stack = pair && w < Scale(240);
        if (type == Kind::Multiline)
            SendMessageW(
                row.control, EM_SETMARGINS, EC_LEFTMARGIN | EC_RIGHTMARGIN, MAKELPARAM(4, 4));
        if (type == Kind::Caption && !create && row.shown == name && row.rect.right == w) {
            h = row.rect.bottom;
        } else if (type == Kind::Caption) {
            if (row.shown != name) {
                row.shown = name;
                Set(row.control, name);
            }
            auto dc = GetDC(parent);
            auto old = SelectObject(dc, GetStockObject(DEFAULT_GUI_FONT));
            RECT r{0, 0, w, 0};
            DrawTextW(dc, Wide(name).c_str(), -1, &r, DT_CALCRECT | DT_WORDBREAK | DT_NOPREFIX);
            SelectObject(dc, old);
            ReleaseDC(parent, dc);
            h = std::max(Scale(16), int(r.bottom));
        }
        int total = h + (stack ? h : 0);
        int top = y - offset;
        y += total + Scale(4);
        if (top + total < 0 || top >= height) {
            if (GetWindowLongPtrW(row.control, GWL_STYLE) & WS_VISIBLE) {
                ShowWindow(row.control, SW_HIDE);
                if (row.label)
                    ShowWindow(row.label, SW_HIDE);
            }
        } else {
            RECT rect{x, top, w, h};
            if (create || !EqualRect(&rect, &row.rect) ||
                !(GetWindowLongPtrW(row.control, GWL_STYLE) & WS_VISIBLE)) {
                row.rect = rect;
                if (row.label) {
                    int labelW = stack ? w : w / 2;
                    SetWindowPos(row.label,
                                 nullptr,
                                 x,
                                 top,
                                 labelW,
                                 h,
                                 SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
                    if (stack)
                        top += h;
                    else {
                        x += labelW;
                        w -= labelW;
                    }
                }
                SetWindowPos(row.control,
                             nullptr,
                             x,
                             top,
                             w,
                             type == Kind::Choice ? h * 10 : h,
                             SWP_NOZORDER | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            }
        }
        return row;
    }
    bool Value(Row& r, std::string& value) {
        auto pending = commits.find(r.key);
        if (pending == commits.end() || depth != 0)
            return false;
        value = pending->second;
        changed = true;
        commits.erase(pending);
        return true;
    }
    bool InputValue(Row& r, std::string display, std::string& value) {
        bool edit = Value(r, value);
        if ((r.value != display || edit) && !r.dirty) {
            r.value = display;
            Set(r.control, display);
        }
        return edit;
    }
};
bool PropertyForm::Attach(void* parent) {
    impl = std::make_shared<Impl>();
    impl->parent = HWND(parent);
    impl->tip = CreateWindowExW(WS_EX_TOPMOST,
                                TOOLTIPS_CLASSW,
                                nullptr,
                                WS_POPUP | TTS_ALWAYSTIP | TTS_NOPREFIX,
                                0,
                                0,
                                0,
                                0,
                                HWND(parent),
                                nullptr,
                                GetModuleHandleW(nullptr),
                                nullptr);
    SendMessageW(impl->tip, TTM_SETMAXTIPWIDTH, 0, 440);
    return impl->tip && SetWindowSubclass(HWND(parent), Impl::Parent, 1, DWORD_PTR(impl.get()));
}
void PropertyForm::Begin(const void* document, uint64_t key) {
    auto& f = *impl;
    active = this;
    f.sync = true;
    if (document != f.document || key != f.page) {
        for (auto& [key, row] : f.rows)
            f.Help(*row, nullptr);
        f.rows.clear();
        f.commits.clear();
        f.queuedActions.clear();
        f.expanded.clear();
        f.document = document;
        f.page = key;
        f.offset = 0;
    }
    RECT rect{};
    GetClientRect(f.parent, &rect);
    f.width = rect.right;
    f.height = rect.bottom;
    f.step = f.Scale(26);
    f.y = f.Scale(6);
    f.indent = f.depth = 0;
    f.last = nullptr;
    f.scopes = {""};
    f.disable.clear();
    f.occurrence.clear();
    for (auto& [key, row] : f.rows)
        row->seen = false;
}
void PropertyForm::End() {
    auto& f = *impl;
    for (auto it = f.rows.begin(); it != f.rows.end();) {
        if (!it->second->seen) {
            f.Help(*it->second, nullptr);
            it = f.rows.erase(it);
        } else
            ++it;
    }
    f.commits.clear();
    f.queuedActions.swap(f.commits);
    SCROLLINFO info{sizeof(info),
                    SIF_RANGE | SIF_PAGE | SIF_POS | SIF_DISABLENOSCROLL,
                    0,
                    f.y,
                    UINT(f.height),
                    f.offset};
    SetScrollInfo(f.parent, SB_VERT, &info, TRUE);
    f.offset = GetScrollPos(f.parent, SB_VERT);
    f.sync = false;
    active = nullptr;
}
PropertyForm* PropertyForm::Current() {
    return active;
}
void PropertyForm::Push(std::string name) {
    impl->scopes.push_back(impl->Key(name.c_str()));
}
void PropertyForm::Pop() {
    impl->scopes.pop_back();
}
void PropertyForm::Disabled(bool disabled) {
    impl->disable.push_back(disabled);
    impl->depth += int(disabled);
}
void PropertyForm::Enable() {
    impl->depth -= int(impl->disable.back());
    impl->disable.pop_back();
}
bool PropertyForm::Changed() const {
    return impl->changed;
}
void PropertyForm::Note(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    auto value = Format(fmt, args);
    va_end(args);
    impl->Add(Kind::Caption, value.c_str(), nullptr);
}
void PropertyForm::Hint(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    auto value = Format(fmt, args);
    va_end(args);
    if (impl->last)
        impl->Help(*impl->last, value.c_str());
}
bool PropertyForm::Action(const char* label, const char* hint) {
    auto& r = impl->Add(Kind::Action, label, hint);
    std::string value;
    return impl->Value(r, value);
}
bool PropertyForm::Disabled() const {
    return impl->depth != 0;
}
bool PropertyForm::Group(const char* name, bool initial) {
    auto key = impl->Key(name);
    bool open = impl->expanded.contains(key) != initial;
    if (Action(((open ? "-  " : "+  ") + std::string(name)).c_str())) {
        if (open != initial)
            impl->expanded.erase(key);
        else
            impl->expanded.insert(key);
        open = !open;
    }
    return open;
}
bool PropertyForm::Check(const char* label, bool* value, const char* hint) {
    auto& r = impl->Add(Kind::Boolean, label, hint);
    std::string action;
    bool changed = impl->Value(r, action);
    if (changed)
        *value = !*value;
    if (r.selection != int(*value)) {
        r.selection = int(*value);
        SendMessageW(r.control, BM_SETCHECK, *value ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    return changed;
}
bool PropertyForm::Combo(const char* label, int* value, const char* choices, const char* hint) {
    std::vector<std::string> options;
    for (auto p = choices; p && *p; p += std::strlen(p) + 1)
        options.emplace_back(p);
    return Choice(label, value, options, hint);
}
bool PropertyForm::Choice(const char* label,
                          int* value,
                          const std::vector<std::string>& choices,
                          const char* hint) {
    auto& r = impl->Add(Kind::Choice, label, hint);
    if (r.options != choices) {
        impl->commits.erase(r.key);
        r.options = choices;
        SendMessageW(r.control, CB_RESETCONTENT, 0, 0);
        for (auto& choice : choices)
            SendMessageW(r.control, CB_ADDSTRING, 0, LPARAM(Wide(choice).c_str()));
        r.selection = -1;
    }
    std::string action;
    int n;
    bool changed = impl->Value(r, action) && Parse(action, n) && n >= 0 &&
                   size_t(n) < choices.size() && n != *value;
    if (changed)
        *value = n;
    if (r.selection != *value) {
        r.selection = *value;
        SendMessageW(r.control, CB_SETCURSEL, *value, 0);
    }
    return changed;
}
bool PropertyForm::Edit(const char* label,
                        char* value,
                        size_t capacity,
                        const char* hint,
                        bool multiline) {
    auto& r = impl->Add(multiline ? Kind::Multiline : Kind::Text, label, hint);
    SendMessageW(r.control, EM_SETLIMITTEXT, capacity - 1, 0);
    std::string text;
    std::string display(value);
    if (multiline && display != r.value) {
        display.clear();
        for (const char* c = value; *c; ++c) {
            if (*c == '\n' && (c == value || c[-1] != '\r'))
                display += '\r';
            display += *c;
        }
    }
    if (!impl->InputValue(r, display, text))
        return false;
    if (multiline)
        std::erase(text, '\r');
    if (text.size() >= capacity || text == value)
        return impl->changed = false;
    std::memcpy(value, text.c_str(), text.size() + 1);
    return true;
}
bool PropertyForm::Mask(const char* label, uint32_t* value) {
    auto& r = impl->Add(Kind::Mask, label, "Light channels in hexadecimal");
    char buf[12];
    std::snprintf(buf, sizeof(buf), "%08X", *value);
    std::string text;
    if (!impl->InputValue(r, buf, text))
        return false;
    uint32_t mask;
    auto end = text.data() + text.size();
    auto result = std::from_chars(text.data(), end, mask, 16);
    if (result.ec != std::errc{} || result.ptr != end || *value == mask)
        return false;
    *value = mask;
    return true;
}
bool PropertyForm::Integer(const char* label, int* value, int lo, int hi, const char* hint) {
    auto& r = impl->Add(Kind::Number, label, hint);
    r.speed = 1;
    std::string text;
    int n;
    if (!impl->InputValue(r, std::to_string(*value), text) || !Parse(text, n))
        return impl->changed = false;
    if (lo < hi)
        n = std::clamp(n, lo, hi);
    bool changed = n != *value;
    *value = n;
    return impl->changed = changed;
}
bool PropertyForm::Real(const char* label, double* value) {
    auto& r = impl->Add(Kind::Text, label, nullptr);
    std::string text;
    double n;
    if (!impl->InputValue(r, Decimal(*value), text) || !Parse(text, n) || n == *value)
        return impl->changed = false;
    *value = n;
    return true;
}
bool PropertyForm::Number(const char* label,
                          float* value,
                          float speed,
                          float lo,
                          float hi,
                          const char* hint) {
    auto& r = impl->Add(Kind::Number, label, hint);
    r.speed = speed;
    std::string text;
    float n;
    if (!impl->InputValue(r, Decimal(*value), text) || !Parse(text, n))
        return impl->changed = false;
    if (lo < hi)
        n = std::clamp(n, lo, hi);
    bool changed = n != *value;
    *value = n;
    return impl->changed = changed;
}
bool PropertyForm::Vector(const char* label,
                          float* value,
                          int count,
                          float speed,
                          float lo,
                          float hi,
                          const char* hint) {
    bool edited = false;
    for (int i = 0; i < count; ++i) {
        std::string axis(label);
        axis.insert(std::min(axis.size(), axis.find("##")),
                    std::string(" ") + (count == 4 ? "RGBA" : "XYZ")[i]);
        edited |= Number(axis.c_str(), value + i, speed, lo, hi, hint);
    }
    return impl->changed = edited;
}
} // namespace editor
#endif
