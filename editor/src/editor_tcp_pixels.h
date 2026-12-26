// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_tcp.h"
#include <algorithm>
#include <cmath>
#include <span>

namespace editor::tcp {
// Bounds are relative to the primary viewport, which can occupy just a
// subrect of a shared debug target. Never include a neighboring viewport.
inline bool summarizePixels(PixelInfo& out,
                            std::span<const uint8_t> bytes,
                            bool bgra,
                            uint32_t width,
                            uint32_t height,
                            std::array<float, 4> rect,
                            const Action& request) {
    if (!width || !height || uint64_t(width) * height > bytes.size() / 4)
        return false;
    const auto& p = request.points;
    const auto edge = [&](int axis, bool upper) {
        const double start = rect[axis], size = rect[axis + 2];
        const double coord = start + size * p[axis + (upper ? 2 : 0)];
        // Round outward to include partial pixels, then clip to the view.
        const double value = upper ? std::min(std::ceil(coord), std::floor(start + size))
                                   : std::max(std::floor(coord), std::ceil(start));
        return uint32_t(std::clamp(value, 0., double(axis ? height : width)));
    };
    const auto left = edge(0, false), right = edge(0, true);
    const auto top = edge(1, false), bottom = edge(1, true);
    if (right <= left || bottom <= top)
        return false;
    out.width = right - left;
    out.height = bottom - top;
    out.minimum.fill(255);
    out.maximum.fill(0);
    std::array<uint64_t, 3> sum{};
    for (uint32_t y = top; y < bottom; ++y) {
        const auto* pixel = bytes.data() + (size_t(y) * width + left) * 4;
        for (uint32_t x = left; x < right; ++x, pixel += 4) {
            for (int i = 0; i < 3; ++i) {
                const auto v = pixel[bgra ? 2 - i : i];
                sum[i] += v;
                out.minimum[i] = std::min(out.minimum[i], float(v));
                out.maximum[i] = std::max(out.maximum[i], float(v));
            }
        }
    }
    for (int i = 0; i < 3; ++i)
        out.mean[i] = float(double(sum[i]) / (double(out.width) * out.height));
    return true;
}
} // namespace editor::tcp
