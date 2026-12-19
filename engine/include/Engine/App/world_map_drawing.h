// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Shared by the runtime map and the native editor. The canvas supplies
// projection, text metrics, line drawing and the relief raster backend.
#include <Engine/App/world_map_view.h>
#include <cstdint>
#include <cstdio>
#include <type_traits>
namespace tour::worldmap {
inline constexpr uint32_t mapColor(unsigned r, unsigned g, unsigned b, unsigned a) {
    return r | (g << 8) | (b << 16) | (a << 24);
}
inline constexpr uint32_t mint = mapColor(105, 247, 215, 255);
inline constexpr uint32_t gold = mapColor(255, 207, 99, 255);
inline constexpr uint32_t paper = mapColor(235, 243, 244, 255);
inline constexpr uint32_t ink = mapColor(12, 21, 29, 225);

template <class Backend> struct MapDrawing : Backend {
    explicit MapDrawing(State& input) : Backend{input} {}
    using Backend::cursor;
    using Backend::dl;
    using Backend::hovered;
    using Backend::mid;
    using Backend::pixel;
    using Backend::pos;
    using Backend::size;
    using Backend::state;
    using Backend::tag;
    glm::vec2 world(glm::vec2 p) const {
        return state.view.world(p - mid);
    }
    glm::vec2 screen(glm::vec2 p) const {
        return mid + state.view.offset(p);
    }
    auto project(glm::vec2 p) const {
        return pixel(screen(p));
    }
    Bounds visible() const {
        return {world(pos), world(pos + size)};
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
                            k == 0 ? mapColor(255, 164, 120, 166)
                                   : mapColor(196, 220, 229, major ? 95 : 39),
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
            const auto l = pixel(p + d * 45.f - side * 22.f);
            const auto r = pixel(p + d * 45.f + side * 22.f);
            dl->AddTriangleFilled(pixel(p), l, r, mapColor(148, 255, 235, 50));
            dl->AddLine(pixel(p), l, mint);
            dl->AddLine(pixel(p), r, mint);
        }
        dl->AddCircleFilled(pixel(p), 7.f, ink);
        dl->AddCircleFilled(pixel(p), 4.5f, mint);
    }

    template <class Height>
    void finish(glm::vec2 eye, Height height, const char* detail = "") const {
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
            this->text(pixel(base - glm::vec2(0, 23)), paper, buf);
            const auto north = pos + glm::vec2(size.x - 23, 24);
            dl->AddCircleFilled(pixel(north), 16, ink);
            dl->AddTriangleFilled(pixel(north + glm::vec2(0, -12)),
                                  pixel(north + glm::vec2(6, 0)),
                                  pixel(north - glm::vec2(6, 0)),
                                  mint);
            this->text(pixel(north - glm::vec2(4, 1)), paper, "N");
        }
        if (size.y > 62) {
            const glm::vec2 p = hovered ? cursor : eye;
            const auto y = height(p);
            const char* label = hovered ? "" : "Camera  ";
            if (y)
                std::snprintf(buf, sizeof(buf), "%sX %.1f  Z %.1f  H %.1f m", label, p.x, p.y, *y);
            else
                std::snprintf(buf, sizeof(buf), "%sX %.1f  Z %.1f", label, p.x, p.y);
            tag(pos + 7.f, buf);
            if (*detail && size.y > 115)
                tag(pos + glm::vec2(7, 15 + this->fontHeight()), detail, mint);
        }
        this->endDrawing();
    }
};

// Sample only the visible intersection. A shared vertex per sample bounds
// the mesh to 161^2 vertices, even when zoomed into a single terrain tile.
// The editor sees live stamps and neither host needs a preview descriptor.
template <class Canvas, class Height, class Paint, class WaterPaint = std::nullptr_t>
float relief(const Canvas& c,
             Bounds bounds,
             float low,
             float high,
             std::optional<float> water,
             Height height,
             Paint paint,
             WaterPaint waterPaint = nullptr) {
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
    auto& h = c.state.heights;
    h.resize(size_t(stride) * (nz + 1));
    float bottom = 0, top = 0;
    for (int z = 0; z <= nz; ++z)
        for (int x = 0; x <= nx; ++x) {
            const float y = height(point(x, z));
            h[z * stride + x] = y;
            bottom = (x || z) ? std::min(bottom, y) : y;
            top = (x || z) ? std::max(top, y) : y;
        }
    if (!c.state.water)
        water.reset();
    auto* dl = c.dl;
    if (c.state.terrain) {

        auto mesh = c.reliefMesh(nx, nz);
        for (int z = 0; z <= nz; ++z)
            for (int x = 0; x <= nx; ++x) {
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
                    color = t < .5f
                                ? glm::mix(glm::vec3(43, 83, 74), glm::vec3(150, 160, 103), 2 * t)
                                : glm::mix(glm::vec3(150, 160, 103),
                                           glm::vec3(235, 220, 200),
                                           2 * t - 1);
                    if (c.state.ecotopes)
                        color = paint(p, color);
                    const float dx = (h[i + (x < nx)] - h[i - (x > 0)]) / step.x;
                    const float dz = (h[i + stride * (z < nz)] - h[i - stride * (z > 0)]) / step.y;
                    color *= 1.f + .38f * std::clamp(dx + dz, -1.f, 1.f);
                }
                color = glm::min(color, glm::vec3(255));

                mesh.vertex(
                    c.project(p), mapColor(int(color.r), int(color.g), int(color.b), 255), x, z);
            }
        mesh.finish();
    }
    const float interval = division(std::max(.1f, (top - bottom) * .16f));
    if (c.state.contours && top > bottom) {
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
                        decltype(c.project(lo)) hits[2];
                        int n = 0;
                        for (int edge = 0; edge < 3; ++edge) {
                            const int a = corners[edge], b = corners[edge + 1];
                            if ((y[a] < level) != (y[b] < level))
                                hits[n++] =
                                    c.project(glm::mix(p[a], p[b], (level - y[a]) / (y[b] - y[a])));
                        }
                        if (n == 2 && budget > 0) {
                            dl->AddLine(hits[0],
                                        hits[1],
                                        c.state.terrain ? mapColor(19, 38, 33, 125)
                                                        : mapColor(168, 196, 171, 150));
                            --budget;
                        }
                    }
                }
            }
    }
    return c.state.contours && top > bottom ? interval : 0;
}

} // namespace tour::worldmap
