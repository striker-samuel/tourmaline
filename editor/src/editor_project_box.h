// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <glm/glm.hpp>

namespace editor::picking {

// The rectangle encloses a projected box, with no visibility or alpha test.
// NDC Y already increases downwards in the editor's Vulkan projection.
struct ProjectedBox {
    enum class Clip { Invalid, Inside, Partial, Outside, Behind, Near, Far };
    Clip clip = Clip::Invalid;
    glm::vec2 lo{1.f};
    glm::vec2 hi{0.f};

    bool intersects() const {
        return clip == Clip::Inside || clip == Clip::Partial;
    }
    const char* status() const {
        constexpr const char* names[] = {
            "invalid", "inside", "partial", "outside", "behind", "near", "far"};
        return names[int(clip)];
    }
};

// Clip in homogeneous space before dividing by w. For perspective and
// orthographic cameras the depth planes are parallel in world space.
// Vertices of the clipped box are original corners or intersections of
// the twelve edges with z = 0 (far) and z = w (near) in reversed Z.
inline ProjectedBox ProjectBox(const glm::mat4& clipFromLocal, glm::vec3 mn, glm::vec3 mx) {
    using Clip = ProjectedBox::Clip;
    if (glm::any(glm::greaterThan(mn, mx)))
        return {};
    std::array<glm::vec4, 8> corners;
    unsigned beyond = 0, before = 0, behind = 0;
    glm::vec2 lo(2.f), hi(-2.f);
    auto include = [&](glm::vec4 p) {
        const auto xy = glm::vec2(p) / p.w;
        lo = glm::min(lo, xy);
        hi = glm::max(hi, xy);
    };
    for (unsigned i = 0; i < corners.size(); ++i) {
        const auto p =
            clipFromLocal *
            glm::vec4(i & 1 ? mx.x : mn.x, i & 2 ? mx.y : mn.y, i & 4 ? mx.z : mn.z, 1.f);
        if (!std::isfinite(p.w) || !std::isfinite(p.z) || !std::isfinite(p.x) ||
            !std::isfinite(p.y))
            return {};
        corners[i] = p;
        behind += p.w <= 0;
        beyond += p.z < 0;
        before += p.z > p.w;
        if (p.w > 0 && p.z >= 0 && p.z <= p.w)
            include(p);
    }
    if (behind == 8)
        return {Clip::Behind};
    if (beyond == 8)
        return {Clip::Far};
    if (before == 8)
        return {Clip::Near};
    if (beyond || before) {
        for (unsigned axis : {1u, 2u, 4u}) {
            for (unsigned i = 0; i < 8; ++i) {
                if (i & axis)
                    continue;
                const auto a = corners[i], b = corners[i | axis];
                auto cross = [&](double u, double v) {
                    if ((u < 0) == (v < 0))
                        return;
                    const auto p = glm::mix(glm::dvec4(a), glm::dvec4(b), u / (u - v));
                    if (p.w > 0)
                        include(glm::vec4(p));
                };
                if (beyond)
                    cross(a.z, b.z);
                if (before)
                    cross(double(a.w) - a.z, double(b.w) - b.z);
            }
        }
    }
    if (hi.x < -1 || hi.y < -1 || lo.x >= 1 || lo.y >= 1)
        return {Clip::Outside};
    const bool partial = before || beyond || lo.x < -1 || lo.y < -1 || hi.x > 1 || hi.y > 1;
    return {partial ? Clip::Partial : Clip::Inside,
            glm::max(lo * .5f + .5f, glm::vec2(0)),
            glm::min(hi * .5f + .5f, glm::vec2(1))};
}

} // namespace editor::picking
