// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "BistroDetailGrid.h"
#include <Engine/App/world.h>
#include <Engine/Renderer/gpu_scene_world.h>
#include <cstdio>
#include <stdexcept>

namespace app::bistro {

// Binding for the dedicated tour_grid --detail-pool workload only. The
// cooker drops names and flattens static trees. Each full source becomes a
// run of renderable nodes with identical transforms, meshes and materials.
// Retain the prototype matrices once. Only write changed slots to the
// resolved scene's transform journal, without rebuilding world topology.
class LiveDetail {
    DetailGrid grid_;
    const tour::World* world_ = nullptr;
    uint64_t revision_ = 0;
    uint32_t firstSlot_ = 0, frame_ = 0, changes_ = 0;
    struct BlockPose {
        glm::mat4 root{1.0f};
        bool dirty = false;
    };
    std::vector<BlockPose> poses_;
    std::vector<glm::mat4> prototype_;

    void Bind(tour::World& world, tour::gpu_scene::InstanceBlocks& blocks) {
        const auto& scene = world.m_hierarchy;
        using Mesh = const tour::StaticMesh*;
        std::map<Mesh, size_t> byMesh;
        for (const auto& item : world.drawItems)
            ++byMesh[world.GetMesh(item.mesh)];
        // Both repeated batches share a single page mesh each. Only the
        // individual batch owns the origin, at the glTF import's Y half turn.
        Mesh single = nullptr, coarse = nullptr;
        for (const auto& item : world.drawItems) {
            const auto* mesh = world.GetMesh(item.mesh);
            const auto& t = scene.globalTransform[item.node];
            if (t[3].x == 0 && t[3].z == 0 && t[0].x == -1 &&
                (!single || byMesh[mesh] > byMesh[single]))
                single = mesh;
        }
        for (const auto& [mesh, count] : byMesh) {
            if (mesh != single && (!coarse || count > byMesh[coarse]))
                coarse = mesh;
        }
        if (!single || !coarse || byMesh[single] < 16)
            throw std::runtime_error("Bistro live detail requires the --detail-pool primary batch");

        std::vector<std::pair<uint32_t, Mesh>> nodes;
        for (const auto& item : world.drawItems) {
            const auto& t = scene.globalTransform[item.node];
            const auto* mesh = world.GetMesh(item.mesh);
            if (!mesh || scene.hierarchy[item.node].parent != -1)
                throw std::runtime_error("Bistro live detail needs flattened static geometry");
            if (mesh == single || mesh == coarse) {
                const auto p = glm::vec3(t[3]);
                if (!std::isfinite(p.x) || !std::isfinite(p.z) || std::abs(p.x) > 1000000 ||
                    std::abs(p.z) > 1000000)
                    throw std::runtime_error("Bistro pivot outside supported range");
                const int yaw =
                    std::abs(t[0].x) > .5f ? (t[0].x < 0 ? 0 : 2) : (t[0].z > 0 ? 1 : 3);
                const Pose pose{int(std::round(-p.x)), int(std::round(-p.z)), yaw};
                if (!grid_.Add(pose, item.node, mesh == coarse))
                    throw std::runtime_error("Bistro layout does not match the live tile");
            } else {
                nodes.emplace_back(item.node, mesh);
            }
        }
        std::sort(nodes.begin(), nodes.end());
        if (nodes.empty())
            throw std::runtime_error("No Bistro detail sources");
        size_t stride = nodes.size();
        for (size_t count = 64; count > 1; --count) {
            if (nodes.size() % count)
                continue;
            const size_t period = nodes.size() / count;
            size_t i = period;
            for (; i < nodes.size(); ++i) {
                const auto [a, ma] = nodes[i % period];
                const auto [b, mb] = nodes[i];
                if (ma != mb || scene.globalTransform[a] != scene.globalTransform[b])
                    break;
            }
            if (i == nodes.size()) {
                stride = period;
                break;
            }
        }
        firstSlot_ = uint32_t(scene.hierarchy.size());
        std::vector<uint32_t> slots;
        for (const auto& [id, mesh] : nodes) {
            if (blocks.empty() || blocks.back().size() == stride) {
                slots.push_back(firstSlot_ + uint32_t(slots.size()));
                blocks.emplace_back().reserve(stride);
            }
            blocks.back().push_back(id);
            if (prototype_.size() < stride)
                prototype_.push_back(scene.globalTransform[id]);
        }
        poses_.resize(slots.size());
        std::fprintf(stderr,
                     "[Bistro] slots=%zu meshes/slot=%zu singles=%zu coarse=%zu\n",
                     slots.size(),
                     stride,
                     byMesh[single],
                     byMesh[coarse]);
        if (!grid_.Start(slots))
            throw std::runtime_error("Bistro live detail requires a pooled, grouped cook");
        world_ = &world;
        revision_ = world.gpuSceneTopologyRevision;
    }

  public:
    bool operator()(tour::World& world,
                    glm::vec3 eye,
                    float radius,
                    tour::gpu_scene::InstanceBlocks& blocks) {
        if (!world_)
            Bind(world, blocks);
        if (world_ != &world || revision_ != world.gpuSceneTopologyRevision)
            throw std::runtime_error("Bistro live detail requires a fixed scene topology");
        auto& scene = world.m_hierarchy;
        auto write = [&](uint32_t node, const glm::mat4& t) {
            if (scene.localTransform[node] != t) {
                scene.localTransform[node] = t;
                tour::markAsChanged(scene, int(node));
            }
        };
        auto move = [&](uint32_t node, Pose p, bool enabled) {
            glm::mat4 t(1.0f);
            if (enabled) {
                // Both glTF batches are imported under a half turn. The
                // prototype already includes that rotation in its matrices.
                const int yaw = (p.yaw + (node < firstSlot_ ? 2 : 0)) % 4;
                constexpr int c[] = {1, 0, -1, 0};
                constexpr int s[] = {0, 1, 0, -1};
                t[0] = glm::vec4(c[yaw], 0, -s[yaw], 0);
                t[2] = glm::vec4(s[yaw], 0, c[yaw], 0);
                t[3] = glm::vec4(-p.x, 0, -p.z, 1);
            } else {
                t[0] = t[1] = t[2] = glm::vec4(0);
            }
            if (node < firstSlot_) {
                write(node, t);
            } else {
                poses_[node - firstSlot_] = {t, true};
            }
        };
        const bool changed = grid_.Update(-eye.x, -eye.z, radius, move);
        // A release and reassignment can occur together. Expand only the
        // final shared pose, keeping CPU shadows and fallback draws in sync.
        for (size_t slot = 0; slot < poses_.size(); ++slot) {
            auto& pose = poses_[slot];
            if (!pose.dirty)
                continue;
            for (size_t i = 0; i < prototype_.size(); ++i)
                write(blocks[slot][i], pose.root * prototype_[i]);
            pose.dirty = false;
        }
        changes_ += changed;
        if (frame_ % 60 == 0)
            std::fprintf(stderr,
                         "[Bistro] frame=%u eye=%.1f,%.1f,%.1f radius=%g active=%u changes=%u\n",
                         frame_,
                         eye.x,
                         eye.y,
                         eye.z,
                         radius,
                         grid_.Active(),
                         changes_);
        ++frame_;
        return changed;
    }
};

} // namespace app::bistro
