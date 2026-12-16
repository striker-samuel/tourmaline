// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "../app/src/BistroDetailGrid.h"
#include <cstdio>
#include <set>
#include <tuple>

namespace {
int failures = 0;
void Check(bool ok, const char* message) {
    if (!ok) {
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", message);
    }
}
} // namespace

int main() {
    using namespace app::bistro;
    DetailGrid grid;
    using Key = std::tuple<int, int, int>;
    std::set<Key> expected;
    std::map<unsigned, Pose> active;
    unsigned next = 0;
    for (int u : {-1, 0, 1}) {
        for (unsigned j = 0; j < 16; ++j) {
            const auto p = Cell(308 * u, -110 * u, j);
            expected.emplace(p.x, p.z, p.yaw);
            if (!u || !j) {
                Check(grid.Add(p, next, u != 0), "accept tile");
                active[next++] = p;
            }
        }
    }
    const auto edge = Cell(616, -220, 2);
    expected.emplace(edge.x, edge.z, edge.yaw);
    Check(grid.Add(edge, next, false), "accept clipped edge");
    active[next++] = edge;
    Check(!grid.Add(edge, next, false), "reject duplicate");
    Check(!grid.Add({0, 0, 0}, next, true), "reject overlapping coarse group");
    Check(!grid.Add({5, 6, 2}, next, false), "reject misplaced source");
    Check(grid.Start({100, 101}), "bind");
    auto step = [&](float x, float z, float radius, unsigned count, bool changed) {
        unsigned writes = 0;
        auto move = [&](uint32_t id, Pose p, bool enabled) {
            ++writes;
            if (enabled)
                active[id] = p;
            else
                active.erase(id);
        };
        Check(grid.Update(x, z, radius, move) == changed, "change signal");
        Check(changed || !writes, "stable camera emits no transforms");
        Check(grid.Active() == count, "capacity or radius");
        std::set<Key> seen;
        for (auto [id, p] : active) {
            if (id == 0 || id == 17) {
                for (unsigned j = 0; j < 16; ++j) {
                    const auto child = Cell(p.x, p.z, j);
                    Check(seen.emplace(child.x, child.z, child.yaw).second, "coarse duplicate");
                }
            } else {
                Check(seen.emplace(p.x, p.z, p.yaw).second, "single duplicate");
            }
        }
        Check(seen == expected, "complete coverage including rotations");
    };
    step(100, 0, 0, 0, true);
    step(100, 0, 0, 0, false);
    step(100, 0, 100, 2, true);
    step(100, 0, 100, 2, false);
    step(100, 0, 0, 0, true);
    step(-308, 110, 1, 1, true);
    step(308, -110, 1, 1, true);
    step(float(edge.x), float(edge.z), 1, 1, true);
    step(float(edge.x), float(edge.z), 1, 1, false);
    step(100, 0, 10000, 2, true);
    return failures ? 1 : 0;
}
