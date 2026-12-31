// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <cstdint>
#include <filesystem>
#include <string>

namespace editor {
// Workers own these values. No ImGui, world or database objects cross threads.
struct TerrainExchangeReport {
    std::string review;
    std::array<uint64_t, 5> samples{};
    size_t tiles{};
    unsigned heightWidth{}, maskWidth{};
};
struct TerrainExchange {
    std::filesystem::path script, folder;
    bool metres{}, masks{}, flipZ{}, photoshop{};
    TerrainExchangeReport run(const std::filesystem::path& source,
                              const std::filesystem::path& stage,
                              bool exporting) const;
    // The destination is a private, byte-exact terrain copy, never the active source.
    void patch(const std::filesystem::path& destination,
               const std::filesystem::path& stage,
               const TerrainExchangeReport& accepted) const;
};
} // namespace editor
