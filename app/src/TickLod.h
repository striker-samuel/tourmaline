// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <cstdint>

namespace app {
// Per-item cadence for fixed-step simulations. A stable slot staggers the
// cheaper updates. Promotion always consumes any deferred time immediately.
struct TickLod {
    bool half = false;
    bool deferred = false;

    unsigned Advance(uint32_t tick, uint32_t slot, float distanceSquared, float farDistance) {
        const float cutoff = half ? farDistance * .8f : farDistance;
        half = farDistance > 0 && distanceSquared > cutoff * cutoff;
        if (half && ((tick ^ slot) & 1u) && !deferred) {
            deferred = true;
            return 0;
        }
        const unsigned steps = deferred ? 2 : 1;
        deferred = false;
        return steps;
    }
};
} // namespace app
