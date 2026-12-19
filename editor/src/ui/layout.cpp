// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "layout.h"

#define CLAY_IMPLEMENTATION
#include <clay.h>
#include <algorithm>
#include <cstdlib>
#include <cstdio>
#include <memory>

namespace editor::ui::detail {
namespace {
void Fail(Clay_ErrorData error) {
    std::fprintf(stderr, "Editor layout: %.*s\n", error.errorText.length, error.errorText.chars);
    std::abort();
}

// One persistent arena for the editor thread. Element indices restart at
// each layout, bounding Clay's ID cache even for long-lived sessions.
struct Layout {
    std::unique_ptr<char[]> memory;
    Clay_Context* context;
    Clay_Context* previous{};
    unsigned next{};

    Layout() {
        const auto capacity = Clay_MinMemorySize();
        memory.reset(new char[capacity]);
        context = Clay_Initialize(Clay_CreateArenaWithCapacityAndMemory(capacity, memory.get()),
                                  {1, 1}, {Fail, nullptr});
        if (!context)
            std::abort();
    }
};
Layout& State() {
    static Layout layout;
    return layout;
}
Clay_ElementId Id(unsigned index) {
    return Clay_GetElementIdWithIndex(CLAY_STRING("editor"), index);
}
Clay_SizingAxis Axis(float length) {
    if (length == Fit)
        return CLAY_SIZING_FIT();
    return length < 0 ? CLAY_SIZING_GROW() : CLAY_SIZING_FIXED(length);
}
} // namespace

void Begin(Rect bounds) {
    auto* previous = Clay_GetCurrentContext();
    auto& layout = State();
    layout.previous = previous;
    layout.next = 1;
    Clay_SetCurrentContext(layout.context);
    Clay_SetLayoutDimensions({std::max(1.f, bounds.w), std::max(1.f, bounds.h)});
    Clay_BeginLayout();
}
unsigned Open(Size size, bool vertical, uint16_t gap) {
    Clay_ElementDeclaration element{};
    const unsigned index = State().next++;
    element.id = Id(index);
    element.layout.sizing = {Axis(size.w), Axis(size.h)};
    element.layout.layoutDirection = vertical ? CLAY_TOP_TO_BOTTOM : CLAY_LEFT_TO_RIGHT;
    element.layout.childGap = gap;
    Clay__OpenElement();
    Clay__ConfigureOpenElement(element);
    return index;
}
void Close() { Clay__CloseElement(); }
void End() { Clay_EndLayout(); }
Rect Resolve(unsigned index, Rect bounds) {
    const auto data = Clay_GetElementData(Id(index));
    if (!data.found)
        std::abort();
    const auto& b = data.boundingBox;
    return {bounds.x + b.x, bounds.y + b.y, b.width, b.height};
}
void Restore() { Clay_SetCurrentContext(State().previous); }
} // namespace editor::ui::detail
