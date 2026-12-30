// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Particles/motion_program.h>

namespace tour {
struct PackedSkinInfluences;
}
namespace tour::motion {
// Fixed simulation mesh, independent of render LOD. Feed a palette sampled
// at the simulation tick (BuildSkinPalette) and reuse the output storage.
// Position order must match the bind mesh used to build the area table.
bool skinSurface(std::span<const glm::vec3> bind,
                 std::span<const PackedSkinInfluences> influences,
                 std::span<const glm::mat4> palette,
                 std::span<glm::vec4> positions);
inline constexpr std::string_view skinnedPanel = "surface.skinned";
inline constexpr uint32_t panelVertices = 6;
bool skinPanel(uint32_t tick, std::span<glm::vec4> positions);

struct alignas(16) PieceVertex {
    glm::vec4 position{}, normal{};
};
static_assert(sizeof(PieceVertex) == 32);
struct alignas(16) Shard {
    glm::vec4 top{}, bottom{}; // shared undeformed corner UVs, left to right
    glm::vec4 pivotSpeed{};    // pivot UV and launch speed in UV/s
    glm::vec4 spin{};          // radians/s
};
static_assert(sizeof(Shard) == 64 && offsetof(Shard, pivotSpeed) == 32);
std::vector<Shard> fracture(uint32_t count, uint32_t seed);
// The same immutable data is consumed by editor preview and playback.
// A custom provider may supply a different mesh or simulation surface.
struct Binding {
    Plan plan;
    std::vector<Target> targets;
    Surface source;
    std::vector<Shard> shards;
    std::vector<PieceVertex> vertices;
    std::vector<uint32_t> indices;
    glm::vec4 color{0.78f, 0.31f, 0.15f, 0};
    float size = 1;
    std::string validate() const;
};
Binding builtInBinding(const Plan&);
glm::mat4 panelPose(uint32_t tick);
} // namespace tour::motion
