// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Purely presentational ImGui node canvas for tour::Document.
// Unlike a graph compiler, this widget knows nothing of placement,
// ecotopes, animation, transitions, or any domain-specific semantics.
#include <Engine/Graph/graph.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <imgui.h>
#include <map>
#include <string>

namespace editor::graphui {

struct CanvasPosition {
    float x = 0, y = 0;
};
struct CanvasState {
    std::map<uint32_t, CanvasPosition> positions;
    float panX = 32, panY = 32, zoom = 1.0f;
    int selectedNode = -1, selectedLink = -1;
    int pendingFrom = -1;
    uint32_t dragNode = UINT32_MAX;
    std::string pendingPort;
};
struct CanvasEvent {
    uint32_t moveNode = UINT32_MAX;
    CanvasPosition destination;
    bool beginMove = false;
    int hoveredLink = -1;
    bool connect = false;
    uint32_t from = UINT32_MAX, to = UINT32_MAX;
    std::string output, input;
};

// Render and hit-test the same polyline. A click near the middle of a
// long segment must work even when its endpoints are far apart.
struct Wire {
    static constexpr int stepsPerBend = 12;
    std::array<ImVec2, 2 * (stepsPerBend + 1)> points;
    int count = 0;

    void curve(ImVec2 a, ImVec2 c1, ImVec2 c2, ImVec2 b, int steps) {
        for (int step = 0; step <= steps; ++step) {
            const float t = float(step) / steps, u = 1 - t;
            points[count++] = {
                u * u * u * a.x + 3 * u * u * t * c1.x + 3 * u * t * t * c2.x + t * t * t * b.x,
                u * u * u * a.y + 3 * u * u * t * c1.y + 3 * u * t * t * c2.y + t * t * t * b.y};
        }
    }

    static bool forward(ImVec2 a, ImVec2 b, float scale) {
        return b.x > a.x + 12 * scale;
    }

    Wire(ImVec2 a, ImVec2 b, int lane, float scale) {
        if (forward(a, b, scale)) {
            const float dx = std::min(b.x - a.x, std::max(38.f * scale, (b.x - a.x) * .46f));
            // Each additional link between the same endpoints gets a distinct arc.
            const float dy = -36.f * lane * scale;
            curve(a, {a.x + dx, a.y + dy}, {b.x - dx, b.y + dy}, b, stepsPerBend * 2);
        } else {
            // Route return paths and self-links outside the node bodies.
            const float y = std::max(a.y, b.y) + (72.f + 27.f * lane) * scale;
            const float dx = 42.f * scale;
            curve(a, {a.x + dx, a.y}, {a.x + dx, y}, {a.x, y}, stepsPerBend);
            curve({b.x, y}, {b.x - dx, y}, {b.x - dx, b.y}, b, stepsPerBend);
        }
    }

    float distanceSquared(ImVec2 mouse) const {
        float closest = FLT_MAX;
        for (int i = 1; i < count; ++i) {
            const auto a = points[i - 1], b = points[i];
            const float dx = b.x - a.x, dy = b.y - a.y, x = mouse.x - a.x, y = mouse.y - a.y;
            const float t =
                std::clamp((x * dx + y * dy) / std::max(.0001f, dx * dx + dy * dy), 0.f, 1.f);
            const float ex = x - t * dx, ey = y - t * dy;
            closest = std::min(closest, ex * ex + ey * ey);
        }
        return closest;
    }

