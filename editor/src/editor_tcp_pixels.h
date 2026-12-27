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
inline bool pixelBounds(PixelInfo& out,
                        uint32_t width,
                        uint32_t height,
                        std::array<float, 4> rect,
                        const Action& request) {
    const auto& p = request.points;
    for (int i = 0; i < 4; ++i)
        if (!std::isfinite(rect[i]) || !(p[i] >= 0 && p[i] <= 1))
            return false;
    if (p[0] >= p[2] || p[1] >= p[3])
        return false;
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
    out.x = left;
    out.y = top;
    out.width = right - left;
    out.height = bottom - top;
    return true;
}

inline constexpr uint64_t maxPixelCount = 16u * 1024 * 1024;

// Work on the tightly packed crop. Accumulate in native channel order
// and swizzle the three results once, independent of the region size.
inline bool summarizePixels(PixelInfo& out, std::span<const uint8_t> bytes, bool bgra) {
    const auto count = uint64_t(out.width) * out.height;
    if (!count || count > maxPixelCount || bytes.size() != count * 4)
        return false;
    static_assert(maxPixelCount * 255 <= UINT32_MAX);
    std::array<uint32_t, 3> sum{}, low{255, 255, 255}, high{};
    for (size_t j = 0; j < bytes.size(); j += 4) {
        for (size_t c = 0; c < 3; ++c) {
            const uint32_t value = bytes[j + c];
            sum[c] += value;
            low[c] = std::min(low[c], value);
            high[c] = std::max(high[c], value);
        }
    }
    for (size_t i = 0; i < 3; ++i) {
        const size_t c = bgra ? 2 - i : i;
        out.minimum[i] = float(low[c]);
        out.maximum[i] = float(high[c]);
        out.mean[i] = float(double(sum[c]) / double(count));
    }
    return true;
}
} // namespace editor::tcp
