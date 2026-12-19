// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Shared immediate-mode map for the viewer and editor. Hosts supply their
// own terrain sampler, scene overlays and actions for Navigate / Sculpt.
#include <Engine/App/world_map_drawing.h>
#include <cstdio>
#include <imgui.h>
#include <type_traits>

namespace tour::worldmap {

inline ImVec2 pixel(glm::vec2 p) {
    return {p.x, p.y};
}
inline glm::vec2 xy(ImVec2 p) {
    return {p.x, p.y};
}

inline void next(const char* label) {
    const auto& style = ImGui::GetStyle();
    const float width = ImGui::CalcTextSize(label).x + 2 * style.FramePadding.x;
    if (ImGui::GetItemRectMax().x + style.ItemSpacing.x + width <=
        ImGui::GetCursorScreenPos().x + ImGui::GetContentRegionAvail().x)
        ImGui::SameLine();
}

inline void hint(const char* text) {
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort))
        ImGui::SetTooltip("%s", text);
}

inline bool toggle(const char* label, bool active) {
    if (active)
        ImGui::PushStyleColor(ImGuiCol_Button, IM_COL32(0, 115, 107, 255));
    const bool clicked = ImGui::Button(label);
    if (active)
        ImGui::PopStyleColor();
    return clicked;
}

template <class Layers, class Places>
void toolbar(State& state,
             Bounds bounds,
             glm::vec2 eye,
             bool hasTerrain,
             bool editor,
             Layers layers,
             Places places,
             const char* paintLabel = "Sculpt") {
    if (ImGui::Button("Fit"))
        state.frame = bounds;
    hint("Frame the entire map");
    next("Local");
    if (ImGui::Button("Local")) {
        const glm::vec2 span = bounds.hi - bounds.lo;
        const glm::vec2 r(std::min(1000.f, 0.25f * std::max(span.x, span.y)));
        state.frame = Bounds{eye - r, eye + r};
    }
    hint("Zoom in around the active camera");
    next("Follow");
    if (toggle("Follow", state.view.follow))
        state.view.follow = !state.view.follow;
    hint("Track the active camera. Drag to stop following.");
    next("Layers");
    if (ImGui::Button("Layers"))
        ImGui::OpenPopup("##layers");
    if (ImGui::BeginPopup("##layers")) {
        ImGui::SeparatorText("Map");
        ImGui::Checkbox("Grid", &state.grid);
        ImGui::Checkbox("Camera", &state.camera);
        ImGui::Checkbox("Environment zones", &state.zones);
        ImGui::Checkbox("Zone names", &state.labels);
        if (hasTerrain) {
            ImGui::Checkbox("Shaded relief", &state.terrain);
            ImGui::Checkbox("Contours", &state.contours);
        }
        layers();
        ImGui::EndPopup();
    }
    next("Go to");
    if (ImGui::Button("Go to")) {
        state.destination = state.view.center;
        ImGui::OpenPopup("##locations");
    }
    hint("Center the map on coordinates, a pin or an authored location");
    if (ImGui::BeginPopup("##locations")) {
        ImGui::SeparatorText("Center map");
        ImGui::SetNextItemWidth(210.f);
        ImGui::InputFloat2("X / Z", &state.destination.x, "%.2f");
        const auto p = state.destination;
        ImGui::BeginDisabled(!glm::all(glm::lessThanEqual(glm::abs(p), glm::vec2(1.e7f))));
        if (ImGui::Button("Center")) {
            state.view.focus(p);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Camera")) {
            state.view.focus(eye);
            ImGui::CloseCurrentPopup();
        }
        if (state.pin) {
            ImGui::SeparatorText("Pin");
            ImGui::Text("X %.2f   Z %.2f", state.pin->x, state.pin->y);
            if (ImGui::Button("Show pin")) {
                state.view.focus(*state.pin);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Copy XZ")) {
                char text[64];
                std::snprintf(text, sizeof(text), "%.3f, %.3f", state.pin->x, state.pin->y);
                ImGui::SetClipboardText(text);
            }
        }
        places();
        ImGui::EndPopup();
    }

    if ((!editor || !hasTerrain) && state.tool == Tool::Sculpt)
        state.tool = Tool::Navigate;
    if (toggle("Navigate", state.tool == Tool::Navigate))
        state.tool = Tool::Navigate;
    hint(editor ? "Click to aim the viewport or select a marker. Drag to pan."
                : "Click to move the camera. Drag to pan. Wheel to zoom.");
    next("Pin");
    if (toggle("Pin", state.tool == Tool::Pin))
        state.tool = Tool::Pin;
    hint("Click to place a pin. Go to shows its coordinates.");
    next("Ruler");
    if (toggle("Ruler", state.tool == Tool::Ruler))
        state.tool = Tool::Ruler;
    hint("Click twice to measure horizontal distance and elevation change");
    if (editor && hasTerrain) {
        next(paintLabel);
        if (toggle(paintLabel, state.tool == Tool::Sculpt))
            state.tool = Tool::Sculpt;
        hint("Left-drag to paint terrain. Middle or right-drag to pan.");
    }
    next("Clear");
    ImGui::BeginDisabled(!state.pin && !state.start);
    if (ImGui::Button("Clear")) {
        state.pin.reset();
        state.start.reset();
        state.end.reset();
    }
    ImGui::EndDisabled();
    hint("Clear the pin and ruler");
}

