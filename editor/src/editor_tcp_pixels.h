// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include "editor_tcp.h"
#include <algorithm>
#include <cmath>
#include <span>

namespace editor::tcp {
// Project to the same primary-view input coordinates used by ray and
// stroke. MouseRay divides the local cursor by the integer viewport
// extent, even on a fractional dock rectangle. Invert that mapping here.
inline bool projectPoint(ProjectionInfo& out,
                         std::array<double, 4> clip,
                         float width,
                         float height) {
    using Clip = ProjectionInfo::Clip;
    const auto [x, y, z, w] = clip;
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(w) ||
        !std::isfinite(width) || !std::isfinite(height) || width < 1 || height < 1)
        return false;
    if (w <= 0)
        out.clip = Clip::Behind;
    else if (z > w)
        out.clip = Clip::TooClose;
    else if (z < 0)
        out.clip = Clip::TooFar;
    else if (x < -w || x >= w || y < -w || y >= w)
        out.clip = Clip::Outside;
    else {
        const auto cursor = [w](double axis, float span) {
            const double uv = .5 * (axis / w + 1.);
            return std::min(float(uv * std::floor(span) / span), std::nextafter(1.f, 0.f));
        };
        out.clip = Clip::Inside;
        out.u = cursor(x, width);
        out.v = cursor(y, height);
        out.depth = float(z / w);
    }
    return true;
}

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
    // FNV-1a over row-major RGB bytes, independent of the surface format
    // and of alpha. Rearranged pixels can have identical min/mean/max.
    uint64_t hash = 14695981039346656037ull;
    for (size_t j = 0; j < bytes.size(); j += 4) {
        hash = (hash ^ bytes[j + (bgra ? 2 : 0)]) * 1099511628211ull;
        hash = (hash ^ bytes[j + 1]) * 1099511628211ull;
        hash = (hash ^ bytes[j + (bgra ? 0 : 2)]) * 1099511628211ull;
        for (size_t c = 0; c < 3; ++c) {
            const uint32_t value = bytes[j + c];
            sum[c] += value;
            low[c] = std::min(low[c], value);
            high[c] = std::max(high[c], value);
        }
    }
    out.rgbHash = hash;
    for (size_t i = 0; i < 3; ++i) {
        const size_t c = bgra ? 2 - i : i;
        out.minimum[i] = float(low[c]);
        out.maximum[i] = float(high[c]);
        out.mean[i] = float(double(sum[c]) / double(count));
    }
    return true;
}
} // namespace editor::tcp
