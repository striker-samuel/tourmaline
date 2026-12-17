// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>

namespace tour {

// One future shot per view. A replacement cancels outstanding work. Only the
// matrix survives a frame, never scene pointers or recycled bindless slots.
struct TextureWarmup {
    glm::mat4 viewProjection{1.0f};
    float budgetMs = 0;
    uint32_t framesLeft = 0;

    bool Start(const glm::mat4& vp, float milliseconds, uint32_t frames) noexcept {
        if (!(milliseconds > 0) || !std::isfinite(milliseconds) || !frames)
            return false;
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r)
                if (!std::isfinite(vp[c][r]))
                    return false;
        if (glm::transpose(vp)[3] == glm::vec4(0))
            return false;
        viewProjection = vp;
        budgetMs = milliseconds;
        framesLeft = frames;
        return true;
    }

    // Clip the transformed mesh bounds against Vulkan's six homogeneous
    // frustum planes. This works for reversed Z, off-axis and orthographic
    // shots. A box straddling the eye gets conservative full-view coverage.
    float Coverage(const glm::mat4& model,
                   glm::vec3 lo,
                   glm::vec3 hi,
                   uint32_t width,
                   uint32_t height) const noexcept {
        const auto m = viewProjection * model;
        glm::vec2 mn(1), mx(-1);
        unsigned outside = 63;
        bool crossesEye = false;
        for (unsigned i = 0; i < 8; ++i) {
            const glm::vec4 v =
                m * glm::vec4(i & 1 ? hi.x : lo.x, i & 2 ? hi.y : lo.y, i & 4 ? hi.z : lo.z, 1);
            outside &= (v.x < -v.w ? 1u : 0u) | (v.x > v.w ? 2u : 0u) | (v.y < -v.w ? 4u : 0u) |
                       (v.y > v.w ? 8u : 0u) | (v.z < 0 ? 16u : 0u) | (v.z > v.w ? 32u : 0u);
            if (v.w <= 1e-6f) {
                crossesEye = true;
                continue;
            }
            const glm::vec2 ndc = glm::vec2(v) / v.w;
            mn = glm::min(mn, ndc);
            mx = glm::max(mx, ndc);
        }
        if (outside)
            return 0;
        if (crossesEye)
            return float(std::max(width, height));
        const auto span = (glm::min(mx, glm::vec2(1)) - glm::max(mn, glm::vec2(-1))) * 0.5f;
        return std::max(span.x * width, span.y * height);
    }
};

} // namespace tour
