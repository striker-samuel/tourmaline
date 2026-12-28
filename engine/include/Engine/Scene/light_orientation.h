// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <glm/glm.hpp>

namespace tour {
// KHR_lights_punctual uses local -Z. Import converts the basis at the
// hierarchy root, so a child's raw local axis is independent of the import
// mode. Translations never affect emission. The shading vector to a
// directional light is the negative of its normalized emission vector.
inline glm::vec3 PunctualAimAxis() {
    return {0.0f, 0.0f, -1.0f};
}

inline glm::vec3 PunctualEmission(const glm::mat4& world,
                                  const glm::vec3& axis = PunctualAimAxis()) {
    return glm::vec3(world * glm::vec4(axis, 0.0f));
}
} // namespace tour
