// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Shared immediate-mode map for the viewer and editor. Hosts supply their
// own terrain sampler, scene overlays and actions for Navigate / Sculpt.
#include <Engine/App/world_map_view.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <imgui.h>
#include <optional>
#include <string>
#include <type_traits>

namespace tour::worldmap {

inline ImVec2 pixel(glm::vec2 p) {
    return {p.x, p.y};
}
inline glm::vec2 xy(ImVec2 p) {
    return {p.x, p.y};
}
inline constexpr ImU32 mint = IM_COL32(105, 247, 215, 255);
inline constexpr ImU32 gold = IM_COL32(255, 207, 99, 255);
inline constexpr ImU32 paper = IM_COL32(235, 243, 244, 255);
inline constexpr ImU32 ink = IM_COL32(12, 21, 29, 225);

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
             const char* paintLabel = "Sculpt",
             std::optional<Command> command = {}) {
    // When the host supplies a command, reuse the map actions and popups
    // without allocating a second row of controls above the canvas.
    const auto button = [&](Command id, const char* label, bool active = false) {
        if (command)
            return *command == id;
        if (id != Command::Fit && id != Command::Navigate)
            next(label);
        return toggle(label, active);
    };
    const auto help = [&](const char* detail) {
        if (!command)
            hint(detail);
    };
    if (button(Command::Fit, "Fit"))
        state.frame = bounds;
    help("Frame the entire map");
    if (button(Command::Local, "Local")) {
        const glm::vec2 span = bounds.hi - bounds.lo;
        const glm::vec2 r(std::min(1000.f, 0.25f * std::max(span.x, span.y)));
        state.frame = Bounds{eye - r, eye + r};
    }
    help("Zoom in around the active camera");
    if (button(Command::Follow, "Follow", state.view.follow))
        state.view.follow = !state.view.follow;
    help("Track the active camera. Drag to stop following.");
    if (button(Command::Layers, "Layers"))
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
    if (button(Command::Location, "Go to")) {
        state.destination = state.view.center;
        ImGui::OpenPopup("##locations");
    }
    help("Center the map on coordinates, a pin or an authored location");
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
    if (button(Command::Navigate, "Navigate", state.tool == Tool::Navigate))
        state.tool = Tool::Navigate;
    help(editor ? "Click to aim the viewport or select a marker. Drag to pan."
                : "Click to move the camera. Drag to pan. Wheel to zoom.");
    if (button(Command::Pin, "Pin", state.tool == Tool::Pin))
        state.tool = Tool::Pin;
    help("Click to place a pin. Go to shows its coordinates.");
    if (button(Command::Ruler, "Ruler", state.tool == Tool::Ruler))
        state.tool = Tool::Ruler;
    help("Click twice to measure horizontal distance and elevation change");
    if (editor && hasTerrain) {
        if (button(Command::Paint, paintLabel, state.tool == Tool::Sculpt))
            state.tool = Tool::Sculpt;
        help("Left-drag to paint terrain. Middle or right-drag to pan.");
    }
    ImGui::BeginDisabled(!state.pin && !state.start);
    if (button(Command::Clear, "Clear")) {
        state.pin.reset();
        state.start.reset();
        state.end.reset();
    }
    ImGui::EndDisabled();
    help("Clear the pin and ruler");
}

struct Canvas {
    State& state;
    ImDrawList* dl = ImGui::GetWindowDrawList();
    glm::vec2 pos = xy(ImGui::GetCursorScreenPos());
    glm::vec2 size = xy(ImGui::GetContentRegionAvail());
    glm::vec2 mid = pos + size * .5f;
    glm::vec2 mouse = xy(ImGui::GetIO().MousePos);
    glm::vec2 cursor{};
    bool hovered = false, click = false, painting = false;

    glm::vec2 world(glm::vec2 p) const {
        return state.view.world(p - mid);
    }
    glm::vec2 screen(glm::vec2 p) const {
        return mid + state.view.offset(p);
    }
    ImVec2 project(glm::vec2 p) const {
        return pixel(screen(p));
    }
    Bounds visible() const {
        return {world(pos), world(pos + size)};
    }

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
        cursor = world(mouse);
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

