// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <span>

namespace tour::exposure {

// Translate the histogram by whole bins so the boundaries around middle
// grey stay fixed. Bright snow can reach 15,000 cd/m², well past 2^12.
// Retain the former top bin as the ceiling for the middle-grey reading.
inline constexpr unsigned HighlightBins = 11;

inline float HighlightBias(std::span<const uint32_t> histogram,
                           uint32_t total,
                           float minLog,
                           float maxLog,
                           float metered,
                           float greyKey,
                           float evBias,
                           float highlightKey) {
    if (highlightKey <= 0.f || !total || histogram.size() <= HighlightBins + 1 ||
        !(metered > 0.f && greyKey > 0.f && maxLog > minLog))
        return evBias;

    // Integrate log luminance from p70 to p95. Fractional end bins keep
    // the reading continuous as a ridge moves across the frame. Ignore
    // the brightest 5% so a small sun disc or specular glint cannot drive it.
    const float begin = .70f * total;
    const float end = .95f * total;
    float moment = 0.f, count = 0.f;
    for (std::size_t i = 0; i < histogram.size() && count < end; ++i) {
        const float next = count + histogram[i];
        const float weight = std::max(0.f, std::min(next, end) - std::max(count, begin));
        moment += weight * (static_cast<float>(i) + .5f);
        count = next;
    }
    const float step = (maxLog - minLog) / static_cast<float>(histogram.size() - 1);
    const float upperLog = minLog + step * moment / (end - begin);
    const float ceilingLog = maxLog - (HighlightBins - .5f) * step;
    const float bodyLog = std::log2(metered);
    // Keep the existing adaptation, EV clamps and UI target in agreement.
    // The limit is a display exposure target for broad highlights.
    return std::min(evBias + std::max(0.f, bodyLog - ceilingLog),
                    std::log2(highlightKey) - std::log2(greyKey) + bodyLog - upperLog);
}

} // namespace tour::exposure
