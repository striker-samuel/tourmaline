// SPDX-License-Identifier: MIT
#pragma once

#ifdef __cplusplus
#include <algorithm>
namespace tour::gi {
#endif

// A filtered direction at a window jamb can see both a close wall and
// the open room. Its mean can then exceed the receiver distance and the
// one-sided moment test alone would pass all the light. Limit the weight
// of these ambiguous taps relative to better supported neighbours.
inline float DdgiSurfaceConfidence(float mean, float secondMoment, float distance) {
#ifdef __cplusplus
    using std::clamp;
    using std::max;
#endif
    const float invMean = 1.0f / max(mean, 1e-3f);
    // Variance divided by squared mean is independent of grid spacing.
    // Begin at 40% relative standard deviation. Keep the near half of
    // the estimated clear segment and fade to the full correction at 90%.
    const float mixed = clamp((secondMoment * invMean * invMean - 1.16f) * 3.0f, 0.0f, 1.0f);
    const float reach = clamp((distance * invMean - 0.5f) * 2.5f, 0.0f, 1.0f);
    const float confidence = 1.0f - mixed * reach;
    // Keep weak support at corners. This is a ceiling on weight, so it
    // cannot increase visibility through a solid blocker.
    return max(1.0f / 256.0f, confidence * confidence * confidence);
}

#ifdef __cplusplus
} // namespace tour::gi
#endif
