// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Particles/motion_asset.h>
#include <Engine/Particles/source_graph.h>
namespace tour::motion {
inline constexpr auto origin = "particle.source.anchor";
struct EffectDocument {
    Graph graph;
    std::map<uint32_t, glm::vec2> layout;
};
// The editor and cooker accept the same grammar. Parsing into a temporary
// keeps the last good revision intact if a hot reload is incomplete.
bool validAttributes(const std::string& type, const Attributes& a);
bool parseEffect(std::string_view key, std::string_view bytes, EffectDocument&, std::string& error);
std::string serialize(const EffectDocument&);
} // namespace tour::motion