    // The editor can supply a finite debug grid. Outside it and at
    // regional scales use the same metre divisions as the runtime.
    void grid(float cell = 0.f, int extent = 0) const {
        if (!state.grid)
            return;
        const float s = state.view.scale;
        const Bounds b = visible();
        const float radius = cell * float(extent);
        const bool local = cell * s >= 6.f && b.lo.x < radius && b.lo.y < radius &&
                           b.hi.x > -radius && b.hi.y > -radius;
        const float step = local ? cell : division(82.f / s);
        for (int axis = 0; axis < 2; ++axis) {
            const float lo = local ? std::max(-radius, b.lo[axis]) : b.lo[axis];
            const float hi = local ? std::min(radius, b.hi[axis]) : b.hi[axis];
            const double first = std::ceil(double(lo) / step);
            const int count = std::min(2048, int(std::ceil((hi - lo) / step)) + 1);
            for (int i = 0; i < count; ++i) {
                const double k = first + i;
                const float v = float(k * step);
                if (v > hi)
                    break;
                glm::vec2 a = local ? glm::max(b.lo, glm::vec2(-radius)) : b.lo;
                glm::vec2 z = local ? glm::min(b.hi, glm::vec2(radius)) : b.hi;
                a[axis] = z[axis] = v;
                const bool major = std::fmod(k, 5.) == 0;
                dl->AddLine(project(a),
                            project(z),
                            k == 0 ? IM_COL32(255, 164, 120, 166)
                                   : IM_COL32(196, 220, 229, major ? 95 : 39),
                            k == 0 ? 1.6f : 1.f);
            }
        }
    }

    void camera(glm::vec2 eye, glm::vec2 forward) const {
        if (!state.camera)
            return;
        const glm::vec2 p = screen(eye);
        if (glm::length(forward) > 1e-4f) {
            const glm::vec2 d = glm::normalize(forward), side(-d.y, d.x);
            const ImVec2 l = pixel(p + d * 45.f - side * 22.f);
            const ImVec2 r = pixel(p + d * 45.f + side * 22.f);
            dl->AddTriangleFilled(pixel(p), l, r, IM_COL32(148, 255, 235, 50));
            dl->AddLine(pixel(p), l, mint);
            dl->AddLine(pixel(p), r, mint);
        }
        dl->AddCircleFilled(pixel(p), 7.f, ink);
        dl->AddCircleFilled(pixel(p), 4.5f, mint);
    }

    template <class Height>
    void finish(glm::vec2 eye,
                Height height,
                const char* detail = "",
                std::string* readout = nullptr) const {
        char buf[192];
        if (state.pin) {
            const auto p = screen(*state.pin);
            dl->AddCircleFilled(pixel(p), 6, ink);
            dl->AddCircleFilled(pixel(p), 3.5f, gold);
            std::snprintf(buf, sizeof(buf), "Pin  %.1f m", glm::distance(*state.pin, eye));
            tag(p + glm::vec2(8, -24), buf, gold);
        }
        if (state.start) {
            const glm::vec2 a = *state.start, b = state.end.value_or(cursor);
            dl->AddCircleFilled(project(a), 4, gold);
            if (state.end || (hovered && state.tool == Tool::Ruler)) {
                dl->AddLine(project(a), project(b), ink, 4.f);
                dl->AddLine(project(a), project(b), gold, 2.f);
                dl->AddCircleFilled(project(b), 4, gold);
                const auto ha = height(a), hb = height(b);
                if (ha && hb)
                    std::snprintf(
                        buf, sizeof(buf), "%.1f m   dY %+.1f m", glm::distance(a, b), *hb - *ha);
                else
                    std::snprintf(buf, sizeof(buf), "%.1f m", glm::distance(a, b));
                tag(screen((a + b) * .5f) + glm::vec2(6, 5), buf, gold);
            }
        }
        const float s = state.view.scale;
        if (size.x > 145 && size.y > 95) {
            const float meters = division(std::min(140.f, size.x * .38f) / s);
            const float width = meters * s;
            const auto base = pos + glm::vec2(14, size.y - 13);
            dl->AddRectFilled(pixel(base - glm::vec2(7, 25)),
                              pixel(base + glm::vec2(std::max(width, 60.f) + 7, 7)),
                              ink,
                              3);
            dl->AddLine(pixel(base), pixel(base + glm::vec2(width, 0)), paper, 2);
            for (float dx : {0.f, width})
                dl->AddLine(
                    pixel(base + glm::vec2(dx, -5)), pixel(base + glm::vec2(dx, 1)), paper, 2);
            if (meters >= 1000)
                std::snprintf(buf, sizeof(buf), "%g km", meters / 1000);
            else
                std::snprintf(buf, sizeof(buf), "%g m", meters);
            dl->AddText(pixel(base - glm::vec2(0, 23)), paper, buf);
            const auto north = pos + glm::vec2(size.x - 23, 24);
            dl->AddCircleFilled(pixel(north), 16, ink);
            dl->AddTriangleFilled(pixel(north + glm::vec2(0, -12)),
                                  pixel(north + glm::vec2(6, 0)),
                                  pixel(north - glm::vec2(6, 0)),
                                  mint);
            dl->AddText(pixel(north - glm::vec2(4, 1)), paper, "N");
        }
        if (size.y > 62) {
            const glm::vec2 p = hovered ? cursor : eye;
            const auto y = height(p);
            const char* label = hovered ? "" : "Camera  ";
            if (y)
                std::snprintf(buf, sizeof(buf), "%sX %.1f  Z %.1f  H %.1f m", label, p.x, p.y, *y);
            else
                std::snprintf(buf, sizeof(buf), "%sX %.1f  Z %.1f", label, p.x, p.y);
            if (readout) {
                *readout = buf;
                if (*detail)
                    readout->append("    ").append(detail);
            } else {
                tag(pos + 7.f, buf);
                if (*detail && size.y > 115)
                    tag(pos + glm::vec2(7, 15 + ImGui::GetFontSize()), detail, mint);
            }
        }
        dl->PopClipRect();
    }
};

