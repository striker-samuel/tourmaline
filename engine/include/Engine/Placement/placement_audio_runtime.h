// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/Placement/placement_audio.h>
#include <Engine/Placement/placement_tile.h>
#include <span>

namespace tour {
// Borrowed only for compilation. A painted scene can span multiple adjacent
// heightfields. Spacing must run across those boundaries just as in preview.
struct AudioTileInput {
    TileID tile{};
    HeightfieldDomain terrain{};
    const EcotopeMaskData* mask = nullptr;
};
bool CompilePlacementAudio(uint64_t graph,
                           const PlacementSystem::LayerBinding& layer,
                           std::span<const AudioTileInput> tiles,
                           std::span<const PlacementAudioOutput> outputs,
                           std::vector<PlacedSound>& scene);
bool ResolvePlacementAudio(std::string_view program, std::vector<glm::vec3>& positions);
bool PackPlacementAudio(std::string_view program, std::string& packed);
std::string UnpackPlacementAudio(std::string_view packed);
} // namespace tour
