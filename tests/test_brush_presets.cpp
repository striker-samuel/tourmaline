// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "editor_brush_outline.h"
#include "editor_brush_presets.h"

#ifdef NDEBUG
#undef NDEBUG
#endif
#include <cassert>
#include <cmath>
#include <limits>
#include <sstream>

static void testOutline() {
    using namespace editor::brush;
    using namespace tour::brush;
    Tip t;
    int count = 0;
    glm::vec2 extent{};
    const auto record = [&](glm::vec2 a, glm::vec2 b) {
        assert(glm::dot(a, a) <= 1.00001f && glm::dot(b, b) <= 1.00001f);
        extent = glm::max(extent, glm::max(glm::abs(a), glm::abs(b)));
        ++count;
    };
    AlphaOutline(t, false, record);
    assert(!count);
    t.stencil = Stencil::Chisel;
    AlphaOutline(t, false, record);
    const auto chisel = extent;
    assert(count > 0 && std::abs(chisel.x - .73f) < .02f && std::abs(chisel.y - .25f) < .02f);
    t.invert = true;
    extent = {};
    auto down = CursorTip(t, {2, 3}, {2, 1}, {});
    AlphaOutline(down, false, record);
    assert(std::abs(extent.y - chisel.x) < .001f && std::abs(extent.x - chisel.y) < .001f);
    assert(CursorTip(t, {2, 3}, {2, 3}, {0, 2}).angle == down.angle);
    assert(CursorTip(t, {2, 3}, {-1e9f, -1e9f}, {0, 2}).angle == 0);
    t.follow = false;
    t.angle = 96;
    assert(CursorTip(t, {2, 3}, {2, 1}, {}).angle == 96);
    t = {};
    count = 0;
    t.teeth = 24;
    t.width = .05f;
    AlphaOutline(t, true, record);
    assert(count == 24 * 2 * 8);
    auto mask = std::make_shared<Alpha>();
    for (int y = 0; y < Alpha::side; ++y)
        for (int x = 0; x < Alpha::side; ++x)
            mask->pixels[y * Alpha::side + x] = x < Alpha::side / 2 ? 0 : 255;
    t.alpha = mask;
    count = 0;
    extent = {};
    AlphaOutline(t, false, record);
    assert(count > 0 && extent.x < .001f && extent.y > .99f);
    t.angle = 90;
    extent = {};
    AlphaOutline(t, false, record);
    assert(extent.y < .001f && extent.x > .99f);
    for (size_t i = 0; i < mask->pixels.size(); ++i)
        mask->pixels[i] = uint8_t(i * 123u);
    t.angle = 33;
    count = 0;
    AlphaOutline(t, false, record);
    assert(count > 0 && count <= 24 * 24 * 2);
}

