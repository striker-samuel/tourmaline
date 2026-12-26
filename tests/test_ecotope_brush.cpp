// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_brush_tip_ui.h"
#include "editor_ecotope_panel.h"
#include <Engine/ImGui/world_map_canvas.h>
#include <chrono>
#include <fstream>
#include <iostream>

#define STB_IMAGE_IMPLEMENTATION
#include <stb_image.h>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

namespace editor {
bool NativeOpenFile(std::string&, bool, bool) {
    return false;
}
bool NativePickFolder(std::string&) {
    return false;
}
} // namespace editor

namespace {
using namespace editor::ecotope;
namespace fs = std::filesystem;
using Pixel = Document::Pixel;
void check(bool pass, const char* label) {
    if (!pass)
        throw std::runtime_error(label);
}

void fixture(const fs::path& dir) {
    std::ofstream(dir / "terrain.meta")
        << "baseY=0\nrange=65535\nworldSize=512\noriginX=-256\noriginZ=-256\nhTileSize=512\n"
           "hRes=1024\ngBlock=256\npacking=rg16\n";
    auto write = [&](const std::string& name, int n, const std::vector<Pixel>& p) {
        check(stbi_write_png((dir / (name + ".png")).string().c_str(), n, n, 4, p.data(), n * 4) !=
                  0,
              "write fixture");
    };
    std::vector<Pixel> height(1024 * 1024);
    for (int i = 0; i < 1024 * 1024; ++i)
        height[i] = {uint8_t(i % 1024 / 256), uint8_t(i % 256), 0, 255};
    write("h_00_00", 1024, height);
    write("alpha",
          2,
          {Pixel(255, 255, 255, 0),
           Pixel(255, 255, 255, 255),
           Pixel(0, 0, 0, 255),
           Pixel(255, 255, 255, 128)});
    tour::brush::Tip tip;
    check(editor::brush::ImportAlpha((dir / "alpha.png").string(), tip) &&
              tip.alpha->sample(-1, -1) == 0 && tip.alpha->sample(1, -1) == 1 &&
              tip.alpha->sample(-1, 1) == 0 && tip.alpha->sample(1, 1) == 128.f / 255.f,
          "import PNG luminance and transparency");
    std::vector<Pixel> m(256 * 256, Pixel(0, 77, 0, 255));
    m[0].a = 0;
    for (int i = 0; i < 4; ++i)
        write(smvk::terrain::STileName(i % 2, i / 2), 256, m);
}

// Drive a real ImGui gesture through the world-map dock. A nonzero
// source weight makes the default target observable without relying on
// any bundled preset or writing a user's preset directory.
void panelGesture(const fs::path& dir) {
    auto doc = std::make_unique<Document>();
    doc->load(dir);
    doc->ecotopes.rows = {{"Meadow", 0, 0}, {"Heath", 255, 0}, {"Wetland", 0, 255}};
    doc->ecotopes.foundation = {0, 1, 2};
    Brush initial;
    initial.channels.meadow = 0;
    initial.channels.heath = 1;
    initial.radius = 224;
    initial.flow = initial.hardness = 1;
    doc->stroke({0, 0}, initial);
    doc->finish();
    doc->save();
    Panel panel;
    check(panel.attach(std::move(doc)), "open paint panel");
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {920, 720};
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    glm::vec3 target{};
    auto frame = [&](float x, bool down) {
        io.AddMousePosEvent(x, 520);
        io.AddMouseButtonEvent(0, down);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize({800, 640});
        ImGui::Begin("Map", nullptr, ImGuiWindowFlags_NoDecoration);
        panel.draw(target, 1.f, false, false);
        ImGui::End();
        ImGui::Render();
    };
    frame(400, false);
    frame(400, true);
    frame(420, true);
    frame(420, false);
    check(panel.dirty() && panel.undo() && !panel.dirty(), "panel gesture and undo");
    check(panel.redo() && panel.dirty(), "panel redo");
    frame(440, true);
    check(panel.cancel(), "escape cancels active gesture");
    frame(440, false);
    check(panel.save() && !panel.dirty(), "save through panel");
    ImGui::NewFrame();
    ImGui::Begin("World Channels");
    check(panel.bindScene(fs::absolute(dir)), "channel view shares the map source");
    panel.channelControls({0, 0});
    panel.paint({-50, 60}, 1, 1, false);
    panel.finishViewport(false);
    check(panel.dirty(), "viewport channel gesture modifies the shared source");
    auto* bound = panel.bound(fs::absolute(dir));
    bound->undo();
    check(!panel.dirty(), "a single undo restores all viewport dabs");
    panel.paint({-50, 60}, 1, 1, false);
    panel.finishViewport(true);
    check(!panel.dirty(), "viewport cancel restores touched tiles");
    ImGui::End();
    ImGui::Render();
    ImGui::DestroyContext();
}

void indexedPaint(const fs::path& dir) {
    fs::create_directory(dir);
    fixture(dir);
    Document d;
    d.load(dir);
    check(d.ecotopes.rows.empty(), "unpainted world has no invented biomes");
    d.ecotopes.rows = {{"One", 0, 0}, {"Two", 255, 0}, {"Three", 0, 255}};
    d.ecotopes.foundation = {2, 0, 1};
    d.ecotopes.rows.push_back({"Marsh", 0, 255});
    d.ecotopes.rows.push_back({"Dry ridge", 255, 0});
    const glm::vec2 p(-65.5f, -20.5f);
    Brush brush;
    brush.radius = 8;
    brush.flow = brush.hardness = 1;
    brush.channels.first = 3;
    brush.channels.second = 4;
    brush.channels.blend = 0.25f;
    d.stroke(p, brush);
    d.finish();
    const auto mix = d.painted(p);
    check(mix.index[0] == 3 && mix.index[1] == 4 && mix.weight[0] == 191 && mix.weight[1] == 64,
          "paint two palette IDs with normalized weights");
    check(d.sample(p) == Pixel(64, 77, 191, 255), "resolve IDs without averaging ordinal numbers");
    std::vector<std::vector<uint8_t>> masks(4);
    std::vector<uint64_t> revisions;
    std::vector<uint32_t> changed;
    auto publish = [&]() { return d.publish(masks, d.resolution, revisions, changed); };
    check(publish() == 4 && publish() == 0, "initialize indexed preview");
    auto old = masks;
    d.ecotopes.rows[3].wetland = 100;
    check(publish() == 1 && changed.front() == 0 && masks != old,
          "repaint only tiles using edited row");
    check(d.sample(p) == Pixel(64, 77, 75, 255) && d.painted(p) == mix, "row edit keeps indices");
    d.save();
    Document fresh;
    fresh.load(dir);
    check(fresh.ecotopes == d.ecotopes && fresh.painted(p) == mix && fresh.sample(p) == d.sample(p),
          "round trip table and IDs");
    smvk::terrain::TerrainHField terrain;
    std::vector<std::vector<uint8_t>> source;
    LoadTerrainSource(dir, terrain, source);
    check(masks == source, "cold editor preview matches incremental tile uploads");
    d.undo();
    check(!d.painted(p).Total() && publish() == 1, "undo across palette edits");
    d.redo();
    check(d.painted(p) == mix && publish() == 1 && masks == source, "redo uses current palette");
    brush.channels.first = 31;
    d.stroke(p, brush);
    d.finish();
    check(!d.dirtyCount(), "unavailable preset row cannot overwrite paint");
    fresh.ecotopes.foundation = {1, 1, EcotopeTable::Unbound};
    brush.channels.first = brush.channels.second = -1;
    brush.channels.wetland = 0;
    for (float meadow : {1.f, .5f}) {
        brush.channels.meadow = meadow;
        brush.channels.heath = 1 - meadow;
        fresh.stroke(p, brush);
        fresh.finish();
        check(fresh.painted(p).Total() == 255 && fresh.painted(p).index[0] == 1 &&
                  fresh.sample(p).r == 255,
              "shared foundation weights accumulate");
        fresh.undo();
        check(fresh.painted(p) == mix, "undo shared foundation stroke");
    }
    fresh.redo();
    fresh.save();
    Document shared;
    shared.load(dir);
    check(shared.painted(p) == fresh.painted(p) && shared.sample(p).r == 255,
          "shared bindings survive save");
    shared.ecotopes.foundation = {0, 1, EcotopeTable::Unbound};
    shared.stroke(p, brush);
    shared.finish();
    check(shared.painted(p).Total() == 255 && std::abs(int(shared.sample(p).r) - 128) <= 1,
          "distinct foundation rows retain their split");
    auto bytes = EcotopeTable::Read(dir);
    const auto reject = [&](auto bad) {
        try {
            EcotopeTable::Decode(bad, 2, 256, [](unsigned, auto) {});
            return false;
        } catch (const std::runtime_error&) {
            return true;
        }
    };
    bytes.pop_back();
    check(reject(bytes), "truncated palette rejected");
    std::ofstream(dir / EcotopeTable::File, std::ios::binary) << "external";
    bool refused = false;
    try {
        d.save();
    } catch (const std::exception&) {
        refused = true;
    }
    check(refused, "protect external table edits");
}

void test(const fs::path& dir) {
    fixture(dir);
    Document d;
    d.load(dir);
    // New terrain starts with an empty biome table. Author the three
    // source rows and bind base/red/blue so the legacy meadow/heath/
    // wetland channels resolve to the same rows the old default did.
    d.ecotopes.rows = {{"Meadow", 0, 0}, {"Heath", 255, 0}, {"Wetland", 0, 255}};
    d.ecotopes.foundation = {0, 1, 2};
    check(d.elevation({0, 0}) == 511.5f, "bilinear height");
    Brush b;
    b.channels.meadow = 0;
    b.channels.wetland = 1;
    b.radius = 6;
    b.hardness = 1;
    b.flow = 1;
    std::vector<std::vector<uint8_t>> masks(4);
    std::vector<uint64_t> revisions;
    auto profile = d.resolution;
    profile.overrides[size_t(tour::worldchannels::Surface::Density)] =
        tour::worldchannels::Resolution::Quarter;
    std::vector<uint32_t> changed;
    auto publish = [&]() { return d.publish(masks, profile, revisions, changed); };
    d.stroke({0, 0}, b);
    check(publish() == 4 && changed.size() == 4 && d.drawing(), "preview across tile seams");
    const auto first = masks;
    d.breakSegment();
    check(d.drawing() && !d.lastHit(), "interrupted segment retains the undo gesture");
    d.stroke({3, 0}, b);
    check(publish() && masks != first && !publish(), "preview repeated dabs on the same tile");
    d.cancel();
    check(publish() == 4 && !d.dirtyCount(), "cancel republishes all original tiles");
    d.stroke({0, 0}, b);
    d.finish();
    check(d.dirtyCount() == 4, "cross both tile seams");
    check(publish() == 4 && masks[0].size() == profile.MaskBytes(256) && !publish(),
          "publish changed mask revisions once with mixed resolutions");
    const auto painted = masks;
    check(d.sample({0, 0}) == Pixel(0, 77, 0, 0), "preserve holes");
    check(d.sample({-1, -1}) == Pixel(0, 77, 255, 255), "wetland with placement preserved");
    d.undo();
    check(d.dirtyCount() == 0 && d.canRedo(), "undo seam stroke");
    check(publish() == 4 && masks != painted, "undo republishes original mask bytes");
    d.redo();
    check(publish() == 4 && masks == painted, "redo restores packed bytes exactly");
    d.save();
    check(!d.dirtyCount(), "clean on save");
    Document loaded;
    loaded.load(dir);
    check(loaded.sample({1, -1}) == Pixel(0, 77, 255, 255), "reopen");
    d.undo();
    check(d.dirtyCount() == 4, "undo past save");
    revisions.clear();
    check(publish() == 4 && masks != painted, "new scene sees shared undo since last save");
    d.redo();
    b.mode = Mode::Restore;
    d.stroke({0, 0}, b);
    d.finish();
    check(d.sample({1, -1}).b == 0, "restore the imported source");
    d.undo();
    b.mode = Mode::Smooth;
    d.stroke({5, 0}, b);
    d.finish();
    check(d.sample({5, 0}).b > 0 && d.sample({5, 0}).b < 255, "smooth border");
    d.undo();
    b.mode = Mode::Paint;
    b.channels.heath = 1;
    b.channels.wetland = 0;
    b.flow = 0.5f;
    b.filterSlope = true;
    b.slope = 25;
    d.stroke({2, 1}, b);
    d.finish();
    check(!d.dirtyCount(), "slope rejection");
    b.filterSlope = false;
    b.filterHeight = true;
    b.low = 600;
    d.stroke({2, 1}, b);
    d.finish();
    check(!d.dirtyCount(), "height rejection");
    b.filterHeight = false;
    d.stroke({2, 1}, b);
    const auto mix = d.sample({2, 1});
    check(mix.r == 128 && mix.b == 127 && mix.g == 77, "normalized weights");
    d.stroke({2, 1}, b);
    check(d.sample({2, 1}) == mix, "idle cursor does not accumulate");
    d.cancel();
    check(!d.dirtyCount(), "cancel");
    b.flow = 1;
    d.stroke({-120, 7}, b);
    d.stroke({120, 7}, b);
    d.finish();
    for (int x = -120; x < 121; ++x)
        check(d.sample({x, 7}).r == 255, "fast drag coverage");
    d.undo();
    check(!d.dirtyCount(), "one undo per drag");
    auto density = b;
    density.channels.ecotope = 0;
    density.channels.density = .5f;
    density.channels.densityTarget = 1;
    d.stroke({1, -1}, density);
    d.finish();
    check(d.sample({1, -1}) == Pixel(0, 166, 255, 255), "only paint density with weighted target");
    d.undo();
    auto cover = density;
    cover.channels.density = 0;
    cover.channels.coverage = 1;
    cover.channels.coverageTarget = 1;
    d.stroke({0, 0}, cover);
    d.finish();
    check(d.sample({0, 0}) == Pixel(0, 77, 0, 255), "coverage can fill a hole independently");
    d.undo();
    using namespace tour::worldchannels;
    d.resolution.world = Resolution::Half;
    d.resolution.overrides[size_t(Surface::Coverage)] = Resolution::Full;
    d.resolution.overrides[size_t(Surface::Density)] = Resolution::Quarter;
    check(d.profileChanged() && !d.dirtyCount(), "world settings dirty independently");
    d.save();
    Document reopened;
    reopened.load(dir);
    check(!d.profileChanged() && reopened.resolution == d.resolution && reopened.meta.hRes == 512 &&
              reopened.sample({1, -1}) == d.sample({1, -1}) && reopened.elevation({0, 0}) == 511.5f,
          "resolution roundtrip preserves full resolution source");
    check(d.palette.Set(PaletteBank::Water, PaletteKey::Blue, {.2f, .32f, .11f, 1.7f}) &&
              d.palette.Set(PaletteBank::Simulation, PaletteKey::Blue, {.94f, .7f, .4f, .55f}) &&
              d.profileChanged() && !d.dirtyCount(),
          "palette-only change");
    d.save();
    Document savedColors;
    savedColors.load(dir);
    check(d.palette == savedColors.palette && d.resolution == savedColors.resolution &&
              !d.profileChanged(),
          "palette and resolution survive save");
    d.palette.Reset(PaletteBank::Water);
    d.save();
    Document resetColors;
    resetColors.load(dir);
    check(!resetColors.palette.Enabled(PaletteBank::Water) &&
              resetColors.palette.Enabled(PaletteBank::Simulation),
          "reset one palette bank");
    b.hardness = 0;
    d.stroke({-70.5f, 7.5f}, b);
    d.finish();
    check(!d.canRedo() && d.sample({-70.5f, 7.5f}).r > d.sample({-68.5f, 7.5f}).r,
          "falloff and redo invalidation");
    std::ofstream(dir / "m_00_01.png", std::ios::binary) << "external";
    bool refused = false;
    try {
        d.save();
    } catch (const std::exception&) {
        refused = true;
    }
    check(refused && d.dirtyCount() && fs::file_size(dir / "m_00_01.png") == 8,
          "protect external edits");
}
} // namespace

int main(int argc, char** argv) {
    // Optional read-only check for a developer's real terrain source.
    if (argc == 2) {
        Document d;
        d.load(argv[1]);
        std::cout << d.meta.worldSize << " m, mask pitch " << d.pitch() << " m\n";
        return 0;
    }
    const auto dir = std::filesystem::temp_directory_path() /
                     ("ecotope-test-" +
                      std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!std::filesystem::create_directory(dir))
        return 1;
    int result = 0;
    try {
        test(dir);
        indexedPaint(dir / "palette");
        fs::create_directory(dir / "panel");
        fixture(dir / "panel");
        panelGesture(dir / "panel");
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        result = 1;
    }
    std::filesystem::remove_all(dir);
    return result;
}
