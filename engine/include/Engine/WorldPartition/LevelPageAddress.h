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
// The page side is a power of two; the page math below relies on that to
// use shifts/masks instead of signed division (see SplitLevelPageAxis).
static_assert((kLevelPageSide & (kLevelPageSide - 1)) == 0);
static constexpr int kLevelPageShift = 5; // log2(kLevelPageSide)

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
//
// Implemented with an arithmetic shift and a two's-complement mask rather
// than `cell / kLevelPageSide` / `cell % kLevelPageSide`: MSVC 14.52
// miscompiles the signed division/modulo by a constant power of two under
// /O2 for negative cells (-32 / 32 folded to -2, -32 % 32 to -32), which
// silently shifted negative page boundaries. `>>` is the arithmetic (floor)
// shift on every supported toolchain, and `& (side - 1)` recovers the
// remainder in [0, side) for both signs, so the split stays exact.
constexpr LevelPageAxis SplitLevelPageAxis(int64_t cell) {
    const int64_t page = cell >> kLevelPageShift;
    const uint16_t local = static_cast<uint16_t>(cell & (kLevelPageSide - 1));
    return {page, local};
}

// Input is the root cell of a WorldTileKey. Descendant paths deliberately
// do not participate. Zero world is not a valid authored Level identity.
constexpr LevelPageAddress AddressLevelPage(uint64_t world, int64_t x, int64_t z) {
    const auto a = SplitLevelPageAxis(x);
    const auto b = SplitLevelPageAxis(z);
    return {{world, a.page, b.page}, static_cast<uint16_t>(b.local * kLevelPageSide + a.local)};
}

static_assert(AddressLevelPage(1, -1, -1) == LevelPageAddress{{1, -1, -1}, 1023});
static_assert(AddressLevelPage(1, 32, 0) == LevelPageAddress{{1, 1, 0}, 0});

} // namespace tour::authoring
