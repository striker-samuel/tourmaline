// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_brush_presets.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cmath>
#include <limits>
#include <sstream>

int main() {
    using namespace editor::brush;
    Preset original;
    original.kind = Kind::Scatter;
    original.name = "Sparse Rocks";
    original.radius = 7.0f;
    original.strength = 0.25f;
    original.spacing = 0.3f;
    original.density = 0.4f;
    original.minScale = 0.6f;
    original.maxScale = 2.0f;
    original.minDistance = 3.0f;
    std::stringstream text;
    Write(text, original);
    Preset parsed;
    assert(Read(text, parsed));
    assert(parsed.kind == Kind::Scatter);
    assert(parsed.name == original.name);
    assert(std::fabs(parsed.radius - 7.0f) < 1e-5f);
    assert(std::fabs(parsed.minDistance - 3.0f) < 1e-5f);
    assert(std::fabs(parsed.density - 0.4f) < 1e-5f);
    // Invalid assets must not partially apply settings.
    Preset unchanged;
    unchanged.name = "untouched";
    std::stringstream invalid("version=2\nkind=scatter\nname=invalid\n");
    assert(!Read(invalid, unchanged));
    assert(unchanged.name == "untouched");
    std::stringstream unknown("version=1\nkind=terrain\nnmae=typo\n");
    assert(!Read(unknown, unchanged));
    std::stringstream outOfRange("version=1\nkind=terrain\nradius=-1\n");
    assert(!Read(outOfRange, unchanged));
    std::stringstream nan("version=1\nkind=terrain\nstrength=nan\n");
    assert(!Read(nan, unchanged));
    Preset terrain;
    terrain.kind = Kind::Terrain;
    terrain.name = "Detail Sculpt";
    terrain.operation = 3;
    std::stringstream terrainText;
    Write(terrainText, terrain);
    Preset terrainRead;
    assert(Read(terrainText, terrainRead));
    assert(terrainRead.operation == 3);
    terrain.operation = 4;
    terrain.tip.alpha = std::make_shared<tour::brush::Alpha>();
    terrain.tip.teeth = 11;
    terrain.tip.follow = false;
    std::stringstream rake;
    Write(rake, terrain);
    assert(Read(rake, terrainRead) && terrainRead.operation == 4 && terrainRead.tip.alpha &&
           terrainRead.tip.teeth == 11 && !terrainRead.tip.follow);
    for (const char* bad : {"0 0 .5 0 1 -", "0 5 0 0 1 -", "0 5 .5 0 1 =", "0 5 .5 0 1 aabb"}) {
        std::stringstream invalid;
        invalid << "version=1\nkind=terrain\ntip=" << bad << "\n";
        assert(!Read(invalid, terrainRead) && terrainRead.tip.teeth == 11);
    }
    Preset eco;
    eco.kind = Kind::WorldChannels;
    eco.name = "Mixed grass";
    eco.channels.meadow = .2f;
    eco.channels.density = .45f;
    eco.channels.densityTarget = .65f;
    eco.channels.heath = 0.25f;
    eco.channels.wetland = 0.55f;
    eco.channels.first = 7;
    eco.channels.second = 2;
    eco.channels.blend = .6f;
    eco.filterSlope = true;
    eco.slope = 13;
    eco.hardness = .77f;
    std::stringstream encoded;
    Write(encoded, eco);
    assert(Read(encoded, parsed) && parsed.name == eco.name && parsed.kind == Kind::WorldChannels);
    assert(parsed.channels.heath == eco.channels.heath &&
           parsed.channels.wetland == eco.channels.wetland && parsed.filterSlope &&
           parsed.slope == 13 && parsed.hardness == eco.hardness);
    assert(parsed.channels.density == .45f && parsed.channels.densityTarget == .65f);
    assert(parsed.channels.first == 7 && parsed.channels.second == 2 &&
           parsed.channels.blend == .6f);
    std::stringstream duplicateIndices(encoded.str() + "ecotopeIndices=0 1 0.1\n");
    assert(!Read(duplicateIndices, parsed));
    eco.channels.meadow = .8f;
    std::stringstream invalidMix;
    Write(invalidMix, eco);
    assert(!Read(invalidMix, parsed) && parsed.name == eco.name);
    std::stringstream missing("version=1\nkind=world_channels\nsurface.ecotope.wetland=0.2\n");
    assert(!Read(missing, parsed));
    std::stringstream duplicate(encoded.str() + "placement.density.weight=0.4\n");
    assert(!Read(duplicate, parsed));
    int ecology = 0;
    const auto assets =
        std::filesystem::path(__FILE__).parent_path().parent_path() / "editor/brush_presets";
    for (const auto& path : Assets(assets)) {
        Preset preset;
        assert(Load(path, preset));
        if (preset.kind == Kind::WorldChannels)
            ++ecology;
    }
    assert(ecology >= 3);
    return 0;
}
