// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <Engine/App/world.h>
#include <Engine/Renderer/mesh.h>

namespace tour {

// A plant can surround the eye while most of its leaves are still
// visible. Match the per-fragment GPU Scene fade on direct draws.
// Only consult the material on the otherwise fully hidden path.
inline DitherCloseupState CloseupDrawState(const World& world,
                                           NodeId node,
                                           uint32_t material,
                                           const glm::vec3& eye) {
    const auto state = DitherCloseupStateFor(world.m_hierarchy, int(node), eye);
    if (state == DitherCloseupState::Hidden) {
        const auto* mat = world.GetMaterial(material);
        if (mat && mat->isCutout() && mat->values.ambient.w > 0.0f)
            return DitherCloseupState::Fade;
    }
    return state;
}

} // namespace tour
