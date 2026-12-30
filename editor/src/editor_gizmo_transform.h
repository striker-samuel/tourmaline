// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>
#include <glm/gtc/quaternion.hpp>
#include <limits>
#include <span>
#include <vector>

namespace editor::gizmo {

struct CameraFit {
    float distance, halfHeight, farClip;
};

// Solve all six frustum planes in orbit coordinates. A corner towards the eye
// has positive view Z, leaving less distance for its projected X and Y.
inline CameraFit FitBox(glm::vec3 half,
                        glm::mat3 view,
                        float aspect,
                        float fovYDeg,
                        float nearClip,
                        float farClip,
                        bool ortho) {
    constexpr float padding = 1.08f;
    const float slope = std::tan(glm::radians(std::clamp(fovYDeg, 1.f, 179.f) * .5f));
    float distance = 1.f, halfHeight = .5f, depth = 0.f;
    for (unsigned i = 0; i < 8; ++i) {
        const auto corner =
            view *
            glm::vec3(i & 1 ? half.x : -half.x, i & 2 ? half.y : -half.y, i & 4 ? half.z : -half.z);
        const float span = padding * std::max(std::abs(corner.x) / aspect, std::abs(corner.y));
        halfHeight = std::max(halfHeight, span);
        depth = std::max(depth, corner.z);
        if (!ortho)
            distance = std::max(distance, corner.z + span / slope);
    }
    const float reach = padding * depth + .1f;
    distance = std::max(distance, reach + nearClip);
    return {distance, halfHeight, std::max(farClip, distance + reach)};
}

// A selected descendant inherits the world edit from its nearest selected
// ancestor. Keep the primary selection and the pivot independent of this list.
template <class Parent>
std::vector<uint32_t> Roots(std::span<const uint32_t> selected, size_t count, Parent parent) {
    std::vector<uint32_t> roots;
    roots.reserve(selected.size());
    std::vector<uint8_t> membership;
    if (selected.size() > 16) {
        membership.resize(count);
        for (auto node : selected)
            if (node < count)
                membership[node] = 1;
    }
    for (auto node : selected) {
        if (node >= count)
            continue;
        int p = parent(node);
        size_t remaining = count;
        while (p >= 0 && size_t(p) < count && remaining--) {
            const bool inherited =
                membership.empty()
                    ? std::find(selected.begin(), selected.end(), uint32_t(p)) != selected.end()
                    : membership[p] != 0;
            if (inherited)
                break;
            p = parent(uint32_t(p));
        }
        if (p < 0)
            roots.push_back(node);
    }
    return roots;
}

// Every candidate is evaluated from the same press-time baseline. A
// translation must preserve the linear basis exactly, including mirrored
// and zero-scale axes that cannot round-trip through Euler angles.
struct Snapshot {
    uint32_t node{};
    glm::mat4 before{1.f};
    glm::mat4 pending{1.f};
    glm::mat3 parentLinear{1.f};
    glm::mat3 inverseParent{1.f};
    glm::quat parentRotation{1.f, 0.f, 0.f, 0.f};
    glm::vec3 pivot{};

    glm::mat4 moved(glm::vec3 worldDelta) const {
        auto after = before;
        after[3] += glm::vec4(inverseParent * worldDelta, 0.f);
        return after;
    }

    // Resolve against the live world anchor, even for rotated parents.
    // Avoid a new undo step for rounding noise on a repeated snap.
    glm::mat4 grounded(float anchorY, float height, float clearance) const {
        const float target = height + clearance;
        const float delta = target - anchorY;
        const float tolerance =
            std::max(.0005f, 2 * std::numeric_limits<float>::epsilon() * std::abs(target));
        return std::abs(delta) <= tolerance ? before : moved({0, delta, 0});
    }

    glm::mat4 rotated(glm::quat worldDelta) const {
        auto after = before;
        const auto local = glm::mat3_cast(
            glm::normalize(glm::inverse(parentRotation) * worldDelta * parentRotation));
        for (int i = 0; i < 3; ++i)
            after[i] = glm::vec4(local * glm::vec3(before[i]), 0.f);
        // Rotate the offset in world space even for a scaled parent.
        const auto offset = parentLinear * (glm::vec3(before[3]) - pivot);
        after[3] += glm::vec4(inverseParent * (worldDelta * offset - offset), 0.f);
        return after;
    }

    glm::mat4 scaled(glm::vec3 ratio) const {
        auto after = before;
        for (int i = 0; i < 3; ++i)
            after[i] *= ratio[i];
        const auto offset = glm::vec3(before[3]) - pivot;
        const auto basis = glm::mat3(before);
        // Uniform scaling is independent of basis. Axis handles follow
        // the local axes even for an off-center pivot on a rotated mesh.
        const auto change = ratio - 1.f;
        const auto delta = ratio.x == ratio.y && ratio.y == ratio.z ? change * offset
                           : std::abs(glm::determinant(basis)) > 1e-12f
                               ? basis * (change * (glm::inverse(basis) * offset))
                               : change * offset;
        after[3] += glm::vec4(delta, 0.f);
        return after;
    }
};

// A center hit has no initial radial distance. Use a signed screen delta
// so a press is neutral and the user can shrink as well as enlarge.
inline float UniformScale(float dx, float dy, float snap) {
    const float ratio = std::exp2(std::clamp((dx - dy) / 96.f, -5.f, 6.f));
    if (ratio == 1.f)
        return 1.f;
    return std::clamp(snap > 0.f ? std::round(ratio / snap) * snap : ratio, .05f, 50.f);
}

} // namespace editor::gizmo
