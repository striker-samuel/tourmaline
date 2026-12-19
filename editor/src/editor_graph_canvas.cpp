// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_graph_canvas.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <tuple>

namespace editor::graphui {
constexpr uint32_t Rgba(uint32_t r, uint32_t g, uint32_t b, uint32_t a) {
    return r | (g << 8) | (b << 16) | (a << 24);
}
using Direction = tour::PortDirection;
using Drag = CanvasState::Drag;

void CanvasState::Filter(const tour::Document& doc, View view) {
    if (view != View::All && selectedNode < 0)
        return;
    std::set<uint32_t> keep = extra;
    if (selectedNode >= 0)
        keep.insert(uint32_t(selectedNode));
    if (view == View::Hide) {
        hidden.insert(keep.begin(), keep.end());
        Select();
    } else {
        hidden.clear();
        // Traverse each direction independently, so showing both does
        // not leak into unrelated siblings through a common descendant.
        const auto roots = keep;
        auto walk = [&](bool upstream) {
            std::map<uint32_t, std::vector<uint32_t>> next;
            for (const auto& [id, l] : doc.links)
                next[upstream ? l.to : l.from].push_back(upstream ? l.from : l.to);
            std::vector<uint32_t> stack(roots.begin(), roots.end());
            std::set<uint32_t> seen = roots;
            while (!stack.empty()) {
                const auto n = stack.back();
                stack.pop_back();
                for (auto child : next[n])
                    if (seen.insert(child).second)
                        stack.push_back(child);
            }
            keep.insert(seen.begin(), seen.end());
        };
        if (view == View::Inputs || view == View::Both)
            walk(true);
        if (view == View::Outputs || view == View::Both)
            walk(false);
        if (view != View::All)
            for (const auto& [id, node] : doc.nodes)
                if (!keep.contains(id))
                    hidden.insert(id);
    }
    selectedLink = pendingFrom = -1;
    drag = Drag::None;
    fit = true;
}
void CanvasState::SetPlugs(Plugs mode) {
    if (selectedNode < 0) {
        defaultPlugs = mode;
        plugs.clear();
    } else {
        plugs[uint32_t(selectedNode)] = mode;
        for (auto id : extra)
            plugs[id] = mode;
    }
    pendingFrom = -1;
}

uint32_t PlugColor(std::string_view type) {
    // Shared channel names keep their colors across graph adapters.
    static constexpr std::string_view types[] = {"float",
                                                 "field",
                                                 "flow",
                                                 "particle.points",
                                                 "roots",
                                                 "particles",
                                                 "sweeps",
                                                 "domain",
                                                 "protos",
                                                 "xform",
                                                 "spacing",
                                                 "audio",
                                                 "contours",
                                                 "bool",
                                                 "string"};
    static constexpr uint32_t palette[] = {Rgba(105, 203, 255, 255),
                                           Rgba(120, 226, 139, 255),
                                           Rgba(252, 199, 92, 255),
                                           Rgba(242, 146, 222, 255),
                                           Rgba(163, 221, 94, 255),
                                           Rgba(213, 156, 255, 255),
                                           Rgba(255, 154, 95, 255),
                                           Rgba(75, 222, 206, 255),
                                           Rgba(202, 160, 255, 255),
                                           Rgba(255, 139, 123, 255),
                                           Rgba(250, 220, 116, 255),
                                           Rgba(118, 216, 193, 255),
                                           Rgba(103, 225, 249, 255),
                                           Rgba(255, 136, 153, 255),
                                           Rgba(240, 191, 99, 255)};
    static_assert(std::size(types) == std::size(palette));
    for (size_t i = 0; i < std::size(types); ++i)
        if (types[i] == type)
            return palette[i];
    unsigned hash = 0;
    for (unsigned char c : type)
        hash = hash * 31 + c;
    return palette[hash % std::size(palette)];
}
namespace {
constexpr uint32_t selected = Rgba(255, 215, 112, 255);
constexpr uint32_t ink = Rgba(238, 242, 248, 255);
constexpr uint32_t colors[] = {Rgba(72, 134, 173, 255),
                               Rgba(195, 141, 56, 255),
                               Rgba(66, 151, 117, 255),
                               Rgba(151, 115, 192, 255),
                               Rgba(191, 101, 113, 255),
                               Rgba(75, 150, 158, 255)};
static_assert(std::size(colors) == tour::GraphAnnotation::Colors);

uint32_t Header(Role role) {
    switch (role) {
    case Role::Source:
        return Rgba(18, 83, 91, 255);
    case Role::Operator:
        return Rgba(70, 87, 130, 255);
    case Role::Producer:
        return Rgba(43, 82, 45, 255);
    case Role::Sink:
        return Rgba(105, 50, 29, 255);
    case Role::State:
        return Rgba(54, 91, 144, 255);
    case Role::Entry:
        return Rgba(39, 122, 85, 255);
    case Role::Wildcard:
        return Rgba(124, 79, 158, 255);
    }
    return colors[0];
}
struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    bool Contains(CanvasPosition p) const {
        return p.x >= x && p.y >= y && p.x <= x + w && p.y <= y + h;
    }
    bool ContainsRect(Rect r) const {
        return Contains({r.x, r.y}) && Contains({r.x + r.w, r.y + r.h});
    }
};
Rect Bounds(const tour::GraphAnnotation& a) {
    return {a.x, a.y, a.width, a.height};
}

struct NodeLayout {
    Rect rect;
    std::string title;
    Role role;
    std::vector<std::pair<const tour::Port*, float>> rows;
    CanvasPosition Pin(Direction dir, std::string_view name) const {
        float y = 15;
        for (const auto& [port, row] : rows)
            if (port->direction == dir && port->name == name) {
                y = row;
                break;
            }
        return {rect.x + (dir == Direction::Input ? 0 : rect.w), rect.y + y};
    }
};
using Layout = std::map<uint32_t, NodeLayout>;
using Endpoint = std::tuple<uint32_t, Direction, std::string_view>;
float Width(const char* label) {
#ifdef EDITOR_NATIVE_TOOLS
    return native::Surface().Width(label);
#else
    return ImGui::CalcTextSize(label).x * 15.f / ImGui::GetFontSize();
#endif
}
Layout Measure(const tour::Document& doc, CanvasState& s, const std::set<Endpoint>& connected) {
    Layout result;
    size_t index = 0;
    for (const auto& [id, n] : doc.nodes) {
        const auto [it, inserted] = s.positions.try_emplace(
            id, CanvasPosition{float(index % 4) * 255, float(index / 4) * 152});
        ++index;
        auto& m = result[id];
        const auto caption = s.captions.find(id);
        m.title = caption == s.captions.end() ? n.type : caption->second;
        float width[2] = {}, count[2] = {};
        bool hasOutput = false, hasInput = false;
        const auto mode = s.Mode(id);
        const float factor = 1.f;
        for (const auto& port : n.ports) {
            bool out = port.direction == Direction::Output;
            hasOutput |= out;
            hasInput |= !out;
            if (mode == Plugs::Simple ||
                (mode == Plugs::Connected && !connected.contains({id, port.direction, port.name})))
                continue;
            width[out] = std::max(width[out], factor * Width(port.name.c_str()));
            m.rows.emplace_back(&port, 45 + 20 * count[out]++);
        }
        m.role = s.roles.contains(id) ? s.roles.at(id)
                 : !hasOutput         ? Role::Sink
                 : !hasInput          ? Role::Source
                                      : Role::Operator;
        const float w = std::max({178.f,
                                  width[0] + width[1] + 40.f,
                                  std::min(310.f, factor * Width(m.title.c_str()) + 62)});
        m.rect = {it->second.x,
                  it->second.y,
                  w,
                  m.rows.empty() ? 32.f : 44.f + 20 * std::max(count[0], count[1])};
    }
    return result;
}

struct ToolbarResult {
    bool group = false, note = false;
};
ToolbarResult Toolbar(const tour::Document& doc, CanvasState& s) {
    ToolbarResult result;
#ifdef EDITOR_NATIVE_TOOLS
    auto button = [](const char* text, const char* help, bool active = false, bool enabled = true) {
        return native::Surface().Button(text, help, active, enabled);
    };
#else
    const auto start = ImGui::GetCursorPosX();
    const float end = start + ImGui::GetContentRegionAvail().x;
    bool first = true;
    auto button = [&](const char* text,
                      const char* help,
                      bool active = false,
                      bool enabled = true) {
        const float space = ImGui::GetStyle().ItemSpacing.x;
        if (!first && ImGui::GetItemRectMax().x - ImGui::GetWindowPos().x + space +
                              ImGui::CalcTextSize(text).x + 2 * ImGui::GetStyle().FramePadding.x <=
                          end)
            ImGui::SameLine();
        first = false;
        if (active)
            ImGui::PushStyleColor(ImGuiCol_Button, ImGui::GetStyleColorVec4(ImGuiCol_ButtonActive));
        ImGui::BeginDisabled(!enabled);
        const bool clicked = ImGui::SmallButton(text);
        if (ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
            ImGui::SetTooltip("%s", help);
        ImGui::EndDisabled();
        if (active)
            ImGui::PopStyleColor();
        return clicked;
    };
#endif
    if (button("Fit", "Frame visible nodes. Middle drag to pan, wheel to zoom."))
        s.fit = true;
    const bool room = s.annotations.size() < tour::GraphAnnotation::MaxCount;
    result.group =
        button("+ Box",
               "Box the selection. Shift-click or drag a rectangle to select several nodes.",
               false,
               room);
    result.note =
        button("+ Note", "Add a sticky note. Right-click a title to edit or delete.", false, room);
    const bool sel = s.selectedNode >= 0;
    auto mode = [&](const char* name, Plugs value, const char* help) {
        const bool active =
            sel ? (s.Mode(s.selectedNode) == value &&
                   std::all_of(s.extra.begin(),
                               s.extra.end(),
                               [&](auto id) { return s.Mode(id) == value; }))
                : std::all_of(doc.nodes.begin(), doc.nodes.end(), [&](const auto& pair) {
                      return s.Mode(pair.first) == value;
                  });
        if (button(name, help, active))
            s.SetPlugs(value);
    };
    mode("Simple", Plugs::Simple, "Collapse selected nodes to titles (all if none selected).");
    mode("Connected",
         Plugs::Connected,
         "Show connected plugs on selected nodes (all if none selected).");
    mode("All plugs", Plugs::All, "Show every plug on selected nodes (all if none selected).");
    if (button("Inputs", "Show selection and its upstream dependencies.", false, sel))
        s.Filter(doc, View::Inputs);
    if (button("Both", "Show selection, inputs and outputs.", false, sel))
        s.Filter(doc, View::Both);
    if (button("Outputs", "Show selection and all downstream nodes.", false, sel))
        s.Filter(doc, View::Outputs);
    if (button("Isolate", "Show selected nodes only.", false, sel))
        s.Filter(doc, View::Isolate);
    if (button("Hide", "Hide selected nodes without deleting them.", false, sel))
        s.Filter(doc, View::Hide);
    if (button("Show all", "Restore all nodes and annotations.", false, !s.hidden.empty()))
        s.Filter(doc, View::All);
    return result;
}
} // namespace
CanvasEvent DrawCanvas(const tour::Document& doc,
                       CanvasState& s,
                       const char* id,
                       Point size,
                       const std::function<void()>& beforeEdit) {
    CanvasEvent event;
    if (s.selectedNode >= 0 && !doc.nodes.contains(s.selectedNode))
        s.Select();
    if (s.selectedLink >= 0 && !doc.links.contains(s.selectedLink))
        s.selectedLink = -1;
    auto stale = [&](uint32_t key) { return !doc.nodes.contains(key); };
    std::erase_if(s.extra, stale);
    std::erase_if(s.hidden, stale);
    std::erase_if(s.plugs, [&](auto& p) { return stale(p.first); });
    if (s.pendingFrom >= 0 && !doc.FindPort(s.pendingFrom, s.pendingPort, Direction::Output))
        s.pendingFrom = -1;
#ifdef EDITOR_NATIVE_TOOLS
    (void)id;
    (void)size;
    const auto tools = Toolbar(doc, s);
    auto surface = native::Surface();
    auto* draw = &surface;
    auto input = surface.Start();
    const Point origin{}, area = surface.Size();
    const auto mouse = input.mouse, delta = input.delta, drag = input.drag;
    const bool hovered = input.hover, click = hovered && input.click,
               right = hovered && input.right;
    const bool additive = input.ctrl || input.shift, middle = input.middle, down = input.down,
               released = input.released, twice = input.twice, escape = input.escape, valid = true;
    const bool dragging = down && (std::abs(drag.x) > 2 || std::abs(drag.y) > 2);
    const float wheel = input.wheel;
    auto moveCursor = [&](bool resize) { surface.MoveCursor(resize); };
    auto hint = [&](const char* format, auto... args) { surface.Hint(format, args...); };
    auto text = [&](float size, Point p, uint32_t color, const char* t, float wrap = 0) {
        surface.AddText(size, p, color, t, wrap);
    };
#else
    ImGui::PushID(id);
    const auto tools = Toolbar(doc, s);
    ImGui::BeginChild(
        id, size, true, ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse);
    auto* draw = ImGui::GetWindowDrawList();
    const auto origin = ImGui::GetCursorScreenPos();
    auto area = ImGui::GetContentRegionAvail();
    area.x = std::max(1.f, area.x);
    area.y = std::max(1.f, area.y);
    ImGui::InvisibleButton("##surface",
                           area,
                           ImGuiButtonFlags_MouseButtonLeft | ImGuiButtonFlags_MouseButtonRight |
                               ImGuiButtonFlags_MouseButtonMiddle);
    const bool hovered = ImGui::IsItemHovered();
    const ImGuiIO& io = ImGui::GetIO();
    const auto mouse = io.MousePos;
    const bool click = hovered && ImGui::IsMouseClicked(0),
               right = hovered && ImGui::IsMouseClicked(1);
    const bool additive = io.KeyCtrl || io.KeyShift;

    const auto delta = io.MouseDelta, drag = ImGui::GetMouseDragDelta(0);
    const bool middle = ImGui::IsMouseDragging(2), down = ImGui::IsMouseDown(0),
               released = ImGui::IsMouseReleased(0), twice = ImGui::IsMouseDoubleClicked(0),
               escape = ImGui::IsKeyPressed(ImGuiKey_Escape), valid = ImGui::IsMousePosValid(),
               dragging = ImGui::IsMouseDragging(0);
    const float wheel = io.MouseWheel;
    auto moveCursor = [](bool resize) {
        ImGui::SetMouseCursor(resize ? ImGuiMouseCursor_ResizeNWSE : ImGuiMouseCursor_ResizeAll);
    };
    auto hint = [](const char* format, auto... args) { ImGui::SetTooltip(format, args...); };
    auto text = [&](float size, Point p, uint32_t color, const char* t, float wrap = 0) {
        draw->AddText(nullptr, size, p, color, t, nullptr, wrap);
    };
#endif
    std::set<Endpoint> connected;
    for (const auto& [lid, l] : doc.links) {
        connected.emplace(l.from, Direction::Output, l.output);
        connected.emplace(l.to, Direction::Input, l.input);
    }
    const auto layout = Measure(doc, s, connected);
    auto bounds = [&](bool selection) {
        float x = 1e9f, y = 1e9f, r = -1e9f, b = -1e9f;
        const auto add = [&](Rect a) {
            x = std::min(x, a.x);
            y = std::min(y, a.y);
            r = std::max(r, a.x + a.w);
            b = std::max(b, a.y + a.h);
        };
        for (auto& [key, m] : layout)
            if (!s.hidden.contains(key) && (!selection || s.Selected(key)))
                add(m.rect);
        if (!selection && s.hidden.empty())
            for (auto& a : s.annotations)
                add(Bounds(a));
        return Rect{x, y, r - x, b - y};
    };
    if (s.fit && area.x > 40 && area.y > 40) {
        auto r = bounds(false);
        if (r.w > 0 && r.h > 0) {
            s.zoom = std::clamp(std::min((area.x - 32) / r.w, (area.y - 32) / r.h), .12f, 1.f);
            s.panX = area.x * .5f - (r.x + r.w * .5f) * s.zoom;
            s.panY = area.y * .5f - (r.y + r.h * .5f) * s.zoom;
        }
        s.fit = false;
    }
    if (hovered && middle) {
        s.panX += delta.x;
        s.panY += delta.y;
    }
    if (hovered && wheel != 0) {
        const auto old = s.zoom;
        s.zoom = std::clamp(old * std::pow(1.1f, wheel), .12f, 2.2f);
        s.panX = mouse.x - origin.x - (mouse.x - origin.x - s.panX) * s.zoom / old;
        s.panY = mouse.y - origin.y - (mouse.y - origin.y - s.panY) * s.zoom / old;
    }
    const float z = s.zoom;
    auto screen = [&](float x, float y) {
        return Point(origin.x + s.panX + x * z, origin.y + s.panY + y * z);
    };
    const CanvasPosition cursor{(mouse.x - origin.x - s.panX) / z,
                                (mouse.y - origin.y - s.panY) / z};
    draw->PushClipRect(origin, {origin.x + area.x, origin.y + area.y}, true);
    float step = 32 * z;
    while (step < 14)
        step *= 2;
    for (float x = std::fmod(s.panX, step); x < area.x; x += step)
        for (float y = std::fmod(s.panY, step); y < area.y; y += step)
            draw->AddCircleFilled({origin.x + x, origin.y + y}, 1, Rgba(170, 186, 202, 45));
    auto edit = [&]() {
        if (beforeEdit)
            beforeEdit();
        event.moved = true;
    };
    auto popup = [&](size_t i) {
        s.editBox = int(i);
        const auto& a = s.annotations[i];
        std::snprintf(s.editText, sizeof(s.editText), "%s", a.text.c_str());
        s.editColor = a.color;
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::OpenPopup("##edit-box");
#endif
    };
    const auto newBox = [&](bool note) {
        const auto r = bounds(true);
        tour::GraphAnnotation a;
        a.x = (area.x * .5f - s.panX) / z - 150;
        a.y = (area.y * .5f - s.panY) / z - 90;
        if (!note && r.w > 0) {
            a.x = r.x - 22;
            a.y = r.y - 52;
            a.width = r.w + 44;
            a.height = r.h + 74;
        } else if (note) {
            a.note = true;
            a.color = 1;
            a.text = "";
            a.height = 122;
            if (r.w > 0) {
                a.x = r.x + r.w + 26;
                a.y = r.y;
            }
        }
        return a;
    };
    if (tools.group) {
        edit();
        s.annotations.push_back(newBox(false));
        s.fit = true;
    }
    if (tools.note) {
        // A cancelled draft never dirties the graph or enters the undo history.
        s.editBox = -2;
        s.editText[0] = 0;
        s.editColor = 1;
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::OpenPopup("##edit-box");
#endif
    }
    int box = -1;
    bool resize = false;
    const auto font = std::max(8.f, 15 * z);
    for (size_t i = 0; i < s.annotations.size(); ++i) {
        auto& a = s.annotations[i];
        const Rect r = Bounds(a);
        auto p = screen(a.x, a.y), q = screen(a.x + a.width, a.y + a.height);
        auto color = colors[a.color];
        draw->AddRectFilled(p, q, (color & 0xffffff) | Rgba(0, 0, 0, a.note ? 75 : 30), 5);
        draw->AddRect(p, q, color, 5);
        draw->PushClipRect(p, q, true);
        draw->AddRectFilled(p, {q.x, p.y + 26 * z}, Rgba(20, 25, 32, 220), 5);
        draw->AddRectFilled(p, {q.x, p.y + 26 * z}, (color & 0xffffff) | Rgba(0, 0, 0, 80), 5);
        text(font, {p.x + 8 * z, p.y + 5 * z}, ink, a.note ? "Note" : a.text.c_str());
        if (a.note)
            text(font,
                 {p.x + 9 * z, p.y + 34 * z},
                 ink,
                 a.text.c_str(),
                 std::max(1.f, (a.width - 18) * z));
        draw->AddTriangleFilled(
            {q.x - 14, q.y - 2}, {q.x - 2, q.y - 14}, {q.x - 2, q.y - 2}, color);
        draw->PopClipRect();
        if (hovered && r.Contains(cursor)) {
            bool corner = mouse.x > q.x - 16 && mouse.y > q.y - 16;
            if (corner || cursor.y <= a.y + 26 || a.note) {
                box = int(i);
                resize = corner;
            }
        }
    }

    auto pin = [&](uint32_t key, Direction direction, const std::string& name) {
        auto pos = layout.at(key).Pin(direction, name);
        return screen(pos.x, pos.y);
    };
    // Only long forward links can cross an entire intermediate node.
    // Sort once and limit the search to the span between the two plugs.
    std::vector<Rect> obstacles;
    for (const auto& [key, m] : layout)
        if (!s.hidden.contains(key)) {
            auto p = screen(m.rect.x, m.rect.y);
            obstacles.push_back({p.x, p.y, m.rect.w * z, m.rect.h * z});
        }
    std::sort(obstacles.begin(), obstacles.end(), [](Rect a, Rect b) { return a.x < b.x; });
    int wire = -1;
    float nearest = 64;
    std::map<std::pair<uint32_t, uint32_t>, int> counts, ordinals;
    for (const auto& [lid, l] : doc.links)
        ++counts[{l.from, l.to}];
    for (const auto& [lid, l] : doc.links) {
        if (!layout.contains(l.from) || !layout.contains(l.to) || s.hidden.contains(l.from) ||
            s.hidden.contains(l.to))
            continue;
        auto a = pin(l.from, Direction::Output, l.output);
        auto b = pin(l.to, Direction::Input, l.input);
        auto key = std::make_pair(l.from, l.to);
        // Keep parallel transitions and self loops individually selectable.
        float offset = (ordinals[key]++ - (counts[key] - 1) * .5f) * 28 * z;
        const float dx = std::max(40.f * z, std::abs(a.x - b.x) * .46f);
        if (b.x <= a.x && std::abs(a.y - b.y) < 60 * z)
            offset -= 105 * z;
        Point c1{a.x + dx, a.y + offset}, c2{b.x - dx, b.y + offset};
        const auto* port = doc.FindPort(l.from, l.output, Direction::Output);
        const bool active = int(lid) == s.selectedLink;
        auto segment = [&](Point a, Point c1, Point c2, Point b) {
            draw->AddBezierCubic(a,
                                 c1,
                                 c2,
                                 b,
                                 active ? selected
                                 : port ? PlugColor(port->type)
                                        : ink,
                                 active ? 3.5f : 2.f);
            if (click) {
                Point prev = a;
                for (int step = 1; step <= 36; ++step) {
                    float t = step / 36.f, u = 1 - t;
                    auto cubic = [&](float a, float b, float c, float d) {
                        return u * u * u * a + 3 * u * u * t * b + 3 * u * t * t * c +
                               t * t * t * d;
                    };
                    Point next{cubic(a.x, c1.x, c2.x, b.x), cubic(a.y, c1.y, c2.y, b.y)};
                    float x = next.x - prev.x, y = next.y - prev.y;
                    float f = std::clamp(((mouse.x - prev.x) * x + (mouse.y - prev.y) * y) /
                                             std::max(.0001f, x * x + y * y),
                                         0.f,
                                         1.f);
                    float ex = mouse.x - prev.x - f * x, ey = mouse.y - prev.y - f * y;
                    if (ex * ex + ey * ey < nearest) {
                        nearest = ex * ex + ey * ey;
                        wire = int(lid);
                    }
                    prev = next;
                }
            }
        };
        bool detour = false;
        if (b.x - a.x > 200 * z) {
            const auto first = std::lower_bound(obstacles.begin(),
                                                obstacles.end(),
                                                a.x + 12 * z,
                                                [](Rect r, float x) { return r.x < x; });
            float left = b.x, right = a.x, above = 1e9f, below = -1e9f;
            for (auto it = first; it != obstacles.end() && it->x < b.x - 12 * z; ++it) {
                auto r = *it;
                if (r.x + r.w > b.x - 12 * z || r.y > std::max(a.y, b.y) ||
                    r.y + r.h < std::min(a.y, b.y))
                    continue;
                left = std::min(left, r.x);
                right = std::max(right, r.x + r.w);
                above = std::min(above, r.y);
                below = std::max(below, r.y + r.h);
            }
            if (left < right) {
                const float padding = (13 + float(lid % 3) * 5) * z;
                const float lane = (a.y + b.y < above + below) ? above - padding : below + padding;
                const Point p{left, lane}, q{right, lane};
                const float l = (left + a.x) * .5f, r = (right + b.x) * .5f;
                segment(a, {l, a.y}, {l, lane}, p);
                segment(p, p, q, q);
                segment(q, {r, lane}, {r, b.y}, b);
                detour = true;
            }
        }
        if (!detour)
            segment(a, c1, c2, b);
    }
    if (s.pendingFrom >= 0) {
        const auto* source = doc.FindPort(s.pendingFrom, s.pendingPort, Direction::Output);
        auto p = pin(s.pendingFrom, Direction::Output, s.pendingPort);
        draw->AddBezierCubic(
            p, {p.x + 60, p.y}, {mouse.x - 60, mouse.y}, mouse, PlugColor(source->type), 2);
        if (escape || right)
            s.pendingFrom = -1;
    }
    int node = -1;
    const tour::Port* plug = nullptr;
    for (const auto& [key, m] : layout) {
        if (s.hidden.contains(key))
            continue;
        const auto r = m.rect;
        const auto p = screen(r.x, r.y), q = screen(r.x + r.w, r.y + r.h);
        if (hovered && r.Contains(cursor)) {
            node = int(key);
            plug = nullptr;
        }
        draw->AddRectFilled(p, q, Rgba(29, 34, 43, 254), 5);
        draw->AddRectFilled(p, {q.x, p.y + 30 * z}, Header(m.role), 5);
        const bool active = s.Selected(key);
        draw->AddRect(p, q, active ? selected : Rgba(91, 106, 123, 255), 5, 0, active ? 2.f : 1.f);
        draw->PushClipRect({p.x + 7 * z, p.y}, {q.x - 7 * z, q.y}, true);
        if (z >= .5f) {
            auto number = "#" + std::to_string(key);
            float width = Width(number.c_str()) * font / 15.f;
            text(font,
                 {q.x - 11 * z - width, p.y + 7 * z},
                 Rgba(255, 255, 255, 170),
                 number.c_str());
            draw->PushClipRect(p, {q.x - width - 16 * z, q.y}, true);
        }
        text(font, {p.x + 11 * z, p.y + 7 * z}, ink, m.title.c_str());
        if (z >= .5f)
            draw->PopClipRect();
        draw->PopClipRect();
        if (s.Mode(key) == Plugs::Simple) {
            for (Direction side : {Direction::Input, Direction::Output}) {
                auto endpoint = connected.lower_bound({key, side, std::string_view{}});
                if (endpoint != connected.end() && std::get<0>(*endpoint) == key &&
                    std::get<1>(*endpoint) == side)
                    draw->AddCircleFilled(pin(key, side, ""), 4, ink);
            }
        }
        for (const auto& [port, y] : m.rows) {
            bool out = port->direction == Direction::Output;
            auto at = screen(r.x + (out ? r.w : 0), r.y + y);
            const float dx = mouse.x - at.x, dy = mouse.y - at.y;
            const bool hot = hovered && dx * dx + dy * dy <= std::max(49.f, 81 * z * z);
            if (hot) {
                node = int(key);
                plug = port;
            }
            const auto color = PlugColor(port->type);
            const float radius = std::max(2.f, 5 * z);
            draw->AddCircleFilled(at, radius + 1, Rgba(23, 29, 39, 255));
            if (connected.contains({key, port->direction, port->name}) || hot)
                draw->AddCircleFilled(at, radius, color);
            else
                draw->AddCircle(at, radius, color, 0, 1.8f);
            if (z >= .45f) {
                const float width = Width(port->name.c_str()) * font / 15.f;
                text(font,
                     {at.x + (out ? -10 * z - width : 10 * z), at.y - font * .5f},
                     hot ? color : ink,
                     port->name.c_str());
            }
        }
    }
    auto begin = [&](Drag drag) {
        s.drag = drag;
        s.start = cursor;
        s.last = {mouse.x, mouse.y};
        s.changed = false;
        s.moving.clear();
        s.movingBoxes.clear();
    };
    if (plug) {
        hint("%s (%s)  %s",
             plug->name.c_str(),
             plug->type.c_str(),
             plug->direction == Direction::Input ? "Input" : "Output");
        if (click && plug->direction == Direction::Output) {
            s.pendingFrom = node;
            s.pendingPort = plug->name;
        } else if (plug->direction == Direction::Input && s.pendingFrom >= 0 &&
                   (click || released)) {
            const auto* source = doc.FindPort(s.pendingFrom, s.pendingPort, Direction::Output);
            if (source && source->type == plug->type) {
                event.connect = true;
                event.from = s.pendingFrom;
                event.to = node;
                event.output = s.pendingPort;
                event.input = plug->name;
                s.pendingFrom = -1;
            } else
                hint("Incompatible plug types");
        }
    } else if (node >= 0) {
        if (click || right) {
            if (additive && click && s.Selected(node)) {
                if (s.selectedNode == node) {
                    s.selectedNode = s.extra.empty() ? -1 : int(*s.extra.begin());
                    if (s.selectedNode >= 0)
                        s.extra.erase(s.selectedNode);
                } else
                    s.extra.erase(node);
            } else {
                if (!additive && !s.Selected(node))
                    s.Select();
                if (s.selectedNode >= 0)
                    s.extra.insert(s.selectedNode);
                s.extra.erase(node);
                s.selectedNode = node;
                s.selectedLink = s.pendingFrom = -1;
                if (click) {
                    begin(Drag::Nodes);
                    s.moving = s.extra;
                    s.moving.insert(node);
                }
                event.contextNode = right;
            }
        }
        if (!down && (z < .6f || s.captions.contains(node)))
            hint("%s  #%d", doc.nodes.at(node).type.c_str(), node);
    } else if (box >= 0) {
        moveCursor(resize);
        if (right || twice)
            popup(box);
        else if (click) {
            begin(resize ? Drag::Resize : Drag::Box);
            s.movingBoxes.push_back(box);
            const auto& group = s.annotations[box];
            if (!resize && !group.note) {
                auto r = Bounds(group);
                for (const auto& [key, m] : layout)
                    if (r.ContainsRect(m.rect))
                        s.moving.insert(key);
                for (size_t i = 0; i < s.annotations.size(); ++i)
                    if (i != size_t(box) && r.ContainsRect(Bounds(s.annotations[i])))
                        s.movingBoxes.push_back(i);
            }
        }
    } else if (click) {
        if (!additive || wire >= 0)
            s.Select();
        if (wire >= 0)
            s.selectedLink = wire;
        else
            begin(Drag::Marquee);
    } else if (right) {
        event.contextBackground = true;
        s.context = cursor;
    }
    if (s.drag != Drag::None) {
        if (s.drag == Drag::Marquee) {
            Rect r{std::min(cursor.x, s.start.x),
                   std::min(cursor.y, s.start.y),
                   std::abs(cursor.x - s.start.x),
                   std::abs(cursor.y - s.start.y)};
            draw->AddRectFilled(
                screen(r.x, r.y), screen(r.x + r.w, r.y + r.h), Rgba(85, 170, 235, 40));
            draw->AddRect(screen(r.x, r.y), screen(r.x + r.w, r.y + r.h), ink);
            if (released) {
                for (auto& [key, m] : layout)
                    if (!s.hidden.contains(key) && r.ContainsRect(m.rect) && !s.Selected(key)) {
                        if (s.selectedNode >= 0)
                            s.extra.insert(s.selectedNode);
                        s.selectedNode = int(key);
                        s.selectedLink = s.pendingFrom = -1;
                    }
            }
        } else if ((dragging || released) && valid) {
            const float dx = (mouse.x - s.last.x) / z, dy = (mouse.y - s.last.y) / z;
            if ((dx != 0 || dy != 0) && (s.changed || drag.x != 0 || drag.y != 0)) {
                if (!s.changed)
                    edit();
                event.moved = s.changed = true;
                for (auto key : s.moving)
                    if (s.positions.contains(key)) {
                        auto& p = s.positions.at(key);
                        p.x += dx;
                        p.y += dy;
                    }
                for (auto index : s.movingBoxes)
                    if (index < s.annotations.size()) {
                        auto& a = s.annotations[index];
                        if (s.drag == Drag::Resize) {
                            a.width = std::clamp(a.width + dx, 120.f, 2e6f);
                            a.height = std::clamp(a.height + dy, 60.f, 2e6f);
                        } else {
                            a.x += dx;
                            a.y += dy;
                        }
                    }
                s.last = {mouse.x, mouse.y};
            }
        }
        if (!down)
            s.drag = Drag::None;
    }
    if (released && (drag.x != 0 || drag.y != 0))
        s.pendingFrom = -1;
    draw->PopClipRect();
#ifdef EDITOR_NATIVE_TOOLS
    surface.Finish();
    const bool draft = s.editBox == -2;
    if (draft || (s.editBox >= 0 && size_t(s.editBox) < s.annotations.size())) {
        auto a = draft ? newBox(true) : s.annotations[s.editBox];
        auto& f = *PropertyForm::Current();
        f.Push("annotation/" + std::to_string(s.editBox));
        f.Edit(a.note ? "Sticky note" : "Group title",
               s.editText,
               sizeof(s.editText),
               nullptr,
               a.note);
        int color = int(s.editColor);
        if (f.Choice("Color", &color, {"Blue", "Gold", "Green", "Purple", "Red", "Cyan"}))
            s.editColor = unsigned(color);
        if (f.Action("Apply")) {
            edit();
            a.text = s.editText;
            a.color = s.editColor;
            if (draft) {
                s.annotations.push_back(std::move(a));
                s.fit = true;
            } else
                s.annotations[s.editBox] = std::move(a);
            s.editBox = -1;
        } else if (f.Action("Cancel") || escape)
            s.editBox = -1;
        else if (!draft && f.Action(a.note ? "Delete note" : "Remove box")) {
            edit();
            s.annotations.erase(s.annotations.begin() + s.editBox);
            s.editBox = -1;
        }
        f.Pop();
    }
#else
    if (ImGui::BeginPopup("##edit-box")) {
        const bool draft = s.editBox == -2;
        if (!draft && (s.editBox < 0 || size_t(s.editBox) >= s.annotations.size()))
            ImGui::CloseCurrentPopup();
        else {
            auto a = draft ? newBox(true) : s.annotations[s.editBox];
            ImGui::TextUnformatted(a.note ? "Sticky note" : "Group title");
            if (ImGui::IsWindowAppearing())
                ImGui::SetKeyboardFocusHere();
            ImGui::SetNextItemWidth(290);
            if (a.note)
                ImGui::InputTextMultiline("##text", s.editText, sizeof(s.editText), {290, 95});
            else
                ImGui::InputText("##text", s.editText, sizeof(s.editText));
            for (unsigned i = 0; i < std::size(colors); ++i) {
                if (i)
                    ImGui::SameLine();
                ImGui::PushID(int(i));
                if (ImGui::ColorButton("##color",
                                       ImGui::ColorConvertU32ToFloat4(colors[i]),
                                       ImGuiColorEditFlags_NoTooltip |
                                           ImGuiColorEditFlags_NoDragDrop))
                    s.editColor = i;
                if (s.editColor == i)
                    ImGui::GetWindowDrawList()->AddRect(
                        ImGui::GetItemRectMin(), ImGui::GetItemRectMax(), ink, 2, 0, 2);
                ImGui::PopID();
            }
            if (ImGui::Button("Apply")) {
                edit();
                a.text = s.editText;
                a.color = s.editColor;
                if (draft) {
                    s.annotations.push_back(std::move(a));
                    s.fit = true;
                } else
                    s.annotations[s.editBox] = std::move(a);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel"))
                ImGui::CloseCurrentPopup();
            ImGui::SameLine();
            if (!draft && ImGui::Button(a.note ? "Delete note" : "Remove box")) {
                edit();
                s.annotations.erase(s.annotations.begin() + s.editBox);
                s.editBox = -1;
                ImGui::CloseCurrentPopup();
            }
        }
        ImGui::EndPopup();
    }
    ImGui::EndChild();
    ImGui::PopID();
#endif
    return event;
}
} // namespace editor::graphui