// Display colors only. Keep the same key in the viewer and channel editor.
inline glm::vec3 ecotopeColor(float heath, float wet) {
    const float total = std::max(1.f, heath + wet);
    return (glm::vec3(57, 123, 115) * std::max(0.f, 1.f - heath - wet) +
            glm::vec3(242, 188, 74) * heath + glm::vec3(66, 75, 157) * wet) /
           total;
}

// X east, Z south. Compare the unit normal against northwest light at
// 45 degrees. Flat terrain retains its palette value. Exaggerate gentle
// slopes, but retain ambient fill on steep faces and limit highlights.
inline float reliefLight(float dx, float dz) {
    dx *= 2.f;
    dz *= 2.f;
    constexpr float up = .70710678f;
    const float diffuse = (up + .5f * (dx + dz)) / std::sqrt(1.f + dx * dx + dz * dz);
    return std::clamp(1.f + .75f * (diffuse - up), .60f, 1.20f);
}

enum class ReliefChange { Paint, Height };

// Sample only the visible intersection. A shared vertex per sample bounds
// the mesh to 161^2 vertices, even when zoomed into a single terrain tile.
// The editor sees live stamps and neither host needs a preview descriptor.
template <class Height, class Paint, class WaterPaint = std::nullptr_t>
float relief(const Canvas& c,
             Bounds bounds,
             float low,
             float high,
             std::optional<float> water,
             Height height,
             Paint paint,
             WaterPaint waterPaint = nullptr,
             const ReliefSource* source = nullptr,
             const Bounds* change = nullptr,
             ReliefChange kind = ReliefChange::Paint) {
    if (!c.state.terrain && !c.state.contours)
        return 0;
    const auto visible = c.visible();
    const glm::vec2 lo = glm::max(bounds.lo, visible.lo);
    const glm::vec2 hi = glm::min(bounds.hi, visible.hi);
    if (glm::any(glm::lessThanEqual(hi, lo)))
        return 0;
    const auto pixels = (hi - lo) * c.state.view.scale;
    const int nx = std::clamp(int(pixels.x / 3), 1, 160);
    const int nz = std::clamp(int(pixels.y / 3), 1, 160);
    const int stride = nx + 1;
    const glm::vec2 step = (hi - lo) / glm::vec2(nx, nz);
    const auto point = [&](int x, int z) { return lo + glm::vec2(x, z) * step; };
    if (!c.state.water)
        water.reset();
    auto& h = c.state.heights;
    auto& colors = c.state.colors;
    auto& cached = c.state.reliefKey;
    auto& bottom = c.state.bottom;
    auto& top = c.state.top;
    const ReliefKey key{source ? *source : ReliefSource{},
                        bounds.lo,
                        bounds.hi,
                        lo,
                        hi,
                        nx,
                        nz,
                        low,
                        high,
                        water,
                        c.state.terrain,
                        c.state.ecotopes};
    if (!source || cached != key) {
        // A local edit covers all changed samples since the last cached
        // revision. Panning, resampling, or changing the source forces a
        // full refresh. Invalidate before any reads that could throw.
        glm::ivec2 first(0), last(nx, nz);
        bool local = false;
        if (source && cached && change) {
            auto prior = key;
            prior.source.revision = cached->source.revision;
            local = *cached == prior;
        }
        cached.reset();
        if (local) {
            const auto clipped = [&](glm::vec2 p) {
                return glm::clamp((p - lo) / step, glm::vec2(0), glm::vec2(nx, nz));
            };
            first = glm::ivec2(glm::floor(clipped(change->lo)));
            last = glm::ivec2(glm::ceil(clipped(change->hi)));
        }
        if (!local || kind == ReliefChange::Height) {
            c.state.contoursReady = false;
            h.resize(size_t(stride) * (nz + 1));
            for (int z = first.y; z <= last.y; ++z)
                for (int x = first.x; x <= last.x; ++x)
                    h[z * stride + x] = height(point(x, z));
            // An edit may remove the previous peak or lowest point.
            const auto [mn, mx] = std::minmax_element(h.begin(), h.end());
            bottom = *mn;
            top = *mx;
            // Color also depends on the centered height gradient.
            first = glm::max(first - 1, glm::ivec2(0));
            last = glm::min(last + 1, glm::ivec2(nx, nz));
        }
        if (c.state.terrain) {
            colors.resize(h.size());
            for (int z = first.y; z <= last.y; ++z)
                for (int x = first.x; x <= last.x; ++x) {
                    const int i = z * stride + x;
                    const float y = h[i];
                    const glm::vec2 p = point(x, z);
                    const float t = std::clamp((y - low) / std::max(.01f, high - low), 0.f, 1.f);
                    glm::vec3 color;
                    if (water && y <= *water) {
                        const float deep =
                            std::clamp((*water - y) / std::max(3.f, (high - low) * .08f), 0.f, 1.f);
                        color = glm::mix(glm::vec3(57, 151, 179), glm::vec3(23, 67, 110), deep);
                        if constexpr (!std::is_same_v<WaterPaint, std::nullptr_t>)
                            color = waterPaint(p, color, *water - y);
                    } else {
                        color =
                            t < .5f
                                ? glm::mix(glm::vec3(37, 84, 91), glm::vec3(95, 155, 117), 2 * t)
                                : glm::mix(
                                      glm::vec3(95, 155, 117), glm::vec3(239, 191, 131), 2 * t - 1);
                        if (c.state.ecotopes)
                            color = paint(p, color);
                        // Central differences span two steps except at the boundary.
                        const float dx = (h[i + (x < nx)] - h[i - (x > 0)]) /
                                         (step.x * (x > 0 && x < nx ? 2.f : 1.f));
                        const float dz = (h[i + stride * (z < nz)] - h[i - stride * (z > 0)]) /
                                         (step.y * (z > 0 && z < nz ? 2.f : 1.f));
                        const float peak = std::max({color.r, color.g, color.b, 1.f});
                        color *= std::min(reliefLight(dx, dz), 255.f / peak);
                    }
                    color = glm::min(color, glm::vec3(255));
                    colors[i] = IM_COL32(int(color.r), int(color.g), int(color.b), 255);
                }
        }
        if (source)
            cached = key;
    }
    auto* dl = c.dl;
    if (c.state.terrain) {
        const ImVec2 uv = ImGui::GetFontTexUvWhitePixel();
        dl->PrimReserve(nx * nz * 6, int(h.size()));
        const unsigned int base = dl->_VtxCurrentIdx;
        for (int z = 0; z <= nz; ++z)
            for (int x = 0; x <= nx; ++x) {
                const int i = z * stride + x;
                dl->PrimWriteVtx(c.project(point(x, z)), uv, colors[i]);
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
    }
    const float interval = division(std::max(.1f, (top - bottom) * .16f));
    auto& segments = c.state.contourSegments;
    if (c.state.contours && top > bottom && !c.state.contoursReady) {
        segments.clear();
        // Interpolate crossings on the same pair of triangles as the
        // relief. Bound dense/cliff work independently of the height span.
        int budget = 8192;
        for (int z = 0; z < nz && budget > 0; ++z)
            for (int x = 0; x < nx && budget > 0; ++x) {
                const int i = z * stride + x;
                const float y[] = {h[i], h[i + 1], h[i + stride + 1], h[i + stride]};
                const auto [mn, mx] = std::minmax_element(y, y + 4);
                const float first = (std::floor(*mn / interval) + 1) * interval;
                if (first > *mx)
                    continue;
                const glm::vec2 p[] = {
                    point(x, z), point(x + 1, z), point(x + 1, z + 1), point(x, z + 1)};
                for (int k = 0; k < 8; ++k) {
                    const float level = first + k * interval;
                    if (level > *mx)
                        break;
                    if (water && level <= *water)
                        continue;
                    for (int tri = 1; tri <= 2; ++tri) {
                        const int corners[] = {0, tri, tri + 1, 0};
                        glm::vec2 hits[2];
                        int n = 0;
                        for (int edge = 0; edge < 3; ++edge) {
                            const int a = corners[edge], b = corners[edge + 1];
                            if ((y[a] < level) != (y[b] < level))
                                hits[n++] = glm::mix(p[a], p[b], (level - y[a]) / (y[b] - y[a]));
                        }
                        if (n == 2 && budget > 0) {
                            segments.emplace_back(hits[0], hits[1]);
                            --budget;
                        }
                    }
                }
            }
        c.state.contoursReady = true;
    }
    if (!c.state.contours || top <= bottom)
        return 0;
    const auto inkColor =
        c.state.terrain ? IM_COL32(19, 38, 33, 125) : IM_COL32(168, 196, 171, 150);
    for (const auto& pair : segments)
        dl->AddLine(c.project({pair.x, pair.y}), c.project({pair.z, pair.w}), inkColor);
    return interval;
}

} // namespace tour::worldmap
