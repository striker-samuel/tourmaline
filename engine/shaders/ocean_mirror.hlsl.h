// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#ifndef TOUR_OCEAN_MIRROR
#define TOUR_OCEAN_MIRROR

// Add five percent of the original field on either side of the ocean
// reflection. Include jitter in the clip-space scale so the reconstructed
// ray stays registered at the original screen UV.
#ifdef __cplusplus
#include <glm/glm.hpp>
namespace tour {
#endif
inline float OceanMirrorScaleX() {
    return 1.0f / 1.10f;
}

inline float OceanMirrorU(float u, float scale) {
    return .5f + (u - .5f) * scale;
}

#ifdef __cplusplus
inline glm::mat4 OceanMirrorProjection(glm::mat4 projection) {
    for (int column = 0; column < 4; ++column)
        projection[column][0] *= OceanMirrorScaleX();
    return projection;
}
} // namespace tour
#endif

#endif
