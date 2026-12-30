// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/ImGui/canopy_inspector.h>

namespace app {
inline void DrawCanopyInspector(const tour::World& world, uint64_t revision, glm::vec2 eye) {
    static tour::ui::CanopyInspector inspector;
    inspector.draw(world.terrainSource, revision, eye, "At camera", [] {});
}
} // namespace app
