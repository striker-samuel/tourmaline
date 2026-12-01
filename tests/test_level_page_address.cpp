// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
// Standalone CPU-only contract test, no engine dependencies.
#include <Engine/WorldPartition/LevelPageAddress.h>
#include <array>
#include <cstdlib>
#include <iostream>
#include <limits>

using namespace tour::authoring;
int main() {
    int failures = 0;
    auto check = [&](bool ok, const char* message) {
        if (!ok) {
            ++failures;
            std::cerr << "FAIL " << message << '\n';
        }
    };
    constexpr int64_t lo = std::numeric_limits<int64_t>::min();
    constexpr int64_t hi = std::numeric_limits<int64_t>::max();
    struct Case { int64_t cell, page; uint16_t local; };
    const Case cases[] = {{-33,-2,31}, {-32,-1,0}, {-1,-1,31}, {0,0,0},
                          {31,0,31}, {32,1,0}, {lo,lo/32,0}, {hi,hi/32,31}};
    for (auto c : cases) {
        const auto axis = SplitLevelPageAxis(c.cell);
        check(axis.page == c.page && axis.local == c.local, "signed axis boundary");
    }
    std::array<bool, kLevelPageTileCount> seen{};
    for (int64_t z = -32; z < 0; ++z) {
        for (int64_t x = 32; x < 64; ++x) {
            const auto addr = AddressLevelPage(7, x, z);
            check(addr.page == LevelPageKey{7,1,-1}, "one page");
            if (addr.slot >= seen.size()) {
                check(false, "slot range");
                continue;
            }
            check(!seen[addr.slot], "unique slot");
            seen[addr.slot] = true;
        }
    }
    for (bool present : seen)
        check(present, "all 1024 slots covered");
    check(AddressLevelPage(7, 0, 0).page != AddressLevelPage(8, 0, 0).page,
          "world identity scopes page");
    check(AddressLevelPage(7, 31, 0).page != AddressLevelPage(7, 32, 0).page,
          "cross-page move");
    std::cout << "level_page_address failures=" << failures << '\n';
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
