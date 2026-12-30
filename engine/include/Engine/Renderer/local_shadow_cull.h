// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/App/world.h>
#include <Engine/Renderer/renderview.h>

namespace tour {

inline bool IsLocalShadowView(const smvk::RenderView* view) {
    return view && (view->m_renderViewFlags &
                    (smvk::RenderViewFlagBit_SpotShadow | smvk::RenderViewFlagBit_PointShadow));
}

// Keep the material order and the full two-phase test. A nominally solid
// caster can move to the masked phase when the camera gets close to it.
template <typename Draw>
void VisitDirectShadowCasters(const World& world, const smvk::RenderView* view, Draw&& draw) {
    const auto [begin, end] = world.ShadowCasterRange();
    if (begin == end)
        return;
    // Only use a published tree during recording. Its static leaves include
    // every LOD. Dynamic nodes pass through to the per-mesh sphere test.
    // Use the lamp's own planes, even for casters behind the camera.
    if (IsLocalShadowView(view) && world.HasStaticBvh()) {
        const auto mask = world.StaticVisibilityMask(view->m_viewPlanes, 6);
        if (!mask.empty()) {
            std::vector<uint32_t> candidates;
            for (uint32_t i = begin; i < end; ++i) {
                const auto node = world.drawItems[i].node;
                if (node >= mask.size() || mask[node])
                    candidates.push_back(i);
            }
            for (bool masked : {false, true})
                for (uint32_t i : candidates)
                    draw(world.drawItems[i], masked);
            return;
        }
    }
    for (bool masked : {false, true})
        for (uint32_t i = begin; i < end; ++i)
            draw(world.drawItems[i], masked);
}

} // namespace tour
