// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/WorldPartition/EcotopeTable.h>
#include <array>
#include <cstdint>

namespace editor::ecotope {
// One entry per source tile in the live preview. Compare the edit serial
// independently of the palette. The first Meadow dab has serial 1 and
// row value (0,0), which used to cancel each other in the packed hash.
struct MaskRevision {
    uint64_t serial{};
    uint32_t layout{}, used{};
    std::array<uint16_t, tour::worldchannels::EcotopeTable::Capacity> rows{};
    bool operator==(const MaskRevision&) const = default;
};
} // namespace editor::ecotope
