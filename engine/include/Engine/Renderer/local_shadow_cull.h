// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/App/world.h>
#include <Engine/Renderer/renderview.h>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace tour {

inline bool IsLocalShadowView(const smvk::RenderView* view) {
    return view && (view->m_renderViewFlags &
                    (smvk::RenderViewFlagBit_SpotShadow | smvk::RenderViewFlagBit_PointShadow));
}

// A source scene can have hundreds of thousands of editable (non-static)
// nodes. Prepare the lamp broad phase once, before recording. Keep only
// draw ordinals, never mesh pointers, LOD choices or close-up fade state.
class LocalShadowCandidates {
    struct Key {
        const World* world{};
        uint64_t topology{}, transforms{}, geometry{};
        uint32_t first{}, end{};
        bool operator==(const Key&) const = default;
    } key_;
    struct Slot {
        glm::vec4 planes[6]{};
        std::vector<uint32_t> draws;
        bool valid{};
    };
    std::vector<Slot> slots_;
    std::vector<glm::vec4> spheres_;
    // Reverse adjacency. One transform can drive several material draws.
    static constexpr uint32_t none = UINT32_MAX;
    std::vector<uint32_t> firstDraw_, nextDraw_;

    static Key keyFor(const World& world) {
        const auto [first, end] = world.ShadowCasterRange();
        return {&world,
                world.gpuSceneTopologyRevision,
                world.m_hierarchy.globalTransformRevision,
                world.meshBoundsRevision,
                first,
                end};
    }

    static glm::vec4 sphere(const World& world, const World::RenderItem& item) {
        // Unknown bounds pass through. Include deferred levels so streaming
        // and camera-driven LOD changes do not require new candidate lists.
        const glm::vec4 unknown(0.f, 0.f, 0.f, -1.f);
        if (item.node >= world.m_hierarchy.globalTransform.size())
            return unknown;
        const auto& model = world.m_hierarchy.globalTransform[item.node];
        glm::vec4 result = unknown;
        const auto include = [&](glm::vec3 lo, glm::vec3 hi) {
            glm::vec3 center;
            float radius;
            smvk::MeshBoundsToWorld(model, lo, hi, center, radius);
            if (!(radius >= 0.f) || !std::isfinite(glm::dot(center, center)))
                return false;
            if (result.w < 0.f)
                result = glm::vec4(center, radius);
            else
                result.w = std::max(result.w, glm::distance(center, glm::vec3(result)) + radius);
            return true;
        };
        if (item.mesh < world.lodChains.size() && !world.lodChains[item.mesh].levels.empty()) {
            for (const auto& level : world.lodChains[item.mesh].levels)
                if (!level.boundsKnown || !include(level.boundsMin, level.boundsMax))
                    return unknown;
        } else {
            const auto* mesh = world.GetMesh(item.mesh);
            if (!mesh || !include(mesh->geometry.aabbMin, mesh->geometry.aabbMax))
                return unknown;
        }
        // Cover rounding at grazing planes with large world coordinates.
        result.w += 8.f * std::numeric_limits<float>::epsilon() *
                    (glm::length(glm::vec3(result)) + result.w + 1.f);
        return result;
    }

  public:
    // Observe the journal before GPU scene synchronization drains it. Only
    // reuse slots when the journal accounts for every revision since prepare.
    // Repeated writes to the same node are coalesced, so a mismatch takes
    // the conservative full rebuild on the next prepare.
    bool refreshTransforms(const World& world) {
        const auto& scene = world.m_hierarchy;
        const auto& dirty = scene.gpuSceneGlobalChanges;
        if (key_.world != &world || scene.skipGpuSceneChangeJournal || dirty.empty() ||
            dirty.size() > 64 || scene.globalTransformRevision - key_.transforms != dirty.size())
            return false;
        auto next = keyFor(world);
        next.transforms = key_.transforms;
        if (key_ != next || firstDraw_.size() != scene.globalTransform.size())
            return false;

        for (auto node : dirty) {
            if (node >= firstDraw_.size())
                continue;
            for (auto row = firstDraw_[node]; row != none; row = nextDraw_[row - key_.first]) {
                auto& s = spheres_[row - key_.first];
                s = sphere(world, world.drawItems[row]);
                for (auto& slot : slots_) {
                    if (!slot.valid)
                        continue;
                    smvk::RenderView view{};
                    std::memcpy(view.m_viewPlanes, slot.planes, sizeof(slot.planes));
                    const bool visible =
                        s.w < 0 || smvk::RenderViewIntersectsSphere(view, glm::vec3(s), s.w);
                    auto& draws = slot.draws;
                    const auto it = std::lower_bound(draws.begin(), draws.end(), row);
                    const bool present = it != draws.end() && *it == row;
                    if (visible && !present)
                        draws.insert(it, row);
                    else if (!visible && present)
                        draws.erase(it);
                }
            }
        }
        key_.transforms = scene.globalTransformRevision;
        return true;
    }

    void prepare(const World& world, uint32_t index, const smvk::RenderView& view) {
        if (!IsLocalShadowView(&view))
            return;
        const auto key = keyFor(world);
        const auto first = key.first, end = key.end;
        if (key_ != key) {
            for (auto& slot : slots_)
                slot.valid = false;
            spheres_.clear();
            spheres_.reserve(end - first);
            firstDraw_.assign(world.m_hierarchy.globalTransform.size(), none);
            nextDraw_.assign(end - first, none);
            for (uint32_t i = first; i < end; ++i) {
                const auto& item = world.drawItems[i];
                spheres_.push_back(sphere(world, item));
                if (item.node < firstDraw_.size()) {
                    nextDraw_[i - first] = firstDraw_[item.node];
                    firstDraw_[item.node] = i;
                }
            }
            key_ = key;
        }
        if (index >= slots_.size())
            slots_.resize(index + 1);
        auto& slot = slots_[index];
        if (slot.valid && std::memcmp(slot.planes, view.m_viewPlanes, sizeof(slot.planes)) == 0)
            return;
        slot.draws.clear();
        for (uint32_t i = first; i < end; ++i) {
            const auto& s = spheres_[i - first];
            if (s.w < 0 || smvk::RenderViewIntersectsSphere(view, glm::vec3(s), s.w))
                slot.draws.push_back(i);
        }
        std::memcpy(slot.planes, view.m_viewPlanes, sizeof(slot.planes));
        slot.valid = true;
    }

    const std::vector<uint32_t>* find(uint32_t index) const {
        return index < slots_.size() && slots_[index].valid ? &slots_[index].draws : nullptr;
    }
};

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