int main() {
    testOutline();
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
    Preset named = original;
    named.name.assign(127, 'a');
    assert(Valid(named));
    named.name.push_back('b');
    assert(!Valid(named));
    named.name = std::string("Clay\0Buildup", 12);
    assert(!Valid(named));
    auto tip = original.tip;
    tip.alpha = std::make_shared<tour::brush::Alpha>();
    tip.invert = true;
    SelectStencil(tip, tour::brush::Stencil::Chisel);
    assert(!tip.alpha && !tip.invert && tip.stencil == tour::brush::Stencil::Chisel && tip.valid());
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
    auto& operations = ScalarMasks();
    const auto* add = operations.Find("add");
    assert(add && !operations.Register("add", "Duplicate", add->impl));
    assert(!operations.Register("null", "Broken", nullptr));
    assert(!operations.Register("bad=key", "Broken", add->impl));
    assert(operations.Register(
        "project.inverse", "Invert", [](float old, float) noexcept { return 1.f - old; }));
    assert(operations.Find("add") == add);
    eco.channels.densityOp = "project.inverse";
    eco.channels.coverageOp = "subtract";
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
    assert(parsed.channels.densityOp == "project.inverse" &&
           parsed.channels.coverageOp == "subtract");
    auto unknownOp = encoded.str();
    unknownOp.replace(unknownOp.find("project.inverse"), 15, "missing");
    std::stringstream missingOp(unknownOp);
    assert(!Read(missingOp, parsed) && parsed.channels.densityOp == "project.inverse");
    std::stringstream duplicateIndices(encoded.str() + "ecotopeIndices=0 1 0.1\n");
    assert(!Read(duplicateIndices, parsed));
    Preset sample = eco;
    sample.channels.useSample(EcotopeMix{{3, 5, 1, 4}, {111, 58, 31, 16}});
    sample.channels.ecotopeOp = "underpaint";
    std::stringstream sampled;
    Write(sampled, sample);
    assert(Read(sampled, parsed) && parsed.channels.picked == sample.channels.picked &&
           parsed.channels.ecotopeOp == "underpaint" && parsed.channels.first == -1);
    auto reject = [&](std::string value) {
        auto body = sampled.str();
        auto pos = body.find("ecotopeMix=");
        assert(pos != std::string::npos);
        body.replace(pos, body.find('\n', pos) - pos, "ecotopeMix=" + value);
        std::istringstream bad(body);
        assert(!Read(bad, parsed) && parsed.channels.picked == sample.channels.picked);
    };
    reject("32 1 5 1 1 1 4 1");
    reject("0 255 5 2 1 1 4 1");
    reject("1 2 3 4");
    reject("-1 1 5 1 1 1 4 1");
    reject("1 2 3 4 5 6 7 8 extra");
    std::istringstream mixedIds(sampled.str() + "ecotopeIndices=3 -1 0\n");
    assert(!Read(mixedIds, parsed));
    auto scalarInPalette = sampled.str();
    scalarInPalette.replace(scalarInPalette.find("underpaint"), 10, "multiply");
    std::istringstream badOperation(scalarInPalette);
    assert(!Read(badOperation, parsed));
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
    const auto sculpt = Choices(Kind::Terrain, nullptr, assets);
    const auto& clay = sculpt.at("Clay Buildup");
    const auto& dam = sculpt.at("Dam Standard");
    const auto& soft = sculpt.at("Soft Round");
    using namespace tour::brush;
    assert(clay.tip.stencil == Stencil::Square && !clay.pressureRadius && clay.pressureStrength);
    assert(TipSampler(clay.tip).weight(0, .82f) == 0);
    assert(dam.operation == 1 && TipSampler(dam.tip).falloff(.6f, true) < 0);
    assert(soft.tip.profile == Profile::Bell && soft.operation == 0);
    assert(TipSampler(soft.tip).falloff(.5f) < TipSampler(clay.tip).falloff(.5f));
    Preset custom = dam;
    auto image = std::make_shared<Alpha>();
    image->pixels[0] = 241;
    custom.tip.alpha = image;
    custom.tip.texture = std::make_shared<Alpha>();
    custom.tip.textureMeters = 72;
    custom.tip.textureMix = .75f;
    custom.tip.depth = 1.5f;
    custom.tip.imbed = -.25f;
    std::stringstream images;
    Write(images, custom);
    assert(Read(images, parsed) && parsed.tip.alpha->pixels == image->pixels &&
           parsed.tip.texture->pixels == custom.tip.texture->pixels &&
           parsed.tip.textureMeters == 72 && parsed.tip.textureMix == .75f &&
           parsed.tip.depth == 1.5f && parsed.tip.imbed == -.25f && !parsed.pressureRadius);
    TipStream writer, reader;
    const auto first = writer.encode(custom.tip);
    const auto next = writer.encode(custom.tip);
    assert(first.size() > 16000 && next.size() < 128);
    Tip a, b;
    assert(!reader.decode(next, a) && reader.decode(first, a));
    assert(!reader.decode("0 5 0.5 0 1 - v2 257 0 0 0 0 32 .5 -", b));
    assert(!reader.decode("0 5 0.5 0 1 - v2 0 0 0 0 0 0 .5 -", b));
    assert(!reader.decode(first.substr(0, first.size() - 1), b));
    assert(reader.decode(next, b) && b.alpha == a.alpha && b.texture == a.texture);
    assert(!reader.decode(first + " junk", b) && b == a);
    return 0;
}
