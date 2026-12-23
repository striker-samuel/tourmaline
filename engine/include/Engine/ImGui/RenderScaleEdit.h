// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

namespace tour {

// Keep expensive render-target resizes out of the drag loop. Both hosts
// tick this after drawing their panels, even when the slider is hidden.
struct RenderScaleEdit {
    float preview = 1.0f;
    bool pending = false;
    bool active = false;
    double applyAt = -1.0;

    float* sliderValue(float applied) {
        if (!pending)
            preview = applied;
        return &preview;
    }

    void track(bool edited, bool isActive) {
        active = isActive;
        if (edited) {
            pending = true;
            applyAt = -1.0;
        }
    }

    void finishFrame(double now, float& applied) {
        if (active) {
            // A second grab cancels the countdown even before the thumb moves.
            active = false;
            applyAt = -1.0;
        } else if (pending) {
            if (applyAt < 0.0)
                applyAt = now + 0.2;
            if (now >= applyAt) {
                applied = preview;
                pending = false;
            }
        }
    }
};

} // namespace tour
