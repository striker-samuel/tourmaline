// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <cstdint>
#include <tuple>
#include <utility>

namespace editor::ui {
struct Rect {
    float x{}, y{}, w{}, h{};
};
inline constexpr float Fill = -1;
inline constexpr float Fit = -2;
struct Size {
    float w = Fill, h = Fill;
};

namespace detail {
// Only the layout TU sees Clay. Resolve every leaf before invoking any
// widget, so a widget can start its own layout without invalidating siblings.
void Begin(Rect bounds);
unsigned Open(Size size, bool vertical, uint16_t gap);
void Close();
void End();
Rect Resolve(unsigned index, Rect bounds);
void Restore();

template<class Draw>
struct Leaf {
    Size size;
    Draw draw;
    unsigned index{};
    Rect rect{};
    void Declare() {
        index = Open(size, false, 0);
        Close();
    }
    void Measure(Rect bounds) { rect = Resolve(index, bounds); }
    void Paint() { draw(rect); }
};

template<class... Children>
struct Group {
    Size size;
    bool vertical;
    uint16_t gap;
    std::tuple<Children...> children;

    void Declare() {
        Open(size, vertical, gap);
        std::apply([&](auto&... child) { (child.Declare(), ...); }, children);
        Close();
    }
    void Measure(Rect bounds) {
        std::apply([&](auto&... child) { (child.Measure(bounds), ...); }, children);
    }
    void Paint() {
        std::apply([](auto&... child) { (child.Paint(), ...); }, children);
    }
};
} // namespace detail

template<class Draw>
auto Widget(Size size, Draw draw) {
    return detail::Leaf<Draw>{size, std::move(draw)};
}
inline auto Slot(Size size, Rect& target) {
    return Widget(size, [&target](Rect r) { target = r; });
}
template<class... T>
auto Row(Size size, uint16_t gap, T... children) {
    return detail::Group<T...>{size, false, gap, {std::move(children)...}};
}
template<class... T>
auto Column(Size size, uint16_t gap, T... children) {
    return detail::Group<T...>{size, true, gap, {std::move(children)...}};
}

// Synchronous, editor UI thread only. No callbacks or state survive the call.
template<class Tree>
void Render(Rect bounds, Tree tree) {
    detail::Begin(bounds);
    tree.Declare();
    detail::End();
    tree.Measure(bounds);
    detail::Restore();
    tree.Paint();
}
} // namespace editor::ui
