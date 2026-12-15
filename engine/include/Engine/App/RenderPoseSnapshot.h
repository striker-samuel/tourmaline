// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Scene/scene.h>
#include <glm/gtc/quaternion.hpp>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <unordered_set>
#include <vector>

namespace engine {

// Immutable, CPU-owned pose values. No world/arena pointers and no time policy.
// Capture the application's chosen node set (including joint nodes on a page).
// The application maps that set onto an independently owned presentation
// hierarchy and chooses when to publish. Scene topology and assets stay owned
// by the host; this is deliberately a pose snapshot, not a cloned World.
class RenderPoseSnapshot {
    struct Pose {
        glm::dmat4 matrix{1.0};
        glm::dvec3 translation{0.0};
        glm::dquat rotation{1.0, 0.0, 0.0, 0.0};
        glm::dvec3 scale{1.0};
    };

    static bool Decode(const glm::dmat4& m, Pose& p) {
        for (int c = 0; c < 4; ++c)
            for (int r = 0; r < 4; ++r)
                if (!std::isfinite(m[c][r]))
                    return false;
        if (std::abs(m[0][3]) > 1e-9 || std::abs(m[1][3]) > 1e-9 ||
            std::abs(m[2][3]) > 1e-9 || std::abs(m[3][3] - 1.0) > 1e-9)
            return false;
        p.matrix = m;
        p.translation = glm::dvec3(m[3]);
        glm::dmat3 basis(m);
        for (int c = 0; c < 3; ++c) {
            p.scale[c] = glm::length(basis[c]);
            if (p.scale[c] <= 1e-12)
                return false;
            basis[c] /= p.scale[c];
        }
        if (std::abs(glm::dot(basis[0], basis[1])) > 1e-5 ||
            std::abs(glm::dot(basis[0], basis[2])) > 1e-5 ||
            std::abs(glm::dot(basis[1], basis[2])) > 1e-5)
            return false; // shear is not a TRS interpolation
        if (glm::determinant(basis) < 0.0) {
            basis[0] = -basis[0];
            p.scale.x = -p.scale.x;
        }
        p.rotation = glm::normalize(glm::quat_cast(basis));
        return true;
    }

  public:
    [[nodiscard]] static std::optional<RenderPoseSnapshot> Capture(
        const ::tour::transformhierarchy::TransformHierarchy& source, std::span<const ::tour::transformhierarchy::NodeHandle> nodes,
        uint64_t tick) {
        RenderPoseSnapshot result;
        result.tick_ = tick;
        result.nodes_.reserve(nodes.size());
        result.poses_.reserve(nodes.size());
        std::unordered_set<::tour::transformhierarchy::NodeHandle> unique;
        for (::tour::transformhierarchy::NodeHandle handle : nodes) {
            if (!::tour::transformhierarchy::NodeHandleValid(source, handle) || !unique.insert(handle).second)
                return std::nullopt;
            const auto slot = ::tour::transformhierarchy::NodeHandleSlot(handle);
            glm::dmat4 m(source.localTransform[slot]);
            // Preserve authoritative double precision, unless a legacy
            // direct float write has not yet been synchronized.
            if (slot < source.localTransformDouble.size() &&
                slot < source.localTransformFloatShadow.size() &&
                source.localTransform[slot] == source.localTransformFloatShadow[slot])
                m = source.localTransformDouble[slot];
            Pose pose;
            if (!Decode(m, pose))
                return std::nullopt;
            result.nodes_.push_back(handle);
            result.poses_.push_back(pose);
        }
        return result;
    }

    [[nodiscard]] uint64_t Tick() const { return tick_; }
    [[nodiscard]] std::span<const ::tour::transformhierarchy::NodeHandle> Nodes() const { return nodes_; }

    // Explicit, journal-producing publish to the presentation hierarchy.
    // Target handles are supplied by the app in the same logical order.
    // The source simulation hierarchy is not touched. Reparenting, births,
    // deaths and topology reconciliation are application responsibilities.
    [[nodiscard]] static bool PublishInterpolated(
        ::tour::transformhierarchy::TransformHierarchy& target, std::span<const ::tour::transformhierarchy::NodeHandle> targetNodes,
        const RenderPoseSnapshot& previous, const RenderPoseSnapshot& current,
        double alpha) {
        if (!std::isfinite(alpha) || alpha < 0.0 || alpha > 1.0 ||
            previous.nodes_ != current.nodes_ ||
            targetNodes.size() != current.poses_.size())
            return false;
        std::unordered_set<::tour::transformhierarchy::NodeHandle> unique;
        for (::tour::transformhierarchy::NodeHandle h : targetNodes)
            if (!::tour::transformhierarchy::NodeHandleValid(target, h) || !unique.insert(h).second)
                return false;
        // Build all values before publishing; bad input is rejected before
        // any target node is written.
        std::vector<glm::dmat4> matrices;
        matrices.reserve(targetNodes.size());
        for (size_t i = 0; i < targetNodes.size(); ++i) {
            const Pose& a = previous.poses_[i];
            const Pose& b = current.poses_[i];
            if (alpha == 0.0) { matrices.push_back(a.matrix); continue; }
            if (alpha == 1.0) { matrices.push_back(b.matrix); continue; }
            const glm::dvec3 scale = glm::mix(a.scale, b.scale, alpha);
            if (std::abs(scale.x) <= 1e-12 || std::abs(scale.y) <= 1e-12 ||
                std::abs(scale.z) <= 1e-12)
                return false;
            glm::dmat4 m = glm::mat4_cast(glm::normalize(glm::slerp(a.rotation, b.rotation, alpha)));
            for (int c = 0; c < 3; ++c)
                m[c] *= scale[c];
            m[3] = glm::dvec4(glm::mix(a.translation, b.translation, alpha), 1.0);
            matrices.push_back(m);
        }
        for (size_t i = 0; i < targetNodes.size(); ++i)
            if (!tour::transformhierarchy::SetLocalTransform(target, targetNodes[i], matrices[i]))
                return false;
        ::tour::transformhierarchy::recalculateGlobalTransforms(target);
        return true;
    }

  private:
    uint64_t tick_ = 0;
    std::vector<::tour::transformhierarchy::NodeHandle> nodes_;
    std::vector<Pose> poses_;
};

} // namespace engine
