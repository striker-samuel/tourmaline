// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include <Engine/GI/light_cookie_bake.h>
#include <algorithm>
#include <cmath>

namespace tour {
bool ResolveSpotCookie(std::span<const float> depth,
                       uint32_t resolution,
                       float nearPlane,
                       float distance,
                       float softnessPixels,
                       std::vector<uint8_t>& rgba,
                       std::string& err) {
    rgba.clear();
    err.clear();
    if (!resolution || resolution > 4096 || depth.size() != size_t(resolution) * resolution ||
        !(nearPlane > 0 && distance > nearPlane && std::isfinite(distance)) ||
        !(softnessPixels >= 0 && softnessPixels <= 32)) {
        err = "Invalid cookie depth or filter parameters";
        return false;
    }
    if (std::any_of(depth.begin(), depth.end(), [](float z) { return !(z >= 0 && z <= 1); })) {
        err = "Invalid cookie depth sample";
        return false;
    }
    // With no filter a direct comparison is exact. Avoid allocating moments
    // and avoid a variance tolerance at the receiver plane.
    if (softnessPixels == 0) {
        rgba.resize(depth.size() * 4, 255);
        const float receiver = nearPlane / distance;
        for (size_t i = 0; i < depth.size(); ++i)
            if (depth[i] > receiver)
                rgba[4 * i] = rgba[4 * i + 1] = rgba[4 * i + 2] = 0;
        return true;
    }
    // Linearize before warping. Rescale the positive exponential to [0,1]
    // and negate the negative warp for increasing Z.
    // These affine changes leave the one-sided variance bounds unchanged.
    constexpr float exponent = 10.0f;
    const float farNegative = -std::exp(-exponent);
    std::vector<glm::vec4> moments(depth.size());
    for (size_t i = 0; i < depth.size(); ++i) {
        const float z = depth[i] > 0 ? std::min(nearPlane / depth[i] / distance, 1.f) : 1.f;
        const float p = std::exp(exponent * (z - 1.f));
        const float n = -std::exp(-exponent * z);
        moments[i] = {p, p * p, n, n * n};
    }

    // Separable Gaussian on moments, before the nonlinear visibility test.
    const int size = int(resolution);
    const int radius = int(std::ceil(softnessPixels));
    {
        std::vector<glm::vec4> scratch(depth.size());
        std::vector<float> weights(radius + 1);
        float sum = 0;
        for (int k = 0; k <= radius; ++k) {
            const float x = 2.5f * k / softnessPixels;
            weights[k] = std::exp(-0.5f * x * x);
            sum += weights[k] * (k ? 2 : 1);
        }
        for (float& w : weights)
            w /= sum;
        for (int pass = 0; pass < 2; ++pass) {
            // Transpose on write so both convolutions read contiguous rows.
            for (int y = 0; y < size; ++y) {
                const auto* row = moments.data() + y * size;
                for (int x = 0; x < size; ++x) {
                    glm::vec4 m = row[x] * weights[0];
                    for (int k = 1; k <= radius; ++k)
                        m +=
                            weights[k] * (row[std::max(0, x - k)] + row[std::min(size - 1, x + k)]);
                    scratch[x * size + y] = m;
                }
            }
            moments.swap(scratch);
        }
    }
    auto visibility = [](float mean, float second, float receiver) {
        const float delta = receiver - mean;
        if (delta <= 0)
            return 1.f;
        const float variance = std::max(0.f, second - mean * mean);
        return variance / (variance + delta * delta);
    };
    rgba.resize(depth.size() * 4);
    for (size_t i = 0; i < depth.size(); ++i) {
        const auto m = moments[i];
        // Clear regions must stay white even with filter roundoff.
        const float v = m.x >= 0.99999f ? 1.f
                                        : std::min(visibility(m.x, m.y, 1.f),
                                                   visibility(m.z, m.w, farNegative));
        const auto value = uint8_t(std::round(v * 255.f));
        rgba[i * 4] = rgba[i * 4 + 1] = rgba[i * 4 + 2] = value;
        rgba[i * 4 + 3] = 255;
    }
    return true;
}
} // namespace tour
