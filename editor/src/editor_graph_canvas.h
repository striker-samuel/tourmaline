// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// The adapter supplies a typed projection and owns all semantic edits.
// Only layout, selection and view filters live on the shared canvas.
#include "editor_native_window.h"
#include <Engine/Graph/graph.h>
#include <Engine/Graph/graph_annotation.h>
#include <functional>
#ifndef EDITOR_NATIVE_TOOLS
#include <imgui.h>
#endif
#include <map>
#include <set>
#include <string>

namespace editor::graphui {
#ifdef EDITOR_NATIVE_TOOLS
using Point = native::Point;
#else
using Point = ImVec2;
#endif
inline float AvailableHeight() {
#ifdef EDITOR_NATIVE_TOOLS
    return native::Surface().Size().y;
#else
    return ImGui::GetContentRegionAvail().y;
#endif
}
struct CanvasPosition {
    float x = 0, y = 0;
};
enum class Plugs { Simple, Connected, All };
enum class View { All, Inputs, Both, Outputs, Isolate, Hide };
enum class Role { Source, Operator, Producer, Sink, State, Entry, Wildcard };
struct CanvasState {
    std::map<uint32_t, CanvasPosition> positions;
    std::vector<tour::GraphAnnotation> annotations;
    std::map<uint32_t, std::string> captions;
    std::map<uint32_t, Role> roles;
    bool fit = false;
    float panX = 32, panY = 32, zoom = 1;
    int selectedNode = -1, selectedLink = -1, pendingFrom = -1;
    std::string pendingPort;
    std::set<uint32_t> extra, hidden;
    Plugs defaultPlugs = Plugs::All;
    std::map<uint32_t, Plugs> plugs;

    // Gestures snapshot their membership on mouse-down. Crossing another
    // node or note during a drag must not pick it up.
    enum class Drag { None, Nodes, Box, Resize, Marquee };
    Drag drag = Drag::None;
    CanvasPosition start{}, last{}, context{};
    bool changed = false;
    std::set<uint32_t> moving;
    std::vector<size_t> movingBoxes;
    int editBox = -1;
    char editText[tour::GraphAnnotation::MaxText + 1]{};
    unsigned editColor = 0;

    bool Selected(uint32_t id) const {
        return selectedNode == int(id) || extra.contains(id);
    }
    void Select(int id = -1) {
        selectedNode = id;
        selectedLink = pendingFrom = -1;
        extra.clear();
        if (id >= 0)
            hidden.erase(uint32_t(id));
    }
    void ClearGestures() {
        Select();
        drag = Drag::None;
        moving.clear();
        movingBoxes.clear();
        editBox = -1;
    }
    void ResetIds() {
        ClearGestures();
        hidden.clear();
        plugs.clear();
        captions.clear();
        roles.clear();
    }
    void Filter(const tour::Document&, View);
    void SetPlugs(Plugs);
    Plugs Mode(uint32_t id) const {
        auto it = plugs.find(id);
        return it == plugs.end() ? defaultPlugs : it->second;
    }
};
struct CanvasEvent {
    bool moved = false, connect = false, contextNode = false, contextBackground = false;
    uint32_t from = UINT32_MAX, to = UINT32_MAX;
    std::string output, input;
};
uint32_t PlugColor(std::string_view type);
CanvasEvent DrawCanvas(const tour::Document& doc,
                       CanvasState& state,
                       const char* id,
                       Point size,
                       const std::function<void()>& beforeEdit = {});

} // namespace editor::graphui
