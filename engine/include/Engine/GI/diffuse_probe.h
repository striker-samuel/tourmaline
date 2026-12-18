// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/GI/solar_probe.h>
#include <array>
#include <glm/glm.hpp>

namespace tour::gi {

// Orthonormal real SH, Y-up world directions. Store the polynomial coefficients
// after cosine convolution and division by pi. A constant sky reproduces itself.
using DiffuseSH9 = std::array<glm::vec3, 9>;
inline std::array<float, 9> DirectionTerms(glm::vec3 n) {
    return {1,
            n.x,
            n.y,
            n.z,
            n.x * n.y,
            n.y * n.z,
            n.z * n.x,
            n.x * n.x - n.y * n.y,
            3 * n.z * n.z - 1};
}
inline glm::vec3 EvaluateSH9(const DiffuseSH9& sh, glm::vec3 n) {
    const auto basis = DirectionTerms(n);
    glm::vec3 rgb(0);
    for (size_t i = 0; i < sh.size(); ++i)
        rgb += sh[i] * basis[i];
    return glm::max(rgb, glm::vec3(0));
}

// Weights are proportional to solid angle. The squared basis normalization
// times 4*pi and the Lambert factors (1, 2/3, 1/4) fold into one multiplier.
class DiffuseProjection {
  public:
    void Add(glm::vec3 direction, glm::vec3 radiance, double weight) {
        const auto basis = DirectionTerms(direction);
        for (size_t i = 0; i < sum_.size(); ++i)
            sum_[i] += glm::dvec3(radiance) * (weight * basis[i]);
        weight_ += weight;
    }
    DiffuseSH9 Finish() const {
        constexpr double scale[9]{1, 2, 2, 2, 3.75, 3.75, 3.75, 0.9375, 0.3125};
        DiffuseSH9 out{};
        if (weight_ > 0)
            for (size_t i = 0; i < out.size(); ++i)
                out[i] = glm::vec3(sum_[i] * (scale[i] / weight_));
        return out;
    }

  private:
    std::array<glm::dvec3, 9> sum_{};
    double weight_ = 0;
};
} // namespace tour::gi
