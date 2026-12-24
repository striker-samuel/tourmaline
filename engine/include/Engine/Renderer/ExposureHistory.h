// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <array>
#include <cstddef>

namespace tour {

// Each histogram belongs to one flight slot. A shared download ticket can
// outlive a debug view switch, so its layout and sample validity are separate.
template <std::size_t Flights> struct ExposureHistory {
    std::array<bool, Flights> recorded{};
    bool pendingValid = false;
    float elapsed = 0.f;

    void BeginFrame(bool metering, float seconds) {
        if (!metering) {
            *this = {};
            return;
        }
        // Polls are several frames apart. Count only live metering time.
        elapsed = std::min(elapsed + seconds, .25f);
    }

    bool BeginDownload(std::size_t slot) {
        pendingValid = slot < Flights && recorded[slot];
        return pendingValid;
    }

    float TakeElapsed() {
        const float dt = elapsed;
        elapsed = 0.f;
        return dt;
    }
};

} // namespace tour