struct ImmediateMap {
    template <class... Args> void hint(const char* fmt, Args... args) const {
        ImGui::SetTooltip(fmt, args...);
    }
    static ImVec2 pixel(glm::vec2 at) {
        return worldmap::pixel(at);
    }
    float fontHeight() const {
        return ImGui::GetFontSize();
    }
    void text(ImVec2 point, ImU32 col, const char* s) const {
        dl->AddText(point, col, s);
    }
    void endDrawing() const {
        dl->PopClipRect();
    }
    State& state;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    glm::vec2 pos = xy(ImGui::GetCursorScreenPos());
    glm::vec2 size = xy(ImGui::GetContentRegionAvail());
    glm::vec2 mid = pos + size * .5f;
    glm::vec2 mouse = xy(ImGui::GetIO().MousePos);
    glm::vec2 cursor{};
    bool hovered = false, click = false, painting = false;

    bool begin(Bounds bounds, glm::vec2 eye) {
        if (size.x < 32 || size.y < 32)
            return false;
        ImGui::InvisibleButton("##worldmap_canvas",
                               pixel(size),
                               ImGuiButtonFlags_MouseButtonLeft |
                                   ImGuiButtonFlags_MouseButtonMiddle |
                                   ImGuiButtonFlags_MouseButtonRight);
        hovered = ImGui::IsItemHovered();
        const auto& io = ImGui::GetIO();
        View& v = state.view;
        if (state.frame || v.scale <= 0.f) {
            v.fit(state.frame.value_or(bounds), size);
            state.frame.reset();
        }
        if (v.follow)
            v.center = eye;
        if (hovered && io.MouseWheel != 0.f)
            v.zoom(io.MouseWheel, mouse - mid);
        const bool panButton = ImGui::IsMouseDragging(ImGuiMouseButton_Middle) ||
                               ImGui::IsMouseDragging(ImGuiMouseButton_Right);
        const bool sculpt = state.tool == Tool::Sculpt;
        if (ImGui::IsItemActive() && (panButton || (!sculpt && ImGui::IsMouseDragging(0))))
            v.pan(xy(io.MouseDelta));
        cursor = state.view.world(mouse - mid);
        painting = sculpt && hovered && ImGui::IsItemActive() && ImGui::IsMouseDown(0) &&
                   !ImGui::IsMouseDown(1) && !ImGui::IsMouseDown(2);
        if (releasedClick(ImGui::IsItemDeactivated(),
                          ImGui::IsMouseReleased(0),
                          hovered,
                          io.MouseDragMaxDistanceSqr[0],
                          io.MouseDragThreshold)) {
            click = state.tool == Tool::Navigate;
            state.mark(cursor);
        }
        dl->PushClipRect(pixel(pos), pixel(pos + size), true);
        dl->AddRectFilled(pixel(pos), pixel(pos + size), IM_COL32(20, 29, 36, 255));
        return true;
    }

    void tag(glm::vec2 at, const char* text, ImU32 color = paper) const {
        const glm::vec2 pad(5, 3);
        const glm::vec2 box = xy(ImGui::CalcTextSize(text)) + pad * 2.f;
        dl->AddRectFilled(pixel(at), pixel(at + box), ink, 3);
        dl->AddText(pixel(at + pad), color, text);
    }

    struct Mesh {
        ImDrawList* dl;
        int nx, nz;
        ImVec2 uv;
        unsigned base;
        void vertex(ImVec2 p, ImU32 color, int x, int z) {
            const int stride = nx + 1;
            const int i = z * stride + x;
            dl->PrimWriteVtx(p, uv, color);
            if (x < nx && z < nz) {
                const unsigned int a = base + i;
                dl->PrimWriteIdx(ImDrawIdx(a));
                dl->PrimWriteIdx(ImDrawIdx(a + 1));
                dl->PrimWriteIdx(ImDrawIdx(a + stride + 1));
                dl->PrimWriteIdx(ImDrawIdx(a));
                dl->PrimWriteIdx(ImDrawIdx(a + stride + 1));
                dl->PrimWriteIdx(ImDrawIdx(a + stride));
            }
        }

        void finish() {}
    };
    Mesh reliefMesh(int nx, int nz) const {
        dl->PrimReserve(nx * nz * 6, (nx + 1) * (nz + 1));
        return {dl, nx, nz, ImGui::GetFontTexUvWhitePixel(), dl->_VtxCurrentIdx};
    }
};
using Canvas = MapDrawing<ImmediateMap>;
} // namespace tour::worldmap
