// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <cstddef>
#include <string_view>

namespace editor::coverage {

// SpatialVolume names already opt transform nodes into the editor box gizmo.
inline constexpr std::string_view Prefix = "SpatialVolume_DDGI_";

// Positive-volume overlap with a half-open world box. An exact shared face
// is already covered by the final probe plane of the preceding page.
template <class Keys>
const char* AddBox(Keys& pages, std::array<double, 3> low, std::array<double, 3> high,
                   double side, uint32_t cascade, size_t limit) {
    std::array<int64_t, 3> begin{}, end{};
    uint64_t count = 1;
    for (size_t i = 0; i < 3; ++i) {
        const double a = std::floor(low[i] / side);
        const double b = std::ceil(high[i] / side);
        if (!(low[i] < high[i]) || !std::isfinite(a) || !std::isfinite(b) ||
            a < INT32_MIN || b > double(INT32_MAX) + 1 || b <= a)
            return "invalid_volume";
        begin[i] = int64_t(a);
        end[i] = int64_t(b);
        const auto span = uint64_t(end[i] - begin[i]);
        if (span > limit / count)
            return "over_budget";
        count *= span;
    }
    for (auto z = begin[2]; z < end[2]; ++z)
        for (auto y = begin[1]; y < end[1]; ++y)
            for (auto x = begin[0]; x < end[0]; ++x) {
                pages.insert({int32_t(x), int32_t(y), int32_t(z), cascade});
                if (pages.size() > limit)
                    return "over_budget";
            }
    return nullptr;
}

} // namespace editor::coverage
