// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Authoring page address only; not a runtime residency or pak page.
// See docs/transactional_level_authoring.md.
#include <cstdint>

namespace tour::authoring {

inline constexpr int64_t kLevelPageSide = 32;
inline constexpr uint16_t kLevelPageTileCount = 1024;
static_assert(kLevelPageSide * kLevelPageSide == kLevelPageTileCount);

struct LevelPageKey {
    uint64_t world = 0;
    int64_t x = 0;
    int64_t z = 0;
    constexpr bool operator==(const LevelPageKey&) const = default;
};

struct LevelPageAddress {
    LevelPageKey page;
    uint16_t slot = 0;
    constexpr bool operator==(const LevelPageAddress&) const = default;
};

struct LevelPageAxis {
    int64_t page;
    uint16_t local;
};

// Floor division without negating INT64_MIN or multiplying coordinates.
constexpr LevelPageAxis SplitLevelPageAxis(int64_t cell) {
    int64_t page = cell / kLevelPageSide;
    int64_t local = cell % kLevelPageSide;
    if (local < 0) {
        --page;
        local += kLevelPageSide;
    }
    return {page, static_cast<uint16_t>(local)};
}

// Input is the root cell of a WorldTileKey. Descendant paths deliberately
// do not participate. Zero world is not a valid authored Level identity.
constexpr LevelPageAddress AddressLevelPage(uint64_t world, int64_t x, int64_t z) {
    const auto a = SplitLevelPageAxis(x);
    const auto b = SplitLevelPageAxis(z);
    return {{world, a.page, b.page},
            static_cast<uint16_t>(b.local * kLevelPageSide + a.local)};
}

static_assert(AddressLevelPage(1, -1, -1) == LevelPageAddress{{1, -1, -1}, 1023});
static_assert(AddressLevelPage(1, 32, 0) == LevelPageAddress{{1, 1, 0}, 0});

} // namespace tour::authoring
