// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_controls.h"
#ifdef EDITOR_NATIVE_TOOLS
#include <Engine/App/world_map_drawing.h>

namespace editor::mapui {
using namespace tour::worldmap;
inline native::Point pixel(glm::vec2 p) {
    return {p.x, p.y};
}
inline void next(const char*) {}
inline void hint(const char* label) {
    controls::Hint("%s", label);
}
inline bool toggle(const char* label, bool active) {
    return controls::Check(label, &active);
}

template <class Layers, class Places>
void toolbar(State& state,
             Bounds bounds,
             glm::vec2 eye,
             bool terrain,
             bool editor,
             Layers layers,
             Places places,
             const char* paintLabel = "Sculpt") {
    auto draw = native::Surface();
    if (draw.Button("Fit", "Frame the whole map", false, true))
        state.frame = bounds;
    if (draw.Button("Local", "Frame the active camera", false, true)) {
        auto extent = bounds.hi - bounds.lo;
        glm::vec2 span(std::min(1000.f, .25f * std::max(extent.x, extent.y)));
        state.frame = Bounds{eye - span, eye + span};
    }
    if (draw.Button("Follow", "Track the active camera", state.view.follow, true))
        state.view.follow = !state.view.follow;
    if (!terrain && state.tool == Tool::Sculpt)
        state.tool = Tool::Navigate;
    for (auto tool : {Tool::Navigate, Tool::Pin, Tool::Ruler, Tool::Sculpt}) {
        if (tool == Tool::Sculpt && (!terrain || !editor))
            continue;
        const char* labels[] = {"Navigate", "Pin", "Ruler", paintLabel};
        const char* shortcuts[] = {"Click to aim or select. Drag to pan.",
                                   "Click to pin a point.",
                                   "Click two points to measure distance and elevation.",
                                   "Left drag to paint, right drag to pan."};
        if (draw.Button(labels[int(tool)], shortcuts[int(tool)], state.tool == tool, true))
            state.tool = tool;
    }
    if (draw.Button("Clear", "Remove pin and ruler", false, bool(state.pin || state.start))) {
        state.start.reset();
        state.end.reset();
        state.pin.reset();
    }
    if (controls::Fold("Layers")) {
        controls::Check("Grid", &state.grid);
        controls::Check("Camera", &state.camera);
        controls::Check("Environment zones", &state.zones);
        controls::Check("Zone names", &state.labels);
        if (terrain) {
            controls::Check("Shaded relief", &state.terrain);
            controls::Check("Contours", &state.contours);
        }
        layers();
    }
    if (controls::Fold("Go to")) {
        controls::Vector("X / Z", &state.destination.x, 2, .1f, -1.e7f, 1.e7f);
        if (controls::Button("Center"))
            state.view.focus(state.destination);
        if (controls::Button("Center on camera"))
            state.view.focus(eye);
        if (state.pin) {
            controls::Note("Pin  %.2f   %.2f", state.pin->x, state.pin->y);
            if (controls::Button("Show pin"))
                state.view.focus(*state.pin);
            if (controls::Button("Copy XZ")) {
                char buf[80];
                std::snprintf(buf, sizeof(buf), "%.4f %.4f", state.pin->x, state.pin->y);
                controls::Copy(buf);
            }
        }
        places();
    }
}
struct NativeMap {
    State& state;
    native::Drawing surface = native::Surface();
    native::Drawing* dl = &surface;
    native::Pointer input{};
    glm::vec2 pos{}, size{}, mid{}, mouse{}, cursor{};
    bool hovered = false, click = false, painting = false;
    static native::Point pixel(glm::vec2 at) {
        return mapui::pixel(at);
    }
    float fontHeight() const {
        return 13.f;
    }
    void text(native::Point p, uint32_t color, const char* label) const {
        dl->AddText(fontHeight(), p, color, label);
    }
    template <class... Args> void hint(const char* fmt, Args... args) const {
        dl->Hint(fmt, args...);
    }
    void tag(glm::vec2 at, const char* label, uint32_t color = paper) const {
        auto box = glm::vec2(dl->Width(label) + 10, fontHeight() + 8);
        dl->AddRectFilled(pixel(at), pixel(at + box), ink, 3);
        text(pixel(at + glm::vec2(5, 3)), color, label);
    }
    bool begin(Bounds bounds, glm::vec2 eye) {
        input = dl->Start();
        auto pixels = dl->Size();
        size = {pixels.x, pixels.y};
        if (size.x < 32 || size.y < 32) {
            dl->Finish();
            return false;
        }
        mid = size * .5f;
        mouse = {input.mouse.x, input.mouse.y};
        hovered = input.hover;
        auto& v = state.view;
        if (state.frame || v.scale <= 0) {
            v.fit(state.frame.value_or(bounds), size);
            state.frame.reset();
        }
        if (v.follow)
            v.center = eye;
        if (hovered && input.wheel != 0)
            v.zoom(input.wheel, mouse - mid);
        bool sculpt = state.tool == Tool::Sculpt;
        if (input.middle || input.rightDown ||
            (!sculpt && input.down && input.dragMaxSquared >= 16))
            v.pan({input.delta.x, input.delta.y});
        cursor = v.world(mouse - mid);
        painting = sculpt && hovered && input.down && !input.middle && !input.rightDown;
        if (releasedClick(input.released, input.released, hovered, input.dragMaxSquared, 4)) {
            click = state.tool == Tool::Navigate;
            state.mark(cursor);
        }
        dl->PushClipRect({}, pixel(size), true);
        dl->Hint("Wheel to zoom    |    Middle or right drag to pan");
        return true;
    }
    void endDrawing() const {
        dl->PopClipRect();
        dl->Finish();
    }
    struct Relief {
        native::Drawing* dl;
        int w, h;
        native::Point lo{}, hi{};
        std::vector<uint32_t> rgba;
        void vertex(native::Point p, uint32_t color, int x, int z) {
            if (x == 0 && z == 0)
                lo = p;
            hi = p;
            rgba.push_back(color);
        }
        void finish() {
            dl->Raster(lo, hi, rgba.data(), w, h);
        }
    };
    Relief reliefMesh(int nx, int nz) const {
        Relief r{dl, nx + 1, nz + 1};
        r.rgba.reserve(size_t(r.w) * r.h);
        return r;
    }
};
using Canvas = tour::worldmap::MapDrawing<NativeMap>;
} // namespace editor::mapui
#else
#include <Engine/ImGui/world_map_canvas.h>
namespace editor {
namespace mapui = tour::worldmap;
}
#endif
