// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Particles/motion_asset.h>
#include <Engine/Particles/source_graph.h>
#include <memory>
#include <optional>

namespace tour {
class ContentRegistry;
namespace motion {
// Cooked sources carry only providers and intersected ranges. The editor
// topology, coordinates, operator names and graph walk stay out of playback.
struct Input {
    std::string type;
    int32_t selector{};
    float low{}, high{};
};
struct Sink {
    uint32_t id{};
    Attributes attributes;
    std::vector<Input> inputs;
    std::shared_ptr<const Binding> binding;
};
struct EffectPlan {
    uint64_t revision{};
    std::vector<Sink> sinks;
};
using ResolveBinding = std::function<bool(const Plan&, Binding&, std::string&)>;
bool compileEffect(std::string_view key,
                   std::string_view text,
                   EffectPlan&,
                   std::string& error,
                   const ResolveBinding& resolver = {});
bool cookEffect(std::string_view key,
                std::string_view text,
                std::vector<uint8_t>&,
                std::string& error,
                const ResolveBinding& resolver = {});
bool decodeEffect(std::span<const uint8_t>, EffectPlan&, std::string& error);
bool loadEffect(ContentRegistry&, uint64_t id, EffectPlan&, std::string& error);
struct Override {
    uint32_t sink{};
    std::optional<float> rate;
    std::optional<glm::vec3> tint;
    std::shared_ptr<const Binding> binding;
};
struct Activation {
    Result rows;
    std::map<uint32_t, std::shared_ptr<const Binding>> bursts;
};
// Sources supplied by the world are already in world space. Bind the
// instance origin once, before simulation. Overrides never mutate the asset.
Activation bindEffect(const EffectPlan&,
                      glm::vec3 originPosition,
                      const SourceProvider& provider = {},
                      std::span<const Override> overrides = {},
                      uint32_t capacity = 16);
} // namespace motion
} // namespace tour