    void draw(ImDrawList& list, ImU32 color, bool selected, float scale) const {
        list.AddPolyline(points.data(), count, color, ImDrawFlags_None, selected ? 3.3f : 2.f);
        const auto a = points[(count - 1) / 2 - 1], b = points[count / 2 + 1];
        const ImVec2 center{(a.x + b.x) * .5f, (a.y + b.y) * .5f};
        const float k =
            std::clamp(7.f * scale, 4.f, 10.f) / std::max(.01f, std::hypot(b.x - a.x, b.y - a.y));
        const float dx = k * (b.x - a.x), dy = k * (b.y - a.y);
        list.AddTriangleFilled({center.x + dx, center.y + dy},
                               {center.x - dx - .72f * dy, center.y - dy + .72f * dx},
                               {center.x - dx + .72f * dy, center.y - dy - .72f * dx},
                               color);
    }
};

struct NodeStyle {
    const char* title{};
    ImU32 header = IM_COL32(58, 69, 91, 255);
};

inline CanvasEvent DrawCanvas(const tour::Document& doc,
                              CanvasState& state,
                              const char* id,
                              ImVec2 size,
                              uint32_t activeNode = UINT32_MAX,
                              NodeStyle (*style)(const tour::Node&) = nullptr) {
    CanvasEvent event;
    if (!ImGui::IsMouseDown(ImGuiMouseButton_Left))
        state.dragNode = UINT32_MAX;
    ImGui::BeginChild(
        id, size, true, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    ImDrawList* draw = ImGui::GetWindowDrawList();
    const ImVec2 origin = ImGui::GetCursorScreenPos();
    const ImVec2 area = ImGui::GetContentRegionAvail();
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool hovered = ImGui::IsWindowHovered();
    draw->PushClipRect(origin, ImVec2(origin.x + area.x, origin.y + area.y), true);
    if (hovered && ImGui::IsMouseDragging(ImGuiMouseButton_Middle)) {
        state.panX += ImGui::GetIO().MouseDelta.x;
        state.panY += ImGui::GetIO().MouseDelta.y;
    }
    if (hovered && ImGui::GetIO().MouseWheel != 0) {
        const float old = state.zoom;
        state.zoom =
            std::clamp(old * (ImGui::GetIO().MouseWheel > 0 ? 1.1f : 1.0f / 1.1f), 0.4f, 2.2f);
        const float ratio = state.zoom / old;
        state.panX = mouse.x - origin.x - (mouse.x - origin.x - state.panX) * ratio;
        state.panY = mouse.y - origin.y - (mouse.y - origin.y - state.panY) * ratio;
    }
    const auto screen = [&](CanvasPosition p) {
        return ImVec2(origin.x + state.panX + p.x * state.zoom,
                      origin.y + state.panY + p.y * state.zoom);
    };
    constexpr float nodeW = 178.0f;
    const float scale = state.zoom;
    const float gridStep = 32.0f * scale;
    for (float x = std::fmod(state.panX, gridStep); x < area.x; x += gridStep)
        for (float y = std::fmod(state.panY, gridStep); y < area.y; y += gridStep)
            draw->AddCircleFilled(
                ImVec2(origin.x + x, origin.y + y), 1.0f, IM_COL32(170, 180, 195, 34));
    // A caller may replace a document (open/reload) without reinitializing
    // layout: stable graph node IDs keep their positions.
    uint32_t ordinal = 0;
    for (const auto& [idNode, n] : doc.nodes) {
        (void)n;
        if (!state.positions.contains(idNode))
            state.positions[idNode] = {float(ordinal % 4) * 255.0f, float(ordinal / 4) * 152.0f};
        ++ordinal;
    }
    const auto pin = [&](uint32_t nodeId, const std::string& name, tour::PortDirection direction) {
        auto it = doc.nodes.find(nodeId);
        if (it == doc.nodes.end())
            return screen({0, 0});
        const tour::Node& n = it->second;
        unsigned row = 0;
        for (const auto& p : n.ports)
            if (p.direction == direction) {
                if (p.name == name)
                    break;
                ++row;
            }
        ImVec2 pos = screen(state.positions[nodeId]);
        return ImVec2(pos.x + (direction == tour::PortDirection::Output ? nodeW * scale : 0),
                      pos.y + (43.0f + 20.0f * row) * scale);
    };
    std::map<std::pair<uint32_t, uint32_t>, int> lanes;
    std::map<float, int> returnLanes;
    float closest = 9.f * 9.f;
    for (const auto& [linkId, link] : doc.links) {
        const ImVec2 a = pin(link.from, link.output, tour::PortDirection::Output);
        const ImVec2 b = pin(link.to, link.input, tour::PortDirection::Input);
        const int lane = Wire::forward(a, b, scale) ? lanes[{link.from, link.to}]++
                                                    : returnLanes[std::max(a.y, b.y)]++;
        const Wire wire(a, b, lane, scale);
        const bool selected = state.selectedLink == int(linkId);
        wire.draw(*draw,
                  selected ? IM_COL32(255, 205, 92, 255) : IM_COL32(120, 193, 240, 255),
                  selected,
                  scale);
        if (hovered) {
            const float d = wire.distanceSquared(mouse);
            if (d < closest) {
                closest = d;
                event.hoveredLink = int(linkId);
            }
        }
    }
    if (state.pendingFrom >= 0) {
        const auto a =
            pin(uint32_t(state.pendingFrom), state.pendingPort, tour::PortDirection::Output);
        draw->AddLine(a, mouse, IM_COL32(245, 200, 95, 255), 2.0f);
        if (ImGui::IsKeyPressed(ImGuiKey_Escape))
            state.pendingFrom = -1;
    }
    for (const auto& [nodeId, n] : doc.nodes) {
        ImVec2 pos = screen(state.positions[nodeId]);
        uint32_t count = 0, inCount = 0, outCount = 0;
        for (const auto& p : n.ports) {
            if (p.direction == tour::PortDirection::Input)
                ++inCount;
            else
                ++outCount;
        }
        count = std::max(inCount, outCount);
        const float h = (57.0f + 20.0f * count) * scale, w = nodeW * scale;
        const ImVec2 bottom(pos.x + w, pos.y + h);
        const bool selected = state.selectedNode == int(nodeId);
        const auto look = style ? style(n) : NodeStyle{};
        draw->AddRectFilled(pos, bottom, IM_COL32(28, 33, 41, 250), 6.0f);
        draw->AddRectFilled(pos,
                            ImVec2(bottom.x, pos.y + 29.0f * scale),
                            activeNode == nodeId ? IM_COL32(24, 117, 89, 255)
                            : selected           ? IM_COL32(90, 104, 156, 255)
                                                 : look.header,
                            6.0f);
        draw->AddRect(pos,
                      bottom,
                      selected ? IM_COL32(245, 212, 113, 255) : IM_COL32(91, 100, 116, 255),
                      6.0f,
                      0,
                      selected ? 2.0f : 1.0f);
        draw->AddText(nullptr,
                      14.0f * scale,
                      ImVec2(pos.x + 9.0f * scale, pos.y + 6.0f * scale),
                      IM_COL32(242, 243, 247, 255),
                      look.title ? look.title : n.type.c_str());
        ImGui::PushID(int(nodeId));
        // Register the smaller hit targets first. An overlapping body
        // button otherwise eats the input half of each pin.
        for (const auto& port : n.ports) {
            const ImVec2 p = pin(nodeId, port.name, port.direction);
            draw->AddCircleFilled(p, 5.4f * scale, IM_COL32(117, 208, 227, 255));
            const bool output = port.direction == tour::PortDirection::Output;
            if (!output)
                draw->AddText(nullptr,
                              ImGui::GetFontSize() * scale,
                              ImVec2(p.x + 10.0f * scale, p.y - 6.0f * scale),
                              IM_COL32(203, 211, 222, 255),
                              port.name.c_str());
            else {
                const float textW = ImGui::CalcTextSize(port.name.c_str()).x * scale;
                draw->AddText(nullptr,
                              ImGui::GetFontSize() * scale,
                              ImVec2(p.x - 10.0f * scale - textW, p.y - 6.0f * scale),
                              IM_COL32(203, 211, 222, 255),
                              port.name.c_str());
            }
            ImGui::PushID(port.name.c_str());
            ImGui::SetCursorScreenPos(ImVec2(p.x - 9.0f * scale, p.y - 9.0f * scale));
            ImGui::InvisibleButton(output ? "##output" : "##input",
                                   ImVec2(18.0f * scale, 18.0f * scale));
            if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
                if (output) {
                    state.pendingFrom = int(nodeId);
                    state.pendingPort = port.name;
                } else if (state.pendingFrom >= 0 &&
                           doc.FindPort(uint32_t(state.pendingFrom),
                                        state.pendingPort,
                                        tour::PortDirection::Output) &&
                           doc.FindPort(uint32_t(state.pendingFrom),
                                        state.pendingPort,
                                        tour::PortDirection::Output)
                                   ->type == port.type) {
                    event.connect = true;
                    event.from = uint32_t(state.pendingFrom);
                    event.to = nodeId;
                    event.output = state.pendingPort;
                    event.input = port.name;
                    state.pendingFrom = -1;
                }
            }
            ImGui::PopID();
        }
        ImGui::SetCursorScreenPos(pos);
        ImGui::InvisibleButton("##nodebody", ImVec2(w, h));
        if (ImGui::IsItemClicked(ImGuiMouseButton_Left)) {
            state.selectedNode = int(nodeId);
            state.selectedLink = -1;
        }
        if (ImGui::IsItemActive() && ImGui::IsMouseDragging(ImGuiMouseButton_Left, 3.0f) &&
            state.pendingFrom < 0) {
            const auto& place = state.positions[nodeId];
            event.moveNode = nodeId;
            event.beginMove = state.dragNode != nodeId;
            state.dragNode = nodeId;
            event.destination = {place.x + ImGui::GetIO().MouseDelta.x / scale,
                                 place.y + ImGui::GetIO().MouseDelta.y / scale};
        }
        ImGui::PopID();
    }
    // Give node bodies and plugs priority, including during connection drags.
    if (ImGui::IsAnyItemHovered() || state.pendingFrom >= 0 || event.connect)
        event.hoveredLink = -1;
    if (event.hoveredLink >= 0 && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        state.selectedLink = event.hoveredLink;
        state.selectedNode = -1;
    }
    draw->PopClipRect();
    ImGui::EndChild();
    return event;
}

} // namespace editor::graphui
