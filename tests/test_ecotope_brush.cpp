// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "../tools/pak_cooker/ecotope_collections.h"
#include "../tools/pak_cooker/terrain_roads.h"
#include "editor_brush_path.h"
#include "editor_brush_tip_ui.h"
#include "editor_ecotope_panel.h"
#include "editor_gallery_layout.h"
#include "editor_map_path.h"
#include "editor_nav_pages.h"
#include "editor_pen_simulator.h"
#include <Engine/App/input_sdl3.h>
#include <Engine/App/world.h>
#include <Engine/Graph/world_effects.h>
#include <Engine/ImGui/imgui_overlay.h>
#include <Engine/ImGui/world_map_canvas.h>
#include <Engine/Utils/staged_output.h>
#include <Engine/WorldPartition/EcotopeCollections.h>
#include <SDL3/SDL_events.h>
#include <atomic>
#include <chrono>
#include <fstream>
#include <iostream>
#include <limits>
#include <random>
#include <thread>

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

void canopyEdgeMix() {
    using namespace terraincook;
    static constexpr uint32_t allowed[] = {1, 1};
    CanopyMixtures mixes;
    std::istringstream interior("0 90 1 7");
    mixes.Parse(interior, 1, allowed);
    EcotopeTable::Tile paint(256 * 256);
    for (auto& pixel : paint)
        pixel.weight[0] = 255;
    EcotopeCollections::Tile tile;
    tile.rows = 1;
    mixes.Bake(tile, paint);
    const auto original = tile.stands;
    const auto invalid = [&](const char* text) {
        auto copy = mixes;
        std::istringstream in(text);
        try {
            copy.ParseEdge(in, allowed);
        } catch (const std::runtime_error&) {
            return true;
        }
        return false;
    };
    check(invalid("1 64 192 7 1") && invalid("0 192 64 7 1") && invalid("0 0 256 7 1") &&
              invalid("0 64 192 0 0") && invalid("0 64 192 8 1") && invalid("0 64 192 7") &&
              invalid("0 64 192 7 1 1"),
          "edge mix rejects missing interior, invalid bounds and invalid tickets");
    std::istringstream edge("0 64 192 7 1");
    mixes.ParseEdge(edge, allowed);
    check(invalid("0 64 192 1 7"), "duplicate edge recipe");
    std::vector<uint8_t> density(paint.size(), 192);
    mixes.Bake(tile, paint, density);
    check(tile.stands == original, "dense forest retains the interior recipe");
    for (unsigned z = 0; z < 8; ++z)
        for (unsigned x = 0; x < 16; ++x)
            density[z * 256 + x] = x < 8 ? 64 : 128;
    mixes.Bake(tile, paint, density);
    constexpr uint32_t tint = 90u << 24;
    check(tile.stands[0] == (tint | 7u | (1u << 3)) && tile.stands[1] == (tint | 7u | (7u << 3)) &&
              std::equal(tile.stands.begin() + 2, tile.stands.end(), original.begin() + 2),
          "green changes only touched stands, preserving tint");
}

void brushContacts() {
    editor::RadiusDrag sizing;
    float size = 8.f;
    check(sizing.update(true, true, 10, size, .5f, 256) && size == 8, "size press");
    check(sizing.update(false, true, 150, size, .5f, 256) && size == 16, "size drag");
    check(sizing.update(false, true, -1500, size, 2, 256) && size == 2, "size minimum");
    check(sizing.update(false, false, 10, size, 2, 256) && !sizing.active && size == 8,
          "size release, stable when the pointer returns");
    check(!sizing.update(false, true, 140, size, 2, 256), "next press paints normally");
    using editor::BrushPressure;
    const auto light = BrushPressure::scales(0.f, true, false);
    check(light.strength == .05f && light.radius == 1.f, "light pressure, fixed radius");
    const auto half = BrushPressure::scales(.5f, false, true);
    check(half.strength == 1.f && half.radius == .525f, "half pressure, fixed flow");
    const auto full = BrushPressure::scales(1.1f, true, true);
    check(full.strength == 1.f && full.radius == 1.f, "clamped pressure");
    editor::BrushPath path;
    tour::Input input;
    using E = tour::EventType;
    const auto feed = [&](E type, float x, float y, float pressure = 0.f) {
        tour::Event e{};
        e.type = type;
        e.x = x;
        e.y = y;
        e.penId = 1;
        e.penValue = pressure;
        e.penEraser = type == E::PenDown;
        path.collect(e, input);
        input.onEvent(e);
    };
    feed(E::MouseMotion, 0, 0);
    feed(E::MouseButtonDown, 11, 12);
    feed(E::MouseMotion, 60, 200);
    feed(E::MouseButtonUp, 120, 21);
    feed(E::MouseMotion, 150, 51);
    check(path.count == 3 && path.points[0].pressed && path.points[0].x == 11 &&
              path.points[1].y == 200 && path.points[2].released && path.points[2].x == 120,
          "sub-frame drag preserves start, bend and release without hover");
    const auto flick = path.mouseDrag(input);
    check(flick.start.x == 11 && flick.end.x == 120 && flick.end.y == 21,
          "selection uses press and release positions even after more motion");
    path.count = 0;
    input.onKey(tour::Key::LeftShift, true);
    feed(E::MouseButtonDown, 12, 21);
    input.onKey(tour::Key::LeftShift, false);
    input.onCursorMove(49, 31);
    const auto held = path.mouseDrag(input);
    check(held.start.shift && held.start.x == 12 && !held.end.shift && held.end.x == 49,
          "selection retains Shift at press and tracks the live cursor while held");
    input.onKey(tour::Key::RightControl, true);
    input.onKey(tour::Key::LeftAlt, true);
    feed(E::MouseMotion, 20, 22);
    input.onKey(tour::Key::LeftAlt, false);
    input.onKey(tour::Key::RightControl, false);
    check(path.count == 2 && path.points[0].shift && !path.points[0].ctrl &&
              !path.points[1].shift && path.points[1].ctrl && !path.points[0].navigating &&
              path.points[1].navigating,
          "viewport brush keeps the modifiers at each position");
    for (int i = 0; i < 2048; ++i)
        feed(E::MouseMotion, float(i), 22);
    feed(E::MouseButtonUp, 2048, 24);
    check(path.count <= path.points.size() && path.points[0].pressed &&
              path.points[path.count - 1].released && path.points[path.count - 1].y == 24,
          "subsampling preserves both ends");
    path.count = 0;
    feed(E::PenProximityIn, 0, 0);
    feed(E::PenDown, 1, 2);
    feed(E::MouseButtonDown, 1, 2);
    feed(E::PenAxis, 1, 2, .5f);
    feed(E::PenMotion, 20, 7);
    feed(E::MouseMotion, 20, 7);
    feed(E::PenUp, 40, 4);
    feed(E::MouseButtonUp, 40, 4);
    check(path.count == 3 && path.points[0].pressure == .5f && path.points[1].eraser &&
              path.points[2].pressure == .5f && path.points[2].released && path.points[2].eraser,
          "pen pressure and eraser at lift without synthetic mouse double stamping");

    // A tablet can disappear between frames without sending tip-up.
    // The mouse may be parked over a completely different terrain tile.
    path.count = 0;
    feed(E::PenDown, 25, 30);
    feed(E::PenAxis, 25, 30, .65f);
    input.beginFrame();
    path.count = 0;
    input.onCursorMove(800, 700);
    feed(E::PenProximityOut, 0, 0);
    check(path.count == 1 && path.points[0].released && path.points[0].pen &&
              path.points[0].x == 25 && path.points[0].y == 30 && path.points[0].eraser &&
              path.points[0].pressure == .65f && input.isPenReleased(),
          "proximity loss releases at the last pen position");

    // Match the longest TCP path. The redundant up at the last position
    // must not thin the curve by consuming a 65th slot.
    input.beginFrame();
    path.count = 0;
    feed(E::PenProximityIn, 0, 0);
    feed(E::PenDown, 0, 0);
    for (int i = 0; i < 64; ++i) {
        feed(E::PenMotion, float(i), float(i % 2));
        feed(E::PenAxis, float(i), float(i % 2), float(i + 1) / 64);
    }
    feed(E::PenUp, 63, 1);
    feed(E::PenProximityOut, 0, 0);
    check(path.count == 64 && path.points[0].pressed && path.points[63].released,
          "tip-up must not discard half the pen trail");
    for (int i = 0; i < 64; ++i)
        check(path.points[i].x == i && path.points[i].pressure == float(i + 1) / 64,
              "pen pressure at full path capacity");
}

void penReports() {
    using namespace editor::pen_sim;
    const Canvas canvas{72, 10, 40, 1000, 500};
    const Report down{InRange | Tip, 2500, 7500, 500, 40, -30};
    check(down.data == std::array<uint8_t, 9>{3, 196, 9, 76, 29, 244, 1, 40, 226},
          "pen HID wire order");
    std::vector<SDL_Event> events;
    auto emit = [&](SDL_Event e) {
        events.push_back(e);
        return true;
    };
    for (Report malformed : {Report{Tip, 0, 0, 100},
                             Report{InRange, 10001, 0},
                             Report{InRange, 0, 0, 1},
                             Report{InRange | Tip, 0, 0, 1001},
                             Report{InRange, 0, 0, 0, -91},
                             Report{16}})
        check(!canvas.send({}, malformed, emit) && events.empty(), "invalid HID data is atomic");
    check(canvas.send({}, down, emit) && events.size() == 6 &&
              events[0].type == SDL_EVENT_PEN_PROXIMITY_IN &&
              events[1].type == SDL_EVENT_PEN_MOTION && events[1].pmotion.x == 260 &&
              events[1].pmotion.y == 415 && events[1].pmotion.windowID == 72 &&
              events[2].paxis.axis == SDL_PEN_AXIS_PRESSURE && events[2].paxis.value == .5f &&
              events[3].paxis.axis == SDL_PEN_AXIS_XTILT && events[3].paxis.value == 40 &&
              events[4].paxis.axis == SDL_PEN_AXIS_YTILT && events[4].paxis.value == -30 &&
              events[5].type == SDL_EVENT_PEN_DOWN && events[5].ptouch.down,
          "pen axes precede contact");
    events.clear();
    check(canvas.send({}, {InRange, 5020, 0}, emit) && events.size() == 2 &&
              events.back().type == SDL_EVENT_PEN_MOTION && events.back().pmotion.x == 512.f,
          "integer canvas coordinates survive HID conversion without drifting one pixel");
    events.clear();
    auto barrel = down;
    barrel.data[0] |= Barrel;
    check(canvas.send(down, down, emit) && events.empty() && canvas.send(down, barrel, emit) &&
              events.size() == 1 && events.back().type == SDL_EVENT_PEN_BUTTON_DOWN &&
              events.back().pbutton.button == 1 &&
              events.back().pbutton.pen_state == (SDL_PEN_INPUT_DOWN | SDL_PEN_INPUT_BUTTON_1) &&
              canvas.send(barrel, down, emit) && events.size() == 2 &&
              events.back().type == SDL_EVENT_PEN_BUTTON_UP &&
              events.back().pbutton.pen_state == SDL_PEN_INPUT_DOWN,
          "barrel does not duplicate contact");
    check(canvas.send(down, {}, emit) && events.size() == 3 &&
              events.back().type == SDL_EVENT_PEN_PROXIMITY_OUT,
          "proximity loss without lift");
    check(!canvas.send({}, down, [](SDL_Event) { return false; }), "report failure reaches replay");
}

void penWindowRouting() {
    smvk::SdlInputBackend backend;
    tour::Input input;
    constexpr SDL_WindowID scene = 12, panel = 13;
    const auto mouse =
        [&](SDL_WindowID window, SDL_MouseID device, bool down, uint8_t button = SDL_BUTTON_LEFT) {
            SDL_Event event{};
            event.button.type = down ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
            event.button.button = button;
            event.button.windowID = window;
            event.button.which = device;
            event.button.down = down;
            tour::Event e;
            if (!backend.RouteWindowEvent(event, scene, input) || !backend.Translate(event, e))
                return false;
            input.onEvent(e);
            return true;
        };
    check(mouse(scene, 1, true, SDL_BUTTON_RIGHT) &&
              input.isMouseButtonHeld(tour::MouseButton::Right) &&
              !input.isMouseButtonHeld(tour::MouseButton::Middle) &&
              mouse(panel, 1, false, SDL_BUTTON_RIGHT) &&
              !input.isMouseButtonHeld(tour::MouseButton::Right),
          "right-button orbit and dolly release across panels");
    check(mouse(scene, 1, true, SDL_BUTTON_MIDDLE) &&
              input.isMouseButtonHeld(tour::MouseButton::Middle) &&
              !input.isMouseButtonHeld(tour::MouseButton::Right) &&
              mouse(panel, 1, false, SDL_BUTTON_MIDDLE) &&
              !input.isMouseButtonHeld(tour::MouseButton::Middle),
          "middle-button pan releases across panels");
    check(!mouse(panel, SDL_PEN_MOUSEID, true) && !mouse(scene, SDL_PEN_MOUSEID, false),
          "detached press never releases in the scene");
    check(mouse(scene, 1, true) && !mouse(scene, SDL_PEN_MOUSEID, true) &&
              !mouse(panel, SDL_PEN_MOUSEID, false) && input.isMouseButtonHeld(SDL_BUTTON_LEFT) &&
              mouse(scene, 1, false),
          "pen does not release a held physical mouse");
    check(mouse(scene, SDL_PEN_MOUSEID, true) && mouse(panel, SDL_PEN_MOUSEID, false) &&
              !input.isMouseButtonHeld(SDL_BUTTON_LEFT),
          "a pen click ending in a panel releases the scene button");
    check(mouse(scene, SDL_PEN_MOUSEID, true) && mouse(scene, 1, true) &&
              !mouse(scene, SDL_PEN_MOUSEID, false) && input.isMouseButtonHeld(SDL_BUTTON_LEFT) &&
              mouse(scene, 1, false),
          "real mouse takes over from emulated button");

    constexpr SDL_WindowID detached = 77;
    backend.SetSceneWindow(detached);
    check(!mouse(scene, 1, true) && !mouse(panel, 1, true) && mouse(detached, 1, true) &&
              input.isMouseButtonHeld(SDL_BUTTON_LEFT) && mouse(panel, 1, false) &&
              !input.isMouseButtonHeld(SDL_BUTTON_LEFT),
          "detached scene owns mouse and cross-window release");
    auto routed = [&](uint32_t type, SDL_WindowID window) {
        SDL_Event e{};
        e.type = type;
        e.window.windowID = window;
        return backend.RouteWindowEvent(e, scene, input);
    };
    for (auto type : {SDL_EVENT_MOUSE_MOTION,
                      SDL_EVENT_MOUSE_WHEEL,
                      SDL_EVENT_PEN_DOWN,
                      SDL_EVENT_PEN_MOTION,
                      SDL_EVENT_PEN_AXIS,
                      SDL_EVENT_PEN_UP})
        check(routed(type, detached) && !routed(type, scene) && !routed(type, panel),
              "motion, wheel and tablet stay local to the live viewport");
    for (auto type : {SDL_EVENT_KEY_DOWN, SDL_EVENT_KEY_UP, SDL_EVENT_WINDOW_FOCUS_LOST})
        check(routed(type, detached) && routed(type, scene) && !routed(type, panel),
              "scene and host shortcuts only");
    check(!routed(SDL_EVENT_WINDOW_CLOSE_REQUESTED, detached) &&
              routed(SDL_EVENT_WINDOW_CLOSE_REQUESTED, scene),
          "closing a secondary scene never quits");
    backend.SetSceneWindow(0);
    check(!mouse(detached, 1, true) && mouse(scene, 1, true) && mouse(scene, 1, false),
          "redocking restores the original window");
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

void splineRoads(const fs::path& dir) {
    namespace ts = tour::terrain_surfaces;
    fs::create_directory(dir);
    fixture(dir);
    Document base;
    base.load(dir);
    base.ecotopes.rows = {{"Base", 0, 0}, {"Road", 230, 15}};
    base.save();
    const auto pristine = EcotopeTable::Read(dir);
    auto path = [&](int z) {
        std::ofstream(dir / "lane.shape") << "shape 1\nkind spline\nsegments 12\npoint -45 0 " << z
                                          << "\npoint 45 0 " << z << "\n";
    };
    path(0);
    std::ofstream(dir / "roads.placement") << "roads 1\nroad \"lane.shape\" 1 4 2 0.75 0\n";
    Document d;
    d.load(dir);
    const auto v = d.sample({.5f, .5f});
    check(v == Pixel(230, 0, 15, 0) && d.painted({-.5f, -.5f}).index[0] == 1 &&
              d.sample({10, 3}).r > 0 && d.sample({10, 3}).r < 230 && d.sample({10, 5}).g == 77,
          "spline paints across tiles, feather, density and hole");
    std::string warning;
    tour::TerrainSource source;
    LoadTerrainPreview(dir, source, {}, warning, "art");
    check(source.masks[3][0] == 230 && source.masks[3][1] == 0 &&
              source.ecotopePaint.Sample(.5f, .5f).index[0] == 1,
          "spline preview exports material, density and categorical row");
    std::vector<MaskRevision> revisions;
    std::vector<uint32_t> changed;
    auto publish = [&] {
        return d.publish(source.masks, d.resolution, revisions, changed, nullptr);
    };
    check(!publish(), "spline preview starts clean");
    d.ecotopes.rows[1].heath = 204;
    check(publish() == 4 && source.masks[3][0] == 204 && source.masks[3][1] == 0,
          "procedural dependency republishes all affected tiles");
    d.ecotopes.rows[1].heath = 230;
    const auto layers = terraincook::RoadLayers::Read(dir, d.meta, 2);
    std::vector<uint8_t> surfaces(ts::RoadOffset + (ts::RoadTableRows + 1) * ts::RoadRowBytes);
    std::copy(ts::RoadMagic.begin(), ts::RoadMagic.end(), surfaces.begin());
    layers.Compose(surfaces);
    check(ts::Valid(surfaces), "valid road atlas after procedural");
    const auto* atlas = surfaces.data() + ts::RoadOffset;
    auto read = [&](unsigned page, unsigned x) {
        const auto* entry = atlas + 2 * (312 * ts::RoadGrid + page);
        const auto slot = unsigned(entry[0]) + 256 * entry[1];
        check(slot >= ts::RoadTableRows * ts::RoadColumns, "real road page");
        return atlas + 2 * ((slot / ts::RoadColumns * 64 + 32) * ts::RoadWidth +
                            slot % ts::RoadColumns * 64 + x);
    };
    check(read(312, 63)[0] == read(313, 1)[0] && read(312, 62)[0] == read(313, 0)[0] &&
              read(312, 32)[1] == 191,
          "both bilinear guard samples and rut strength");
    path(18);
    Document moved;
    moved.load(dir);
    check(moved.sample({.5f, .5f}) == Pixel(0, 77, 0, 0) && moved.sample({.5f, 18}).r == 230 &&
              pristine == EcotopeTable::Read(dir),
          "moving spline restores untouched base");
    for (const char* bad : {"\"../lane.shape\" 1 4 1 0 0",
                            "\"lane.shape\" 2 4 1 0 0",
                            "\"lane.shape\" 1 0 1 0 0",
                            "\"lane.shape\" 1 4 1 1.1 0"}) {
        std::ofstream(dir / "roads.placement") << "roads 1\nroad " << bad;
        bool rejected = false;
        try {
            terraincook::RoadLayers::Read(dir, d.meta, 2);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        check(rejected, "reject invalid road source");
    }
}

void sourceResolution(const fs::path& dir) {
    using namespace tour::worldchannels;
    SourceGrid request;
    check(request.setWidth(4096) && request.pitch(40960) == 10.f && request.setPitch(40960, 5.1f) &&
              request.width() == 8192 && !request.setWidth(1250) && !request.setWidth(9216) &&
              !request.setPitch(40960, std::numeric_limits<float>::quiet_NaN()) &&
              !request.setPitch(40960, 0) && request.width() == 8192,
          "stable source grid controls");
    fs::create_directory(dir);
    fixture(dir);
    Document d;
    d.load(dir);
    auto& r = d.resolution;
    check(setWorldPreset(r, "balanced") && r.Get(Surface::Coverage) == Resolution::Full &&
              r.Get(Surface::Height) == Resolution::Full &&
              r.Get(Surface::Navigation) == Resolution::Full &&
              r.Get(Surface::Density) == Resolution::Half &&
              r.Get(Surface::Ecotope) == Resolution::Half,
          "balanced keeps geometry, holes and navigation");
    check(setWorldPreset(r, "quarter") && !setWorldPreset(r, "invalid") &&
              r.Get(Surface::Height) == Resolution::Quarter &&
              r.Get(Surface::Coverage) == Resolution::Quarter,
          "presets clear previous overrides and reject unknown names");
    auto refuses = [](auto fn) {
        try {
            fn();
        } catch (const std::exception&) {
            return true;
        }
        return false;
    };
    check(refuses([&] { d.snapshotGrid({}, 0); }), "save shared settings before copying");
    d.save();
    tour::TerrainSource preview;
    std::string warning;
    LoadTerrainPreview(dir, preview, {}, warning, "art");
    smvk::terrain::TerrainHField cooked;
    std::vector<std::vector<uint8_t>> masks;
    LoadTerrainSource(dir, cooked, masks);
    check(preview.hfield.meta.hRes == 1024 && cooked.meta.hRes == 256 && d.grid.width() == 1024,
          "cook resolution never reindexes the editor sculpt surface");
    LoadTerrainPreview(dir, preview, {}, warning, "art", 512);
    check(preview.hfield.meta.hRes == 512 &&
              refuses([&] { LoadTerrainPreview(dir, preview, {}, warning, "art", 567); }),
          "only exact existing edit grids are preserved");
    const auto exactDir = dir / "exact";
    d.snapshotGrid({}, 0).write(exactDir);
    Document exact;
    exact.load(exactDir);
    const auto a = d.snapshotGrid({}, 0);
    const auto b = exact.snapshotGrid({}, 0);
    check(a.metaStamp == b.metaStamp && a.heightStamps == b.heightStamps &&
              a.maskStamps == b.maskStamps && a.paintStamp == b.paintStamp,
          "unsculpted same-grid copy preserves every source byte");
    const std::pair<uint32_t, uint16_t> sculpt[] = {{0, 64000}};
    check(d.grid.setWidth(2048) && refuses([&] { d.snapshotGrid(sculpt, 567); }),
          "incompatible sculpt grid rejected");
    d.snapshotGrid(sculpt, 512).write(dir / "old-grid");
    Document converted;
    converted.load(dir / "old-grid");
    check(converted.elevation({-255.875f, -255.875f}) == 64000 &&
              // At the sixth new texel centre, X blends 1/8 of the
              // edited neighbour with 7/8 of 3. Z clamps to the first row.
              converted.elevation({-254.625f, -255.625f}) == 8003 &&
              converted.elevation({-254.5f, 0}) == 3,
          "merge reduced-grid sculpt before resampling");
    auto copy = d.snapshotGrid(sculpt, 1024);
    check(refuses([&] { copy.write(dir); }), "no overwrite");
    copy.write(dir / "larger");
    Document up;
    up.load(dir / "larger");
    check(up.sourceWidth() == 2048 && up.grid.pitch(up.meta.worldSize) == .25f &&
              up.origin() == d.origin() && up.resolution == r && up.meta.worldSize == 512 &&
              up.sample({-30, 55}) == d.sample({-30, 55}) &&
              up.elevation({-255.875f, -255.875f}) == 64000 &&
              d.elevation({-255.75f, -255.75f}) == 0 && up.elevation({-.125f, 0}) == 511 &&
              up.elevation({.125f, 0}) == 512,
          "copy bakes current sculpt, respects source and filters through seams");
    up.grid.setWidth(1024);
    up.snapshotGrid({}, 0).write(dir / "smaller");
    Document down;
    down.load(dir / "smaller");
    check(down.sourceWidth() == 1024 && down.elevation({-.25f, 0}) == 511 &&
              down.elevation({.25f, 0}) == 512 && down.elevation({-255.75f, -255.75f}) == 49000,
          "area filter covers all four fine samples");
    auto nearest = d.originalGrid();
    nearest.metres = 1024;
    nearest.filter = Resample::Nearest;
    check(nearest.setMaskWidth(1024) && !nearest.setMaskWidth(1025), "whole mask tiles");
    d.grid = nearest;
    check(d.resizing(), "world and paint can resize without changing heights");
    d.snapshotGrid({}, 0).write(dir / "nearest");
    Document enlarged;
    enlarged.load(dir / "nearest");
    check(enlarged.meta.worldSize == 1024 && enlarged.origin() == glm::vec2(-512) &&
              enlarged.grid.maskWidth() == 1024 && enlarged.sourceWidth() == 1024 &&
              enlarged.sample({-510.5f, -510.5f}).a == 0 &&
              enlarged.sample({-509.5f, -510.5f}).a == 255 && enlarged.sample({.5f, .5f}).a == 0,
          "nearest preserves holes across mask tile boundaries");
    d.grid.filter = Resample::Bilinear;
    d.snapshotGrid({}, 0).write(dir / "bilinear");
    Document filtered;
    filtered.load(dir / "bilinear");
    check(filtered.sample({.5f, .5f}).a == 112 && filtered.sample({-.5f, .5f}).a == 207,
          "bilinear crosses mask tile seams");
    d.grid.metres = std::numeric_limits<float>::quiet_NaN();
    check(refuses([&] { d.snapshotGrid({}, 0); }), "nonfinite extent rejected");
    std::ofstream(dir / "h_00_00.png", std::ios::app | std::ios::binary) << "changed";
    check(refuses([&] { copy.write(dir / "stale"); }), "do not use stale height sources");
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
    {
        auto resized = doc->snapshotGrid({}, 0);
        resized.target.blocks = 4;
        resized.write(dir / "paint-up");
        Document enlarged;
        enlarged.load(dir / "paint-up");
        for (auto p : {glm::vec2{-.5f, -.5f}, glm::vec2{.5f, .5f}, glm::vec2{100.5f, -70.5f}})
            check(enlarged.painted(p) == doc->painted(p),
                  "resize preserves palette IDs and weights");
    }
    Panel panel;
    const auto* mapDocument = doc.get();
    check(panel.attach(std::move(doc)), "open paint panel");
    {
        const auto rows = panel.gridChannels(nullptr);
        check(rows.size() == 9 && rows[0].id == "S0" && rows[0].precision == "UNORM16" &&
                  rows[1].packing == "RB > RGBA.RB" && rows[2].density(rows[2].width) == 1. &&
                  rows.back().id == "E2" && rows.back().name == "Wetland",
              "document lists storage and named palette rows");
    }
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {920, 720};
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    glm::vec3 target{};
    // The falloff graph is an inline control. Exercise it with real ImGui
    // mouse events and no popup or native window.
    const auto tipFrame = [&](float x, bool down) {
        io.AddMousePosEvent(x, 58);
        io.AddMouseButtonEvent(0, down);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize({320, 650});
        ImGui::Begin("Brush inspector", nullptr, ImGuiWindowFlags_NoDecoration);
        auto& b = panel.liveBrush();
        editor::brush::DrawTipControls(b.tip, false, b.radius, true, false, b.hardness);
        check(!ImGui::IsPopupOpen("Tip"), "brush footprint is inline");
        ImGui::End();
        ImGui::Render();
    };
    tipFrame(140, false);
    tipFrame(140, true);
    tipFrame(190, true);
    tipFrame(190, false);
    check(panel.liveBrush().tip.focus > .3f && panel.liveBrush().tip.focus < .7f,
          "inline footprint drag adjusts focal shift");
    panel.liveBrush().tip.focus = 0;
    auto layerFrame = [&](bool down) {
        io.AddMousePosEvent(370, 16);
        io.AddMouseButtonEvent(0, down);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize({915, 108});
        ImGui::Begin("Channels", nullptr, ImGuiWindowFlags_NoDecoration);
        panel.layerPicker(nullptr, dir);
        ImGui::End();
        ImGui::Render();
    };
    check(panel.opacity() == 1, "new map opens at full channel opacity");
    layerFrame(false);
    layerFrame(true);
    layerFrame(false);
    check(panel.opacity() > 0 && panel.opacity() < 1, "map opacity remains adjustable");
    panel.selectMap(false);
    panel.selectMap(true);
    check(panel.opacity() == 1, "reopening Channels restores 100 percent opacity");
    auto draw = [&](float pressure) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize({800, 640});
        ImGui::Begin("Map", nullptr, ImGuiWindowFlags_NoDecoration);
        const auto axes = tour::ui::CurrentPen().value_or(tour::ui::PenSample{pressure});
        std::string readout;
        panel.draw(target, tour::worldmap::Command::None, readout, axes, true, true);
        ImGui::End();
        ImGui::Render();
    };
    auto frame = [&](float x, bool down, float y = 520, float pressure = 1.f) {
        io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
        io.AddMousePosEvent(x, y);
        io.AddMouseButtonEvent(0, down);
        draw(pressure);
    };
    // The final cursor is separate from the 64 intermediate samples.
    // Thinning must retain the full budget and still observe every exit.
    for (const int moves : {65, 66, 131, 301}) {
        for (int i = 1; i <= moves; ++i)
            io.AddMousePosEvent(i == 117 ? 900.f : float(i), 300);
        ImGui::NewFrame();
        tour::worldmap::State state;
        state.view.scale = 1;
        tour::worldmap::Canvas canvas{state, nullptr, {0, 0}, {800, 640}};
        canvas.cursor = canvas.world(canvas.mouse);
        canvas.hovered = true;
        int contacts = 0, gaps = 0;
        glm::vec2 last{};
        editor::MapStroke(
            canvas,
            canvas.visible(),
            true,
            {},
            [&](glm::vec2 point, auto) {
                check(!contacts || point.x > last.x, "thinned trail stays in order");
                ++contacts;
                last = point;
            },
            [&] { ++gaps; });
        check(last == canvas.cursor && contacts == 65 && gaps == int(moves > 117),
              "motion budget retains the final cursor and observes skipped exits");
        ImGui::Render();
    }
    frame(400, false);
    // Compare every terrain texel after drawing the bend over four frames
    // and after delivering the same motion and release in one frame.
    auto snapshot = [&] {
        std::vector<Pixel> values;
        for (int z = -256; z < 256; ++z)
            for (int x = -256; x < 256; ++x)
                values.push_back(mapDocument->sample({x + .5f, z + .5f}));
        return values;
    };
    const auto savedTip = panel.liveBrush();
    const auto untouched = snapshot();
    panel.liveBrush().mode = Mode::Smooth;
    panel.liveBrush().channels.densityTarget = .97f;
    io.AddKeyEvent(ImGuiMod_Alt, true);
    frame(400, false);
    frame(400, true);
    io.AddKeyEvent(ImGuiMod_Alt, false);
    frame(420, true);
    frame(420, false);
    check(snapshot() == untouched && !panel.dirty() && panel.liveBrush().mode == Mode::Smooth &&
              panel.liveBrush().channels.densityTarget == 77.f / 255.f,
          "temporary Alt sampling keeps mode and suppresses trailing contacts");
    panel.liveBrush() = savedTip;
    frame(400, true);
    frame(480, true, 340);
    frame(560, true, 400);
    frame(600, false);
    const auto curve = snapshot();
    check(panel.undo() && !panel.dirty(), "one undo restores the curve");
    frame(400, false);
    io.AddMousePosEvent(480, 340); // Hover motion before the press is not part of the path.
    frame(400, true);
    io.AddMousePosEvent(480, 340);
    io.AddMousePosEvent(560, 400);
    frame(600, false);
    check(snapshot() == curve && panel.undo() && !panel.dirty(),
          "batched mouse motion preserves bends and one undo entry");
    // A full drag with 64 contacts should be identical when unrelated
    // events share its release frame. The first sharp corner is short
    // enough to disappear if the input budget drops every other point.
    const auto fullTrail = [&](bool viewportEvents) {
        frame(400, false);
        frame(400, true);
        for (int i = 1; i < 63; ++i) {
            if (viewportEvents && i == 2) {
                io.AddMouseViewportEvent(ImGui::GetMainViewport()->ID);
                io.AddMouseViewportEvent(0);
            }
            io.AddMousePosEvent(400.f + 3.f * i, i == 2 ? 340.f : 520.f);
        }
        frame(600, false);
        auto result = snapshot();
        check(panel.undo() && !panel.dirty(), "one undo restores the 64-contact drag");
        return result;
    };
    // A modifier arriving after the motion in the same frame used to
    // change the entire trail, including contacts before the key event.
    for (auto mod : {ImGuiMod_Ctrl, ImGuiMod_Shift}) {
        auto drag = [&](bool delayed) {
            frame(400, false);
            frame(400, true);
            io.AddMousePosEvent(440, 450);
            io.AddMousePosEvent(500, 360);
            if (!delayed)
                draw(1);
            io.AddKeyEvent(ImGuiKey(mod), true);
            draw(1);
            frame(580, true, 500);
            frame(600, false);
            io.AddKeyEvent(ImGuiKey(mod), false);
            draw(1);
            auto result = snapshot();
            check(panel.undo() && !panel.dirty(), "undo modified drag");
            return result;
        };
        const auto separate = drag(false);
        check(drag(true) == separate, "map modifier cannot change earlier motion");
    }
    const auto fullCurve = fullTrail(false);
    check(fullTrail(true) == fullCurve, "viewport events do not thin a full brush trail");

    frame(400, false);
    frame(400, true);
    frame(900, true, 400); // Outside the 800-pixel map window.
    frame(600, false);
    const auto broken = snapshot();
    check(panel.undo() && !panel.dirty(), "one undo restores the broken path");
    frame(400, false);
    frame(400, true);
    io.AddMousePosEvent(900, 400);
    frame(600, false);
    check(snapshot() == broken && panel.undo() && !panel.dirty(),
          "a queued canvas exit does not bridge the gap");

    frame(400, false);
    frame(400, true);
    frame(480, true, 340);
    frame(900, false);
    const auto exit = snapshot();
    check(panel.undo() && !panel.dirty(), "one undo after releasing outside the map");
    frame(400, false);
    frame(400, true);
    io.AddMousePosEvent(480, 340);
    frame(900, false);
    check(snapshot() == exit && panel.undo() && !panel.dirty(),
          "a queued canvas exit preserves motion up to the edge");

    // A stroke may already have left proximity by the time the editor
    // draws the press. Compare each texel with a frame per contact.
    frame(400, false);
    frame(400, true, 520, .25f);
    frame(480, true, 340, .75f);
    frame(560, true, 400, .35f);
    frame(600, false, 520, .9f);
    const auto tapered = snapshot();
    check(tapered != curve && panel.undo() && !panel.dirty(), "pressure changes the stroke");
    using namespace editor::pen_sim;
    constexpr auto touch = InRange | Tip;
    const Canvas tablet{0, 0, 0, 1000, 1000};
    Report previous;
    auto sendPen = [&](const Report& report) {
        check(tablet.send(previous,
                          report,
                          [](SDL_Event event) { return smvk::ImGuiOverlay::ProcessEvent(&event); }),
              "overlay handles stylus input");
        previous = report;
    };
    sendPen({InRange, 4000, 5200});
    sendPen({touch, 4000, 5200, 250, 10, -10});
    sendPen({touch, 4800, 3400, 750, 20, -28});
    sendPen({touch, 5600, 4000, 350, -42, 15});
    sendPen({touch, 6000, 5200, 900, 15, 12});
    sendPen({InRange, 6000, 5200}); // Zero pressure after pen-up at the same pixel.
    sendPen({});
    draw(0.f); // ImGui consumes the press now, the release on the next frame.
    draw(0.f);
    check(snapshot() == tapered && panel.undo() && !panel.dirty(),
          "queued pen path keeps per-contact pressure after lift");

    frame(540, false);
    frame(540, true);
    frame(540, false);
    check(panel.dirty(), "paint before erasing");
    const auto marked = snapshot();
    io.AddKeyEvent(ImGuiMod_Ctrl, true);
    frame(540, true);
    frame(540, false);
    io.AddKeyEvent(ImGuiMod_Ctrl, false);
    frame(540, false);
    const auto restored = snapshot();
    check(restored != marked && panel.undo() && snapshot() == marked, "Ctrl restores terrain");
    sendPen({InRange, 5400, 5200});
    sendPen({touch | Inverted, 5400, 5200, 1000});
    sendPen({InRange | Inverted, 5400, 5200});
    sendPen({});
    draw(0.f);
    draw(0.f);
    check(snapshot() == restored && panel.undo() && snapshot() == marked,
          "eraser uses the same restore and undo as Ctrl");
    sendPen({InRange, 5400, 5200});
    sendPen({touch | Inverted, 5400, 5200, 1000});
    draw(1.f);
    draw(1.f); // Held pen, no new SDL events.
    check(tour::ui::CurrentPen() && tour::ui::CurrentPen()->eraser &&
              tour::ui::CurrentPen()->pressure == 1.f && snapshot() == restored,
          "stationary inverted tip keeps its axes and restore operation");
    sendPen({});
    draw(1.f);
    check(!tour::ui::CurrentPen() && panel.undo() && snapshot() == marked && panel.undo() &&
              !panel.dirty(),
          "leaving a panel releases the pen and ends one gesture");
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
    // Interleave a separate viewport stroke with real ImGui map frames.
    // A press outside the map used to drop its interpolation anchor and
    // a release in the other window could commit the wrong transaction.
    const auto historyBefore = mapDocument->history().undo;
    const glm::vec2 firstHit{-50, 60};
    panel.paint(firstHit, 1, 1, false);
    frame(850, true);
    check(mapDocument->lastHit() == firstHit, "visible map preserves viewport spacing");
    frame(850, false);
    panel.deactivate();
    check(mapDocument->drawing() && mapDocument->lastHit() == firstHit,
          "map release or hide cannot finish a viewport stroke");
    panel.paint({50, 60}, 1, 1, false);
    panel.finishViewport(false);
    check(mapDocument->history().undo == historyBefore + 1,
          "both contacts use a single transaction");
    panel.bound(fs::absolute(dir))->undo();
    check(!panel.dirty(), "one undo restores the entire dual-view stroke");
    ImGui::SetWindowFocus("Map");
    frame(440, false);
    check(panel.focused(), "return focus to map for keyboard history");
    ImGui::NewFrame();
    ImGui::Begin("World Channels");
    check(panel.bindScene(fs::absolute(dir)), "channel view shares the map source");
    panel.channelControls({0, 0}, false);
    // Programmatic contacts, including TCP, must never read local hotkeys.
    const bool previousCtrl = io.KeyCtrl;
    io.KeyCtrl = true;
    panel.paint({-50, 60}, 1, 1, false);
    io.KeyCtrl = previousCtrl;
    panel.finishViewport(false);
    check(panel.dirty(), "viewport channel gesture modifies the shared source");
    auto* bound = panel.bound(fs::absolute(dir));
    bound->undo();
    check(!panel.dirty(), "a single undo restores all viewport dabs");
    panel.paint({-50, 60}, 1, 1, false);
    panel.finishViewport(true);
    check(!panel.dirty(), "viewport cancel restores touched tiles");
    check(bound->maxBrushRadius() == 256, "shared map and inspector radius limit");
    const glm::vec2 contact{-50, 60};
    const auto original = bound->sample(contact);
    panel.paintOnly(1);
    auto& tip = panel.liveBrush();
    tip.flow = tip.hardness = 1.f;
    tip.channels.densityTarget = .8f;
    using tour::worldchannels::Surface;
    check(editor::brush::ScalarMasks().Register(
              "test.boost", "Boost density", [](float v, float) noexcept { return v * 1.5f; }),
          "register an extra project operation");
    const auto initialOp = panel.operation(Surface::Density);
    check(initialOp && initialOp->key == "set" && initialOp->active &&
              !panel.operation(Surface::Density, initialOp->count) &&
              !panel.operation(Surface::Navigation),
          "operation catalog rejects out-of-range and non-mask surfaces");
    bool found = false;
    for (size_t i = 0; i < initialOp->count; ++i) {
        const auto op = panel.operation(Surface::Density, i);
        found |= op && op->key == "test.boost" && op->label == "Boost density" && !op->active;
    }
    check(found && panel.selectOperation(Surface::Density, "test.boost") &&
              !panel.selectOperation(Surface::Density, "remove") &&
              !panel.selectOperation(Surface::Ecotope, "test.boost") &&
              !panel.selectOperation(Surface::Height, "set") &&
              panel.operation(Surface::Density)->key == "test.boost" &&
              panel.operation(Surface::Coverage)->key == "set" &&
              panel.operation(Surface::Ecotope)->key == "blend" && !panel.dirty(),
          "registered operations are typed, independent and leave masks alone");
    panel.paint(contact, 1, 1, false);
    check(!panel.selectOperation(Surface::Density, "add"),
          "an operation cannot change during a gesture");
    panel.finishViewport(true);
    check(panel.selectOperation(Surface::Density, "set") && !panel.dirty(),
          "switching after cancellation keeps the mask untouched");
    panel.paint(contact, 1, 1, false);
    panel.finishViewport(false);
    const auto painted = bound->sample(contact);
    check(panel.previewChannel() == 1 && painted.g == 204 && original.g != 204 &&
              painted.r == original.r && painted.b == original.b && painted.a == original.a,
          "density only preserves the other three lanes");
    panel.paintOnly(2);
    tip.channels.coverageTarget = .75f;
    panel.paint(contact, 1, 1, false);
    panel.finishViewport(false);
    const auto coverage = bound->sample(contact);
    check(coverage.a == 191 && coverage.g == painted.g && coverage.r == painted.r &&
              coverage.b == painted.b,
          "coverage only preserves the other three lanes");
    check(panel.undo() && bound->sample(contact) == painted && panel.undo() &&
              bound->sample(contact) == original && !panel.dirty(),
          "independent channel edits roll back in order");
    // No intermediate draw of the map or the inspector to reset input.
    panel.paint(contact, 1, 1, false);
    panel.finishViewport(false);
    check(bound->sample(contact).a == 191 && panel.undo() && !panel.dirty(),
          "next viewport contact after idle map undo is not swallowed");
    panel.paintOnly(0);
    tip.mode = Mode::Smooth;
    panel.togglePick();
    check(panel.cancel() && !panel.pickingSample(), "escape disarms eyedropper");
    panel.togglePick();
    check(panel.selectRows(1, 2, .25f) && tip.mode == Mode::Paint && !panel.pickingSample(),
          "choosing a blend exits picking and smoothing");
    check(!panel.selectRows(2, 3, 0) && !panel.selectRows(-1) && !panel.selectRows(1, 2, 1.2f),
          "reject invalid ecotope rows before changing the active blend");
    panel.paint(contact, 1, 1, false);
    check(!panel.selectRows(0), "cannot switch rows during a stroke");
    panel.finishViewport(false);
    const auto rows = bound->painted(contact);
    panel.setWeights(.5f, .75f, 0);
    panel.setTargets(.9f, .25f);
    check(!panel.pick({-10000, 0}) && tip.channels.densityTarget == .9f,
          "outside pick leaves the active brush intact");
    panel.togglePick();
    panel.paint(contact, 1, 1, false);
    panel.paint(contact + glm::vec2(60, 0), 1, 1, false);
    panel.finishViewport(false);
    check(!panel.pickingSample() && bound->lastStrokeTiles() == 0 && tip.channels.picked == rows &&
              tip.channels.densityTarget == original.g / 255.f &&
              tip.channels.coverageTarget == original.a / 255.f && tip.channels.ecotope == .5f &&
              tip.channels.density == .75f && tip.channels.coverage == 0,
          "one-shot picker changes targets, preserves locks and suppresses trailing contacts");
    check(rows.index[0] == 1 && rows.weight[0] == 191 && rows.index[1] == 2 &&
              rows.weight[1] == 64 && panel.undo() && bound->sample(contact) == original,
          "selected ecotope rows paint normalized weights and undo");
    check(panel.selectRows(0) && tip.channels.second == -1 && tip.channels.blend == 0,
          "single row clears the secondary target");
    ImGui::End();
    ImGui::Render();
    ImGui::DestroyContext();
}

void sparseWeights() {
    // Independent ranking and rounding oracle for both packers. Include
    // ties, sparse high IDs, duplicate contributors and a fifth row.
    EcotopeTable::Weights tied;
    tied.w[2] = tied.w[3] = tied.w[23] = tied.w[29] = 10.5f;
    tied.w[18] = 21.f;
    check(tied.Pack() == EcotopeMix{{18, 3, 2, 23}, {25, 13, 12, 13}},
          "preserve imported ordering when a high weight displaces a tie");
    std::mt19937 rng(292);
    editor::brush::MaskProgram program;
    program.palette = editor::brush::PaletteMasks().Find("underpaint")->impl;
    EcotopeMix prior{};
    for (unsigned trial = 0; trial < 24000; ++trial) {
        EcotopeTable::Weights weights;
        uint32_t bits = 0;
        for (unsigned n = 0; n < trial % 10; ++n) {
            unsigned id = rng() % EcotopeTable::Capacity;
            bits |= 1u << id;
            weights.w[id] += trial % 3 == 0 ? 10.5f : float(rng() % 25600) / 100.f;
        }
        if (trial < 3) {
            weights.w[31] = trial == 1 ? .5f : std::nextafter(.5f, trial == 0 ? 0.f : 1.f);
            bits |= 1u << 31;
        }
        float sum = 0;
        std::vector<uint8_t> ids;
        for (unsigned i = 0; i < weights.w.size(); ++i)
            if (weights.w[i] > 0) {
                sum += weights.w[i];
                ids.push_back(uint8_t(i));
            }
        std::stable_sort(
            ids.begin(), ids.end(), [&](auto a, auto b) { return weights.w[a] > weights.w[b]; });
        ids.resize(std::min<size_t>(4, ids.size()));
        float top = 0, running = 0;
        for (auto id : ids)
            top += weights.w[id];
        // The existing four-slot insertion algorithm can displace an
        // earlier equal row when a heavier one arrives. Rank by weight,
        // verify distinct IDs, then require byte-exact dense/sparse ties.
        const auto dense = weights.Pack();
        EcotopeMix expected;
        uint32_t seen = 0;
        unsigned prev = 0;
        for (size_t j = 0; j < ids.size(); ++j) {
            const unsigned id = dense.index[j];
            check(id < weights.w.size() && !(seen & (1u << id)) &&
                      weights.w[id] == weights.w[ids[j]],
                  "packed ID has the correct rank");
            seen |= 1u << id;
            expected.index[j] = uint8_t(id);
            running += weights.w[ids[j]];
            unsigned next = unsigned(std::lround(std::min(255.f, sum) * (running / top)));
            expected.weight[j] = uint8_t(next - prev);
            prev = next;
        }
        check(dense == expected && weights.PackRows(bits) == expected &&
                  weights.PackRows(bits | 0xFFA0u) == expected,
              "sparse row ranking and rounding");

        // Use the previous trial as the current paint. This crosses the
        // four-contributor limit in both directions. Compare floats before
        // applying flow, which could otherwise hide a different destination.
        program.selected = {};
        program.selected.Add(dense, 1.f);
        uint32_t rows = 0;
        for (const auto& mix : {prior, dense})
            for (size_t i = 0; i < mix.weight.size(); ++i)
                if (mix.weight[i])
                    rows |= 1u << mix.index[i];
        const auto full = program.destination(prior, EcotopeTable::Capacity);
        const auto sparse = program.destination(prior, EcotopeTable::Capacity, rows);
        check(sparse.w == full.w, "sparse underpaint agrees with a full capacity check");
        prior = dense;
    }
}

void wideBrush(const fs::path& dir) {
    // Force a serial reference through a project operation with the same
    // math as Blend. Project callbacks must stay on the calling thread.
    using namespace tour::worldchannels;
    static const auto owner = std::this_thread::get_id();
    static std::atomic<bool> wrongThread{false};
    check(editor::brush::PaletteMasks().Register(
              "test.serial",
              "Serial reference",
              [](const EcotopeMix&, EcotopeTable::Weights&) noexcept {
                  if (std::this_thread::get_id() != owner)
                      wrongThread = true;
              }),
          "register serial palette");
    struct State {
        Document doc;
        std::vector<std::vector<uint8_t>> masks{4};
        std::vector<editor::ecotope::MaskRevision> revisions;
        std::vector<uint32_t> changed;
        size_t publish() {
            return doc.publish(masks, doc.resolution, revisions, changed);
        }
    } wide, reference;
    for (auto* s : {&wide, &reference}) {
        auto& d = s->doc;
        d.load(dir);
        d.ecotopes.rows = {{"Base", 0, 0}, {"Heath", 255, 0}, {"Wetland", 0, 255}};
        d.ecotopes.foundation = {0, 1, 2};
        d.resolution.overrides[size_t(Surface::Ecotope)] = Resolution::Half;
        d.resolution.overrides[size_t(Surface::Density)] = Resolution::Quarter;
        check(s->publish() == 4, "initial wide brush masks");
    }
    // A zoomed map unprojects the same clicks a few floating-point units
    // short of the ideal world distance. An exact TCP line should paint
    // the same endpoint, without a second dab from holding the button.
    Brush line;
    line.radius = 100;
    line.spacing = .25f;
    line.flow = .35f;
    line.hardness = .55f;
    line.channels.ecotope = 0;
    line.channels.density = 1;
    line.channels.densityTarget = .8f;
    {
        auto checkDab = [&](Brush tip, glm::vec2 p) {
            auto& doc = wide.doc;
            const auto v = doc.previewRevision();
            const auto history = doc.history();
            const auto old = doc.sample(p);
            const auto rows = doc.painted(p);
            const auto forecast = doc.footprint(p, tip);
            check(
                forecast.state == DabPreview::State::Ready && !doc.drawing() &&
                    doc.sample(p) == old && doc.painted(p) == rows && doc.previewRevision() == v &&
                    doc.history().undo == history.undo && doc.history().redo == history.redo,
                "read-only brush footprint leaves the source, publish revision and history intact");
            auto diff = [&](int x, int z) {
                const auto point = doc.origin() + (glm::vec2(x, z) + .5f) * doc.pitch();
                return std::pair(doc.sample(point), doc.painted(point));
            };
            std::vector<std::pair<Document::Pixel, EcotopeMix>> before;
            const int size = 2 * Document::side;
            for (int z = 0; z < size; ++z)
                for (int x = 0; x < size; ++x)
                    before.push_back(diff(x, z));
            doc.stroke(p, tip);
            doc.finish();
            unsigned changed = 0, density = 0, coverage = 0, ecotope = 0, holes = 0, filled = 0;
            for (int z = 0; z < size; ++z)
                for (int x = 0; x < size; ++x) {
                    const auto [pixel, painted] = diff(x, z);
                    const auto& [prior, mix] = before[z * size + x];
                    changed += pixel != prior || mix != painted;
                    density += prior.g != pixel.g;
                    coverage += prior.a != pixel.a;
                    ecotope += prior.r != pixel.r || prior.b != pixel.b || mix != painted;
                    holes += prior.a >= 128 && pixel.a < 128;
                    filled += prior.a < 128 && pixel.a >= 128;
                }
            check(forecast.changed == changed && forecast.tiles == doc.lastStrokeTiles() &&
                      forecast.pixel == doc.sample(p) && forecast.mix == doc.painted(p) &&
                      forecast.density == density && forecast.coverage == coverage &&
                      forecast.ecotope == ecotope && forecast.holes == holes &&
                      forecast.filled == filled,
                  "predicted dab matches the changed cells, channels, holes and tile history");
            return forecast;
        };
        auto tip = line;
        tip.hardness = tip.flow = 1;
        tip.channels.coverage = tip.channels.ecotope = 1;
        tip.channels.useRows(1);
        tip.channels.coverageTarget = .1f;
        const auto cut = checkDab(tip, {0, 0});
        check(cut.tiles == 4 && cut.holes > 0, "wide preview crosses four tiles and cuts holes");
        tip.mode = Mode::Smooth;
        checkDab(tip, {70, 70});
        tip.mode = Mode::Restore;
        check(checkDab(tip, {0, 0}).filled > 0, "restore preview counts filled holes");
        while (wide.doc.canUndo())
            wide.doc.undo();
        tip.mode = Mode::Paint;
        tip.radius = 129.f * wide.doc.pitch();
        check(wide.doc.footprint({0, 0}, tip).state == DabPreview::State::TooLarge,
              "oversized previews never report a partial count");
        tip.radius = 10;
        tip.channels.ecotopeOp = "test.serial";
        check(wide.doc.footprint({0, 0}, tip).state == DabPreview::State::Unsupported,
              "project callbacks with side effects are not used in previews");
        tip.channels.ecotope = 0;
        checkDab(tip, wide.doc.origin());
        if (wide.doc.canUndo())
            wide.doc.undo();
        // Compare a mixed parallel evaluation with the same callbacks
        // explicitly restricted to the editor thread, down to every tile.
        const auto underpaint = editor::brush::PaletteMasks().Find("underpaint")->impl;
        check(editor::brush::PaletteMasks().Register(
                  "test.preview", "Preview", underpaint, tour::brush::Evaluation::Preview),
              "register a deterministic editor-thread-only preview");
        tip.radius = 128 * wide.doc.pitch();
        tip.channels.ecotope = .75f;
        tip.channels.ecotopeOp = "test.preview";
        tip.channels.densityOp = "add";
        tip.channels.coverageOp = "multiply";
        editor::brush::MaskProgram program;
        check(program.bind(tip.channels, wide.doc.ecotopes, true) &&
                  program.evaluation == tour::brush::Evaluation::Preview,
              "an enabled thread-affine lane keeps a mixed brush on the editor thread");
        const auto serial = checkDab(tip, {0, 0});
        const auto compareSource = [&](auto visit) {
            for (int z = -256; z < 256; ++z)
                for (int x = -256; x < 256; ++x) {
                    const glm::vec2 p(x + .5f, z + .5f);
                    visit(std::pair(wide.doc.sample(p), wide.doc.painted(p)));
                }
        };
        std::vector<std::pair<Document::Pixel, EcotopeMix>> expected;
        compareSource([&](auto v) { expected.push_back(v); });
        wide.publish();
        const auto packed = wide.masks;
        wide.doc.undo();
        tip.channels.ecotopeOp = "underpaint";
        check(program.bind(tip.channels, wide.doc.ecotopes, true) &&
                  program.evaluation == tour::brush::Evaluation::Parallel,
              "all active operations permit parallel evaluation");
        const auto concurrent = checkDab(tip, {0, 0});
        size_t ordinal = 0;
        compareSource([&](auto v) {
            check(v == expected.at(ordinal++), "serial and parallel mixed source cells match");
        });
        wide.publish();
        check(serial.changed == concurrent.changed && serial.tiles == concurrent.tiles &&
                  serial.holes == concurrent.holes && wide.masks == packed,
              "mixed preview and all packed tiles match the serial reference");
        // The second dab crosses the existing mixed rows. Holes, the
        // untouched end of each row and disabled planes must survive a
        // complete row commit and the corresponding sparse history patch.
        auto over = tip;
        over.channels.coverage = 0;
        over.channels.useRows(2);
        over.channels.ecotopeOp = "blend";
        over.channels.densityOp = "add";
        const auto second = checkDab(over, {92, 0});
        check(second.ecotope && second.density && !second.coverage,
              "an offset dab touches both planes without filling the prior holes");
        wide.publish();
        const auto layered = wide.masks;
        wide.doc.undo();
        wide.publish();
        ordinal = 0;
        compareSource([&](auto v) {
            check(v == expected.at(ordinal++), "partial rows preserve palette entries and holes");
        });
        check(wide.masks == packed, "partial row undo matches the first dab");
        wide.doc.redo();
        wide.publish();
        check(wide.masks == layered && layered != packed, "partial row redo restores both planes");
        wide.doc.undo();
        wide.doc.undo();
        wide.publish();
        check(wide.masks == reference.masks, "mixed brush undo restores every packed tile");
    }
    const auto revision = wide.doc.previewRevision();
    for (int i = 0; i <= 12; ++i) {
        const float x = -191.5f + 25.f * i;
        wide.doc.stroke({std::nextafter(x, 0.f), -200.5f}, line);
        check(wide.doc.previewRevision() == revision + i + 1,
              "unprojected contact at spacing boundary emits one dab");
    }
    reference.doc.stroke({-191.5f, -200.5f}, line);
    reference.doc.stroke({108.5f, -200.5f}, line);
    const auto end = *wide.doc.lastHit();
    wide.doc.stroke(end, line);
    wide.doc.stroke(end + glm::vec2(24.99f, 0), line);
    check(wide.doc.previewRevision() == revision + 13 &&
              wide.doc.sample(end) == reference.doc.sample(end),
          "short or stationary contact does not add a dab");
    wide.doc.stroke(end + glm::vec2(25.f, 0), line);
    check(wide.doc.previewRevision() == revision + 14, "spacing carries across short contacts");
    wide.doc.cancel();
    reference.doc.cancel();
    const auto original = wide.masks;
    Brush brush;
    brush.radius = 208;
    brush.flow = .61f;
    brush.spacing = .18f;
    brush.tip.profile = tour::brush::Profile::Bell;
    brush.channels.first = 1;
    brush.channels.second = 2;
    brush.channels.blend = .35f;
    brush.channels.density = .7f;
    brush.channels.densityTarget = .9f;
    brush.channels.coverage = .6f;
    brush.channels.coverageTarget = .6f;
    auto compare = [&] {
        wide.publish();
        reference.publish();
        check(!wrongThread && wide.masks == reference.masks && wide.changed == reference.changed &&
                  std::is_sorted(wide.changed.begin(), wide.changed.end()),
              "serial and wide brush publication match");
        for (int z = -256; z < 256; ++z)
            for (int x = -256; x < 256; ++x) {
                const glm::vec2 p(x + .5f, z + .5f);
                check(wide.doc.painted(p) == reference.doc.painted(p) &&
                          wide.doc.sample(p) == reference.doc.sample(p),
                      "serial and wide raw ecotope and pixel samples match");
            }
    };
    for (const auto p : {glm::vec2(-52, -43), glm::vec2(65, 36)}) {
        brush.channels.ecotopeOp = "blend";
        wide.doc.stroke(p, brush);
        brush.channels.ecotopeOp = "test.serial";
        reference.doc.stroke(p, brush);
        compare();
    }
    const auto painted = wide.masks;
    check(painted != original && wide.changed.size() == 4, "wide stroke crosses all seams");
    wide.doc.finish();
    reference.doc.finish();
    check(wide.doc.lastStrokeTiles() == 4, "stroke counts unique tiles");
    wide.doc.undo();
    reference.doc.undo();
    compare();
    check(wide.masks == original, "wide undo exact");
    wide.doc.redo();
    reference.doc.redo();
    compare();
    brush.mode = Mode::Smooth;
    wide.doc.stroke({0, 0}, brush);
    wide.publish();
    wide.doc.cancel();
    wide.publish();
    check(wide.masks == painted && wide.doc.dirtyCount() == 4, "wide smooth cancel exact");

    // A new stroke on a dirty tile still needs an undo. A subsequent
    // stroke entirely excluded by a filter must not claim that edit.
    Brush dab;
    dab.channels.useRows(0);
    dab.radius = 45.f;
    wide.doc.stroke({-120, -120}, dab);
    wide.doc.finish();
    check(wide.doc.lastStrokeTiles() == 1 && wide.doc.dirtyCount() == 4,
          "an already dirty tile can receive another edit");
    dab.filterHeight = true;
    dab.low = dab.high = 1.e8f;
    wide.doc.stroke({-120, -120}, dab);
    wide.doc.finish();
    check(wide.doc.lastStrokeTiles() == 0 && wide.doc.dirtyCount() == 4,
          "filtered stroke did not commit or repeat a stale count");
    wide.doc.undo();
    compare();
    check(wide.masks == painted, "only one undo was necessary");

    // A reference with a permissive height filter evaluates one dab at a
    // time. Check every source pixel, paint tuple, packed tile and revision
    // across a diagonal drag, then reverse.
    auto sweep = [&](Brush tip) {
        auto single = tip;
        single.filterHeight = true;
        const auto start = wide.doc.previewRevision();
        const auto baseline = reference.doc.previewRevision();
        for (const auto p : {glm::vec2(-255, -232), glm::vec2(245, 204), glm::vec2(-46, 79)}) {
            wide.doc.stroke(p, tip);
            reference.doc.stroke(p, single);
            compare();
            check(wide.doc.previewRevision() - start == reference.doc.previewRevision() - baseline,
                  "sweep keeps all spacing intervals");
        }
        wide.doc.cancel();
        reference.doc.cancel();
        compare();
        check(wide.masks == painted, "cancel restores the source across all batches");
    };
    // OS motion can arrive all at once. Follow a bend with a reversal,
    // a duplicate point and a stationary tail. Check one undo for the
    // entire gesture, including rotations and several row passes.
    const auto trail = [&](const Brush& tip) {
        const glm::vec2 points[] = {{-128, -122},
                                    {-124, -119},
                                    {-97, -99},
                                    {8, -122},
                                    {8, -122},
                                    {-46, 79},
                                    {33, 164},
                                    {112, 115},
                                    {112, 115}};
        const auto start = wide.doc.previewRevision();
        const auto baseline = reference.doc.previewRevision();
        wide.doc.strokePath({}, tip);
        check(!wide.doc.drawing() && wide.doc.previewRevision() == start, "empty path ignored");
        wide.doc.strokePath(points, tip);
        for (auto p : points)
            reference.doc.stroke(p, tip);
        check(wide.doc.lastHit() == reference.doc.lastHit() &&
                  wide.doc.previewRevision() - start == reference.doc.previewRevision() - baseline,
              "grouped path keeps the spacing remainder and orientation changes");
        wide.doc.stroke({171, 90}, tip);
        reference.doc.stroke({171, 90}, tip);
        wide.doc.finish();
        reference.doc.finish();
        compare();
        check(wide.doc.lastStrokeTiles() > 0 &&
                  wide.doc.lastStrokeTiles() == reference.doc.lastStrokeTiles(),
              "grouped path edits the same tiles");
        wide.doc.undo();
        reference.doc.undo();
        compare();
        check(wide.masks == painted, "single undo restores the entire grouped path");
    };
    brush.mode = Mode::Paint;
    brush.channels.ecotopeOp = "blend";
    brush.radius = 54.f;
    brush.spacing = .18f;
    brush.hardness = .33f;
    brush.channels.coverageTarget = .08f;
    brush.channels.blend = .27f;
    sweep(brush);
    trail(brush);

    // Every intermediate contact must see the previous quantized mask,
    // including the point where coverage cuts a hole and locks density.
    // The reference in sweep() evaluates contacts one at a time.
    auto mixed = brush;
    mixed.channels.ecotopeOp = "underpaint";
    mixed.channels.densityOp = "add";
    mixed.channels.coverageOp = "multiply";
    mixed.channels.densityTarget = .2f;
    mixed.channels.coverageTarget = .75f;
    mixed.spacing = .1f;
    sweep(mixed);
    trail(mixed);
    // More than 500 overlapping contacts in one event. Exercise both the
    // stack limit and a reversal without dropping coverage or history.
    auto dense = mixed;
    dense.radius = 24.f;
    dense.spacing = .05f;
    sweep(dense);
    for (auto profile : {tour::brush::Profile::Bell,
                         tour::brush::Profile::Linear,
                         tour::brush::Profile::Plateau,
                         tour::brush::Profile::Crease}) {
        auto radial = mixed;
        radial.tip.profile = profile;
        radial.tip.focus = -.42f;
        radial.hardness = profile == tour::brush::Profile::Linear ? 1.f : .2f;
        sweep(radial);
    }
    mixed.channels.ecotopeOp = "remove";
    mixed.channels.densityOp = "subtract";
    mixed.channels.coverageOp = "max";
    sweep(mixed);
    mixed.channels.ecotope = 0;
    mixed.channels.densityOp = "min";
    mixed.channels.coverageOp = "add";
    sweep(mixed);

    // Project operations can opt in without a fast-path opcode. An
    // invalid scalar must leave its lane alone, even on a mixed brush.
    auto& scalars = editor::brush::ScalarMasks();
    check(scalars.Register(
              "test.boost_parallel",
              "Project boost",
              [](float v, float t) noexcept { return v + v * t; },
              tour::brush::Evaluation::Parallel) &&
              scalars.Register(
                  "test.invalid_parallel",
                  "Nonfinite",
                  [](float, float) noexcept { return std::numeric_limits<float>::infinity(); },
                  tour::brush::Evaluation::Parallel),
          "register project operations for batching");
    mixed.channels.densityOp = "test.boost_parallel";
    mixed.channels.coverageOp = "test.invalid_parallel";
    sweep(mixed);
    auto pattern = std::make_shared<tour::brush::Alpha>();
    for (size_t i = 0; i < pattern->pixels.size(); ++i)
        pattern->pixels[i] = uint8_t(i * 19 + i / 33);
    brush.tip.alpha = brush.tip.texture = pattern;
    brush.tip.invert = true;
    brush.tip.angle = -27;
    brush.tip.textureMeters = 47;
    brush.tip.profile = tour::brush::Profile::Plateau;
    brush.channels.coverageTarget = .88f;
    sweep(brush);
    trail(brush);
    auto angled = brush;
    angled.channels.ecotopeOp = "underpaint";
    angled.channels.densityOp = "multiply";
    angled.channels.coverageOp = "min";
    sweep(angled);
    trail(angled);
    auto smoothing = brush;
    smoothing.mode = Mode::Smooth;
    trail(smoothing);
    brush.channels.ecotope = 0;
    sweep(brush);
    brush.channels.ecotope = 1;
    brush.channels.density = brush.channels.coverage = 0;
    brush.channels.useSample({{1, 0, 2, 0}, {45, 98, 23, 0}});
    sweep(brush);
    brush.channels.useRows(2);
    sweep(brush);
    brush.channels.useSample({{2, 0, 0, 0}, {117, 0, 0, 0}});
    sweep(brush);
}

void patchHistory(const fs::path& dir) {
    fs::create_directory(dir);
    fixture(dir);
    Document doc;
    doc.load(dir);
    doc.ecotopes.rows = {{"Base", 0, 0}, {"Stone", 255, 0}, {"Grass", 0, 255}};
    Brush b;
    b.radius = 10;
    b.flow = b.hardness = 1;
    const glm::vec2 p(-1, -1), q(-102, -102);
    const auto base = doc.sample(p);
    auto dab = [&](glm::vec2 at) {
        doc.stroke(at, b);
        doc.finish();
    };
    // Small strokes near a four-way seam used to consume 3 MiB apiece.
    for (int i = 0; i < 128; ++i) {
        b.channels.useRows(1 + i % 2);
        dab({0, 0});
        check(doc.lastStrokeTiles() == 4, "overlap across all four corners");
    }
    const auto full = doc.history();
    check(full.undo == 128 && !full.redo && full.undoBytes < (8u << 20) && !full.redoBytes &&
              full.restoreBytes < (64u << 10),
          "four sparse corner blocks per gesture");
    doc.stroke(q, b);
    check(doc.history().restoreBytes > full.restoreBytes, "other blocks retain imported data");
    doc.cancel();
    check(doc.history().restoreBytes == full.restoreBytes,
          "cancel releases extra blocks on a dirty tile");
    for (int i = 127; i >= 0; --i) {
        check(doc.canUndo() && doc.painted(p).index[0] == 1 + i % 2,
              "history holds all 128 seam dabs");
        doc.undo();
    }
    check(!doc.canUndo() && !doc.dirtyCount() && doc.painted(p).Total() == 0 &&
              doc.sample(p) == base,
          "undo restores unpainted source");
    doc.stroke(q, b);
    doc.cancel();
    const auto undone = doc.history();
    check(undone.redo == 128 && !undone.undoBytes && undone.redoBytes == full.undoBytes &&
              !undone.restoreBytes && !doc.dirtyCount(),
          "cancel keeps redo and releases new blocks");
    for (int i = 0; i < 128; ++i) {
        doc.redo();
        check(doc.painted(p).index[0] == 1 + i % 2, "redo replays overlapping dabs in order");
    }
    check(doc.history().undoBytes == full.undoBytes && !doc.history().redoBytes,
          "redo restores the full gesture budget");
    doc.undo();
    const auto split = doc.history();
    check(split.redoBytes && split.undoBytes + split.redoBytes == full.undoBytes,
          "undo transfers only the last gesture's bytes");
    dab({0, 0});
    check(doc.history().undoBytes == full.undoBytes && !doc.history().redoBytes && !doc.canRedo(),
          "replacing the last dab discards the redo branch without charging it twice");
    // A stroke at another site on the same tile can modify the scalar
    // plane first, then the palette, while the history limit evicts the
    // first edit. Restore still refers to imported data across a save.
    b.channels.ecotope = 0;
    b.channels.density = 1;
    b.channels.densityTarget = 1;
    dab(q);
    const auto density = doc.sample(q);
    check(density.g == 255 && !doc.painted(q).Total(), "density without palette changes");
    b.channels.ecotope = 1;
    b.channels.density = 0;
    dab(q);
    doc.save();
    const auto edited = doc.sample(q);
    check(edited.b == 255 && edited.g == 255, "independent planes retained");
    doc.undo();
    check(doc.sample(q) == density, "undo palette leaves density");
    doc.undo();
    check(doc.sample(q) == base, "undo density restores imported pixel");
    doc.redo();
    doc.redo();
    check(doc.sample(q) == edited && !doc.dirtyCount(), "redo to saved revisions");
    b.mode = Mode::Restore;
    b.channels.density = 1;
    dab(q);
    dab(p);
    check(doc.sample(q) == base && doc.sample(p) == base && !doc.painted(p).Total(),
          "restore after history rollover and save");
    for (int i = 0; i < 128; ++i)
        doc.undo();
    check(!doc.canUndo() && doc.dirtyCount(), "history retains the most recent 128 gestures");
}

void restoreSource(const fs::path& dir) {
    fs::create_directory(dir);
    fixture(dir);
    // Source paint may be in authored order rather than sorted by weight.
    EcotopeTable table;
    table.rows = {{"Base", 0, 0}, {"Copper", 240, 0}, {"Cedar", 0, 185}};
    const EcotopeMix authored{{1, 0, 2, 0}, {25, 0, 75, 0}};
    const EcotopeTable::Tile tile(256 * 256, authored);
    const auto data = table.Encode(2, 256, [&](unsigned) -> const auto& { return tile; });
    std::ofstream(dir / EcotopeTable::File, std::ios::binary)
        .write(reinterpret_cast<const char*>(data.data()), data.size());
    Document doc;
    doc.load(dir);
    const glm::vec2 p(12, 12);
    const auto original = doc.sample(p);
    Brush b;
    b.radius = 20;
    b.flow = b.hardness = 1;
    b.channels.first = 0;
    doc.stroke(p, b);
    doc.finish();
    check(doc.painted(p).Total() == 255, "overwrite imported mix");
    b.mode = Mode::Restore;
    b.flow = .5f;
    doc.stroke(p, b);
    doc.finish();
    const auto partial = doc.painted(p);
    check(partial.Total() > 100 && partial.Total() < 255, "partial restore blends weights");
    b.flow = 1;
    doc.stroke(p, b);
    doc.finish();
    check(doc.sample(p) == original && doc.painted(p) == authored,
          "restore keeps original palette slot order");
    doc.undo();
    check(doc.painted(p) == partial, "undo recovers partial mix");
    doc.redo();
    doc.save();
    check(EcotopeTable::Read(dir) == data, "restored source round trips byte for byte");
}

void firstMeadowDab(const fs::path& dir) {
    fs::create_directory(dir);
    fixture(dir);
    Document doc;
    doc.load(dir);
    doc.ecotopes.rows = {{"Meadow", 0, 0}, {"Heath", 255, 0}, {"Wetland", 0, 255}};
    doc.ecotopes.foundation = {0, 1, 2};
    std::vector<std::vector<uint8_t>> masks(4);
    std::vector<editor::ecotope::MaskRevision> revisions;
    std::vector<uint32_t> changed;
    auto publish = [&] { return doc.publish(masks, doc.resolution, revisions, changed); };
    check(publish() == 4 && !publish(), "initialize clean meadow masks");
    const auto clean = masks;
    Brush brush;
    brush.radius = 8;
    brush.flow = brush.hardness = 1;
    brush.channels.first = 0;
    brush.channels.density = 1;
    brush.channels.densityTarget = 1;
    const glm::vec2 p(-65.5f, -20.5f);
    doc.stroke(p, brush);
    check(doc.painted(p).Total() == 255 && doc.sample(p).g == 255,
          "first meadow dab changes the document");
    check(publish() == 1 && changed.front() == 0 && masks != clean && !publish(),
          "first meadow dab publishes while held");
    const auto painted = masks;
    doc.finish();
    check(!publish(), "release without motion does not reupload");
    doc.undo();
    check(publish() == 1 && masks == clean, "undo first meadow dab");
    doc.redo();
    check(publish() == 1 && masks == painted, "redo first meadow dab");
}

void tileLoading(const fs::path& dir) {
    namespace t = smvk::terrain;
    fs::create_directory(dir);
    std::ofstream(dir / "terrain.meta")
        << "baseY=0\nrange=65535\nworldSize=1024\noriginX=0\noriginZ=0\nhTileSize=512\n"
           "hRes=1024\ngBlock=512\npacking=rg16\n";
    for (unsigned i = 0; i < 4; ++i) {
        const auto write = [&](const std::string& name, int side, Pixel value) {
            const std::vector<Pixel> tile(size_t(side) * side, value);
            check(stbi_write_png((dir / (name + ".png")).string().c_str(),
                                 side,
                                 side,
                                 4,
                                 tile.data(),
                                 side * 4) != 0,
                  "write tile");
        };
        write(t::HTileName(i % 2, i / 2), 1024, {1, i, 0, 255});
        write(t::STileName(i % 2, i / 2), 256, {0, i, 0, 255});
    }
    t::TerrainHField terrain;
    std::vector<std::vector<uint8_t>> masks;
    LoadTerrainSource(dir, terrain, masks);
    Document doc;
    doc.load(dir);
    check(terrain.valid() && masks.size() == 4 && !doc.dirtyCount(), "load two terrain grids");
    for (unsigned i = 0; i < 4; ++i) {
        const glm::vec2 p(256 + 512 * (i % 2), 256 + 512 * (i / 2));
        check(doc.elevation(p) == 256 + i && doc.sample(p).g == i &&
                  terrain.meta.ReadHeight(terrain.tiles[i].data(), 0) == 256 + i,
              "height tiles and mask slots preserve row order");
    }
    std::vector<std::vector<uint8_t>> packed(4);
    std::vector<MaskRevision> revisions;
    std::vector<uint32_t> changed;
    check(doc.publish(packed, doc.resolution, revisions, changed) == 4 && masks == packed,
          "map and scene agree on every packed tile");
    std::ofstream(dir / "m_01_01.png", std::ios::binary) << "broken";
    auto rejects = [](auto load) {
        try {
            load();
        } catch (const std::runtime_error& ex) {
            return std::string_view(ex.what()).find("m_01_01.png") != std::string_view::npos;
        }
        return false;
    };
    check(rejects([&] { Document{}.load(dir); }) &&
              rejects([&] { LoadTerrainSource(dir, terrain, masks); }),
          "both tile loaders surface a failed worker's file name");
}

void liveCanopyEdge(const fs::path& dir, tour::WorldPage* page) {
    fs::create_directory(dir);
    fixture(dir);
    std::ofstream(dir / "ecotopes.placement")
        << "ecotopes1\nrule grove 3\ncanopy oak\ncanopy reduced\n"
           "canopyMix 3 90 1 7\ncanopyEdgeMix 3 64 192 7 1\n";
    Document d;
    d.load(dir);
    d.ecotopes.rows = {{"One", 0, 0}, {"Two", 255, 0}, {"Three", 0, 255}, {"Stand", 0, 0}};
    d.ecotopes.foundation = {0, 1, 2};
    Brush b;
    b.radius = 64;
    b.hardness = b.flow = 1;
    b.channels.first = 3;
    b.channels.density = 1;
    b.channels.densityTarget = 64.f / 255;
    d.stroke({0, 0}, b);
    d.finish();
    d.save();
    tour::TerrainSource source;
    std::string warning;
    auto placement = LoadTerrainPreview(dir, source, {page}, warning, "art");
    check(placement && warning.empty(), "edge mix source binds both species");
    std::vector<MaskRevision> revisions;
    std::vector<uint32_t> changed;
    auto publish = [&] {
        return d.publish(source.masks, d.resolution, revisions, changed, placement.get());
    };
    check(publish() == 0 && placement->changedStands.empty(), "cold edge preview starts settled");
    const auto& c = *source.ecotopeCollections;
    auto corners = [&] {
        std::array<uint32_t, 4> words{};
        for (size_t i = 0; i < words.size(); ++i) {
            const size_t corner = (i & 1 ? 0 : 31) + (i & 2 ? 0 : 31 * 32);
            words[i] = c.tiles.at(i).stands.at(corner);
        }
        return words;
    };
    const auto initial = corners();
    const auto painted = d.painted({0, 0});
    const auto edges = source.masks;
    constexpr uint32_t tint = 90u << 24;
    check(std::all_of(initial.begin(), initial.end(), [](auto w) { return w == (tint | 7u | 8u); }),
          "four tile corners start with edge tickets");
    tour::CanopyInspection left, right, outside;
    check(tour::InspectCanopyPoint(source, {-.01f, 0}, left) &&
              tour::InspectCanopyPoint(source, {0, 0}, right) && left.tile.x == -1 &&
              right.tile.x == 0 && left.cell == 191 && right.cell == 0 &&
              left.candidate.id != right.candidate.id &&
              !tour::InspectCanopyPoint(source, {256, 0}, outside) &&
              !tour::InspectCanopyPoint(source, {NAN, 1}, outside),
          "canopy cell follows half-open ownership");
    b.channels.ecotope = 0;
    b.channels.densityTarget = 1;
    d.stroke({0, 0}, b);
    d.finish();
    check(d.painted({0, 0}) == painted && publish() == 4 && !placement->membershipChanged &&
              placement->changedStands == std::vector<uint32_t>{0, 1, 2, 3},
          "green-only seam updates four stands without asset churn");
    const auto interior = corners();
    tour::CanopyInspection next;
    check(std::all_of(
              interior.begin(), interior.end(), [](auto w) { return w == (tint | 1u | 56u); }) &&
              tour::InspectCanopyPoint(source, {0, 0}, next) &&
              next.candidate.id == right.candidate.id && next.candidate.xz == right.candidate.xz &&
              next.candidate.density > right.candidate.density &&
              next.candidate.draw == right.candidate.draw,
          "dense seam changes tickets and keeps jitter and random draw");
    d.undo();
    check(publish() == 4 && corners() == initial && source.masks == edges,
          "undo recovers edge stands");
    d.redo();
    check(publish() == 4 && corners() == interior, "redo recovers interior stands");
    d.save();
    tour::TerrainSource cold;
    check(LoadTerrainPreview(dir, cold, {page}, warning, "art") && cold.masks == source.masks,
          "saved green-only stroke reproduces live density");
    for (size_t i = 0; i < 4; ++i)
        check(cold.ecotopeCollections->tiles[i].stands == c.tiles[i].stands,
              "cold stand parity across the seam");
    check(!publish() && placement->changedStands.empty() && !placement->membershipChanged,
          "idle after save does not rebuild stands");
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
    std::vector<editor::ecotope::MaskRevision> revisions;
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
    // A project may nest content under a named directory. Verify the source
    // scene, its painted identities and all three canopy tiers without a pak.
    auto page = std::make_unique<tour::WorldPage>(nullptr);
    page->SetOfflineMode(true);
    auto& scene = page->m_hierarchy;
    const auto root = addNode(scene, -1, 0);
    for (const char* uri : {"art/oak", "art/reduced", "art/oct"}) {
        tour::MeshData triangle;
        triangle.vertices.resize(3);
        triangle.vertices[1].pos = {1, 0, 0};
        triangle.vertices[2].pos = {0, 1, 0};
        triangle.indices = {0, 1, 2};
        triangle.aabbMin = {0, 0, 0};
        triangle.aabbMax = {1, 1, 0};
        auto h = page->UploadMesh(triangle);
        page->RegisterMeshUri(uri, h);
        SetMesh(scene, addNode(scene, root, 1), h.index());
    }
    liveCanopyEdge(dir / "seam", page.get());
    std::ofstream(dir / "ecotopes.placement") << "ecotopes1\nrule grove 3\n"
                                                 "canopy oak reduced art/oct\ncanopyMix 3 100 1\n";
    tour::TerrainSource preview;
    std::string warning;
    auto placement = LoadTerrainPreview(dir, preview, {page.get()}, warning, "art");
    check(warning.empty() && preview.ecotopeCollections && preview.masks == masks &&
              preview.ecotopes == d.ecotopes &&
              preview.ecotopePaint.Sample((p.x + 256.f) / 512.f, (p.y + 256.f) / 512.f) == mix,
          "preview retains source identities");
    const auto& c = *preview.ecotopeCollections;
    check(c.tiles.size() == 4 && !c.tiles.front().stands.empty() && c.tiles.back().stands.empty() &&
              c.canopy.size() == 1 && c.assets[c.canopy.front()].uri == "art/oak" &&
              c.assets[c.canopyReduced.at(0)].uri == "art/reduced" &&
              c.assets[c.canopyOctahedral.at(0)].uri == "art/oct",
          "preview binds live mesh URIs");
    std::ofstream(dir / "world.effects") << R"({
        "version":2,
        "ecotopes":{"cliff":{"assets":"powder","mask":"altitude"}},
        "assetPalettes":{"powder":{"altitudeLine":1650}},
        "clouds":{"coverage":[[0,128],[255,128]],"convection":[[255,0],[128,0]]},
        "wind":{"grid":[[[0,5],[0,5]],[[0,5],[0,5]]]},
        "procedurals":["bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"]})";
    const auto graph = dir / "moved.procedural";
    std::ofstream(graph) << R"({"version":1,"nodes":[
        {"id":1,"type":"WaveSpray","xy":[0,0],"values":{"rate":450,"swell":1.75}},
        {"id":2,"type":"GpuSprites","xy":[200,0]}],
        "links":[[1,1,2,"source"]]})";
    tour::worldchannels::WorldChannels channels(7);
    LoadTerrainEffects(dir, preview, channels, [&](const std::string& id) {
        check(id == "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb", "resolve graph by registry ID");
        return graph;
    });
    check(channels.Count() == 2 && preview.effects &&
              preview.effects->ecotopes.procedurals.size() == 1 && !preview.effects->wind &&
              !preview.effects->cloud,
          "source effects transfer grids to the live world");
    auto updatePlacement = [&] {
        return d.publish(preview.masks, d.resolution, revisions, changed, placement.get());
    };
    const auto stands = c.tiles[0].stands;
    const auto assets = c.tiles[0].assets;
    d.undo();
    check(updatePlacement() == 1 && placement->membershipChanged && c.tiles[0].assets.empty() &&
              placement->changedStands == std::vector<uint32_t>{0} && c.tiles[0].stands.empty(),
          "removing the final painted row clears the stand and asset demand");
    d.redo();
    check(updatePlacement() == 1 && placement->membershipChanged && c.tiles[0].assets == assets &&
              c.tiles[0].stands == stands,
          "redo restores precise membership and tree mixture");
    check(updatePlacement() == 0 && !placement->membershipChanged &&
              placement->changedStands.empty(),
          "unchanged tiles do not republish canopy");
    tour::TerrainSource missing;
    LoadTerrainPreview(dir, missing, {}, warning, "art");
    check(!warning.empty() && !missing.ecotopeCollections && missing.masks == masks,
          "unresolved prototype leaves ground editable");
    d.undo();
    check(!d.painted(p).Total() && publish() == 1, "undo across palette edits");
    d.redo();
    check(d.painted(p) == mix && publish() == 1 && masks == source, "redo uses current palette");
    brush.channels.first = 31;
    d.stroke(p, brush);
    d.finish();
    check(!d.dirtyCount(), "unavailable preset row cannot overwrite paint");
    Brush sampled;
    sampled.radius = 8;
    sampled.flow = sampled.hardness = 1;
    const EcotopeMix four{{4, 3, 0, 2}, {90, 60, 42, 18}};
    sampled.channels.useSample(four);
    d.stroke(p, sampled);
    d.finish();
    check(d.painted(p) == four && d.painted(p).Total() == 210,
          "preserve all four picked ordinals and unpainted source weight");
    sampled.channels.useRows(1);
    sampled.channels.ecotopeOp = "underpaint";
    d.stroke(p, sampled);
    d.finish();
    check(d.painted(p) == four, "fifth row cannot evict existing paint in underpaint");
    sampled.channels.useRows(3);
    d.stroke(p, sampled);
    d.finish();
    check(d.painted(p) == EcotopeMix{{3, 4, 0, 2}, {105, 90, 42, 18}},
          "four occupied slots can still accept weight on an existing row");
    d.undo();
    check(d.painted(p) == four, "underpaint undo restores original weights");
    sampled.channels.ecotopeOp = "remove";
    d.stroke(p, sampled);
    d.finish();
    check(d.painted(p) == EcotopeMix{{4, 0, 2, 0}, {90, 42, 18, 0}},
          "erase one row without redistributing the others");
    sampled.channels.ecotopeOp = "underpaint";
    d.stroke(p, sampled);
    d.finish();
    check(d.painted(p) == EcotopeMix{{3, 4, 0, 2}, {105, 90, 42, 18}},
          "underpaint fills just the source remainder");
    d.undo();
    d.undo();
    check(d.painted(p) == four, "row operations undo exactly");
    d.undo();
    check(d.painted(p) == mix && !d.dirtyCount(), "sample undo restores source");
    check(editor::brush::PaletteMasks().Register(
              "test.invalid",
              "Invalid row",
              [](const EcotopeMix&, EcotopeTable::Weights& target) noexcept { target.w[31] = 9; }),
          "register compiled palette operation");
    sampled.channels.ecotopeOp = "test.invalid";
    d.stroke(p, sampled);
    d.finish();
    check(d.painted(p) == mix && !d.dirtyCount(), "invalid operation result never enters table");
    // A wide project operation may emit any row. Its candidate set must
    // not be constrained by the input brush or the current painted pixel.
    const auto custom = [](const EcotopeMix&, EcotopeTable::Weights& target) noexcept {
        target = {};
        target.w[31] = 123.f;
    };
    check(editor::brush::PaletteMasks().Register(
              "test.row31", "High ordinal", custom, tour::brush::Evaluation::Parallel),
          "parallel project callback can choose any valid row");
    sampled.radius = 35.f;
    sampled.channels.useRows(0);
    sampled.channels.ecotopeOp = "test.row31";
    d.stroke(p, sampled);
    d.finish();
    check(!d.dirtyCount(), "out of range ordinal rejected even in a row batch");
    const auto originalRows = d.ecotopes.rows;
    while (d.ecotopes.rows.size() < EcotopeTable::Capacity) {
        const auto label = "Row " + std::to_string(d.ecotopes.rows.size());
        d.ecotopes.rows.emplace_back(label, 0, 0);
    }
    d.stroke(p, sampled);
    d.finish();
    check(d.painted(p) == EcotopeMix{{31, 0, 0, 0}, {123, 0, 0, 0}},
          "project operation may introduce the last palette ordinal");
    sampled.channels.useSample(four);
    sampled.channels.ecotopeOp = "underpaint";
    d.stroke(p, sampled);
    d.finish();
    check(d.painted(p) == EcotopeMix{{31, 0, 0, 0}, {123, 0, 0, 0}},
          "a four-row brush plus row 31 cannot fit and must keep the original");
    sampled.channels.useRows(31);
    d.stroke(p, sampled);
    d.finish();
    check(d.painted(p) == EcotopeMix{{31, 0, 0, 0}, {255, 0, 0, 0}},
          "sparse underpaint tops up the highest row");
    sampled.channels.ecotopeOp = "remove";
    d.stroke(p, sampled);
    d.finish();
    check(!d.painted(p).Total(), "sparse removal accepts the highest row");
    d.undo();
    d.undo();
    d.undo();
    d.ecotopes.rows = originalRows;
    check(d.painted(p) == mix && !d.dirtyCount(), "wide operation undo restores source");
    Brush scalar;
    scalar.radius = 8;
    scalar.flow = scalar.hardness = 1;
    scalar.channels.ecotope = 0;
    scalar.channels.density = scalar.channels.coverage = 1;
    scalar.channels.densityOp = "add";
    scalar.channels.coverageOp = "subtract";
    scalar.channels.densityTarget = 30.f / 255;
    scalar.channels.coverageTarget = 40.f / 255;
    const auto original = d.sample(p);
    d.stroke(p, scalar);
    d.finish();
    check(d.sample(p).g == original.g + 30 && d.sample(p).a == original.a - 40 &&
              d.painted(p) == mix,
          "independent typed scalar operations preserve the palette");
    d.undo();
    check(!d.dirtyCount() && d.sample(p) == original, "mixed scalar edit is one transaction");
    scalar.channels.densityOp = "invalid";
    d.stroke(p, scalar);
    d.finish();
    check(!d.dirtyCount(), "unresolved operations reject the whole stroke");
    scalar.channels.densityOp = "set";
    scalar.tip.texture = std::make_shared<tour::brush::Alpha>();
    scalar.tip.textureMix = 1;
    d.stroke(p, scalar);
    d.finish();
    check(!d.dirtyCount(), "black world texture protects all paint targets");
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

void interruptedSave(const fs::path& dir) {
    fs::create_directory(dir);
    fixture(dir);
    Document d;
    d.load(dir);
    d.ecotopes.rows = {{"Base", 0, 0}, {"Heath", 255, 0}, {"Wetland", 0, 255}};
    d.ecotopes.foundation = {0, 1, 2};
    d.save();
    auto bytes = [](const fs::path& path) {
        std::ifstream in(path, std::ios::binary);
        return std::string(std::istreambuf_iterator<char>(in), {});
    };
    std::vector<std::pair<fs::path, std::string>> source;
    for (const auto& entry : fs::directory_iterator(dir))
        source.emplace_back(entry.path(), bytes(entry.path()));

    Brush b;
    b.radius = 6;
    b.flow = b.hardness = 1;
    b.channels.first = 1;
    b.channels.density = b.channels.densityTarget = 1;
    d.resolution.world = tour::worldchannels::Resolution::Half;
    d.stroke({0, 0}, b);
    d.finish();
    check(d.dirtyCount() == 4 && d.profileChanged(), "mixed edit across four mask tiles");
    const auto pending = dir / "m_01_01.png.painting";
    std::ofstream(pending) << "unfinished";
    auto refuse = [&](std::string expected) {
        std::string error;
        try {
            d.save();
        } catch (const std::exception& e) {
            error = e.what();
        }
        if (error != expected)
            throw std::runtime_error("Expected '" + expected + "', received '" + error + "'");
        for (const auto& [path, original] : source)
            check(bytes(path) == original, "save error must preserve every original file");
        check(d.dirtyCount() == 4 && d.profileChanged() && d.canUndo(),
              "save error must preserve all changes and undo history");
    };
    refuse("Check unfinished save m_01_01.png.painting");
    check(bytes(pending) == "unfinished", "preserve a pre-existing staging file");
    fs::remove(pending);
#ifdef _WIN32
    // Deny replacement after earlier renames. The table publishes last,
    // so its failure must roll back every PNG and terrain.meta.
    for (std::string name : {"terrain.meta", "m_01_01.png", "ecotopes.bin"}) {
        std::ifstream locked(dir / name, std::ios::binary);
        check(bool(locked), "lock source during publication");
        refuse("Cannot replace " + name);
    }
#endif
    d.save();
    check(!d.dirtyCount() && !d.profileChanged(), "retry resolves all dirty states");
    Document fresh;
    fresh.load(dir);
    check(fresh.resolution == d.resolution && fresh.sample({-1, -1}).g == 255 &&
              fresh.painted({-1, -1}) == d.painted({-1, -1}) && fresh.painted({-1, -1}).Total(),
          "retry persists metadata, density and ecotopes together");
    d.undo();
    check(d.dirtyCount() == 4 && d.sample({-1, -1}).g == 77, "undo across a retried save");
    d.redo();
    check(!d.dirtyCount(), "redo reaches the saved revision");
#ifdef _WIN32
    // A brief reader is common when Windows indexes newly written files.
    d.resolution.world = tour::worldchannels::Resolution::Quarter;
    std::ifstream reader(dir / "terrain.meta", std::ios::binary);
    check(bool(reader), "open transient reader");
    std::jthread release([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(18));
        reader.close();
    });
    d.save();
    release.join();
    Document reopened;
    reopened.load(dir);
    check(reopened.resolution == d.resolution, "transient lock releases within the save");

    // A real write during the same wait must survive the retry.
    d.resolution.world = tour::worldchannels::Resolution::Half;
    std::ofstream writer(dir / "terrain.meta", std::ios::app | std::ios::binary);
    check(bool(writer), "open concurrent writer");
    std::jthread modify([&] {
        std::this_thread::sleep_for(std::chrono::milliseconds(12));
        writer << "# concurrent change\n";
        writer.close();
    });
    bool conflict = false;
    try {
        d.save();
    } catch (const std::runtime_error&) {
        conflict = true;
    }
    check(conflict, "do not replace an externally modified source");
    modify.join();
    check(bytes(dir / "terrain.meta").ends_with("# concurrent change\n") && d.profileChanged(),
          "save conflict preserves both external bytes and editor work");
#endif
    // Exercise the exact gap between the last byte check and the OS rename.
    // A writer that opens here used to report success and lose its edit.
    {
        using Output = tour::io::StagedOutput;
        struct ResetHook {
            Output::Fault previous = Output::testFault;
            ~ResetHook() {
                Output::testFault = previous;
            }
        } reset;
        static bool attempted, wrote;
        attempted = wrote = false;
        Output::testFault = [](Output::Step step, const fs::path& target) {
            if (step == Output::Step::Install && target.filename() == "terrain.meta") {
                attempted = true;
                std::ofstream external(target, std::ios::app | std::ios::binary);
                external << "# late writer\n";
                external.close();
                wrote = bool(external);
            }
            return std::error_code{};
        };
        Document racing;
        racing.load(dir);
        // The Windows-only reader test above persists Quarter. Other
        // platforms still have Half. Force a real edit on either path.
        using Resolution = tour::worldchannels::Resolution;
        racing.resolution.world =
            racing.resolution.world == Resolution::Half ? Resolution::Quarter : Resolution::Half;
        check(racing.profileChanged(), "late writer fixture has an edit to install");
        bool refused = false;
        try {
            racing.save();
        } catch (const std::runtime_error&) {
            refused = true;
        }
        check(attempted && wrote && refused && racing.profileChanged() &&
                  bytes(dir / "terrain.meta").ends_with("# late writer\n"),
              "restore a concurrent write at the installation step and keep our edit dirty");
    }

    for (const auto& entry : fs::directory_iterator(dir))
        check(entry.path().string().find(".painting") == std::string::npos, "no staging litter");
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
    std::vector<editor::ecotope::MaskRevision> revisions;
    auto profile = d.resolution;
    profile.overrides[size_t(tour::worldchannels::Surface::Density)] =
        tour::worldchannels::Resolution::Quarter;
    std::vector<uint32_t> changed;
    auto publish = [&]() { return d.publish(masks, profile, revisions, changed); };
    d.stroke({0, 0}, b);
    d.stroke({0, 1}, b);
    d.stroke({0, 1}, b);
    check(d.strokeDirection() == glm::vec2(0, 1), "stationary pointer retains the tip heading");
    d.breakSegment();
    check(d.strokeDirection() == glm::vec2(0), "reset tip heading at interrupted strokes");
    d.stroke({0, 0}, b);
    check(d.strokeDirection() == glm::vec2(0), "first dab starts without prior heading");
    d.cancel();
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
    {
        using namespace tour::worldchannels;
        auto& density = profile.overrides[size_t(Surface::Density)];
        auto& coverage = profile.overrides[size_t(Surface::Coverage)];
        std::swap(density, coverage);
        check(profile.MaskBytes(256) == painted[0].size() && publish() == 4 && masks != painted &&
                  !publish(),
              "equal-sized layouts with different channels repack once");
        std::swap(density, coverage);
        check(publish() == 4 && masks == painted, "original layout restored exactly");
        profile.overrides[size_t(Surface::Navigation)] = Resolution::Quarter;
        check(!publish(), "unrelated profile changes preserve mask previews");
    }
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
    {
        const auto tableBytes = EcotopeTable::Read(dir);
        const auto interrupted = dir / "ecotopes.bin.painting";
        std::ofstream(interrupted) << "unrelated pending palette write";
        Brush density;
        density.channels.ecotope = 0;
        density.channels.density = 1;
        density.channels.densityTarget = 1;
        loaded.stroke({-120, -120}, density);
        loaded.finish();
        check(loaded.dirtyCount() == 1, "density changes one source tile");
        loaded.save();
        check(!loaded.dirtyCount() && fs::exists(interrupted) &&
                  EcotopeTable::Read(dir) == tableBytes,
              "density-only save leaves the palette file untouched");
        fs::remove(interrupted);
        loaded.undo();
        loaded.save();
    }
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
    const auto slopeCell = d.filterAt({2, 1}, b);
    check(slopeCell && slopeCell->degrees > 25 && slopeCell->slopeBlocked &&
              !slopeCell->heightBlocked,
          "terrain filter uses central differences on the mask cell");
    const auto edge = d.origin() + d.meta.worldSize;
    const auto outer = d.filterAt(edge, b);
    check(outer && outer->cell == edge - .5f * d.pitch() && !d.filterAt(edge + d.pitch(), b),
          "the boundary belongs to the last cell and points beyond the map fail");
    d.stroke({2, 1}, b);
    d.finish();
    check(!d.dirtyCount(), "slope rejection");
    b.filterSlope = false;
    b.filterHeight = true;
    b.low = 600;
    d.stroke({2, 1}, b);
    d.finish();
    check(!d.dirtyCount(), "height rejection");
    {
        smvk::terrain::TerrainHField live;
        live.meta = d.meta;
        live.meta.heightR16 = true;
        live.meta.hRes = 512;
        live.tiles.emplace_back(live.meta.HeightBytes(), uint8_t(3)); // flat at 771 m
        auto filtered = b;
        filtered.filterSlope = true;
        filtered.slope = 10;
        const auto diskCell = d.filterAt({2, 1}, filtered);
        const auto sculptedCell = d.filterAt({2, 1}, filtered, &live);
        check(diskCell && diskCell->heightBlocked && diskCell->slopeBlocked && sculptedCell &&
                  !sculptedCell->blocked() && sculptedCell->degrees == 0 &&
                  sculptedCell->cell == diskCell->cell && !d.dirtyCount(),
              "filter query uses the current sculpt and never edits the mask");
        filtered.low = filtered.high = sculptedCell->height;
        filtered.slope = 0;
        check(!d.filterAt(sculptedCell->cell, filtered, &live)->blocked(),
              "equal elevation and slope limits pass");
        filtered = b;
        filtered.filterSlope = true;
        filtered.slope = 10;
        d.stroke({2, 1}, filtered, &live);
        d.stroke({6, 1}, filtered, &live);
        check(d.dirtyCount() > 0 && d.sample({6, 1}).r > 0,
              "viewport filters see sculpted elevation and slope across interpolated dabs");
        d.cancel();
        check(!d.dirtyCount(), "cancelling filtered viewport paint restores the source");
        d.stroke({2, 1}, filtered);
        d.finish();
        check(!d.dirtyCount(), "standalone source painting keeps disk elevation");
    }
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
void galleryLayout() {
    editor::gallery::Layout original;
    std::vector<std::string> ids;
    for (int i = 1; i <= 37; ++i)
        ids.push_back(std::string(30, 'a') + std::to_string(10 + i));
    original.reconcile(ids);
    auto text = original.serialize();
    editor::gallery::Layout fresh;
    std::reverse(ids.begin(), ids.end());
    fresh.reconcile(ids);
    check(fresh.serialize() == text, "gallery stable rebuild with reversed scan");
    editor::gallery::Layout read;
    check(!read.read(text.substr(0, text.size() - 4)) && !read.read("damage"),
          "gallery corruption");
    check(read.read(text) && read.slots == original.slots, "gallery index roundtrip");
    ids.erase(ids.begin() + 10);
    ids.emplace_back(32, 'f');
    read.reconcile(ids);
    for (auto& id : ids)
        if (original.slots.contains(id))
            check(original.slots.at(id) == read.slots.at(id), "gallery occupied bays stay put");
}
void navigationPages() {
    using namespace editor::nav;
    Recipe r;
    auto& c = r.collection();
    c.cell = 3;
    c.radius = 1;
    c.x = -.5f;
    c.links.push_back({{-10, 0, 10}, {10, 0, 10}, false, false, 1});
    c.nodes.push_back({"uuid", "wall", true});
    std::istringstream input(save(r));
    Recipe decoded;
    check(load(input, decoded) && save(decoded) == save(r), "nav recipe roundtrip");
    Bake b;
    auto flat = [](double, double) -> std::optional<double> { return 0.; };
    check(cook(r.profile(), c, {}, flat, b) && b.files.size() == 9, "nav cook");
    tour::NavPageIndex idx;
    check(idx.parse(b.manifest()), "nav index");
    tour::NavPageWindow w;
    int reads = 0;
    auto read = [&](NavTile k, std::string& data) {
        ++reads;
        data = b.files.at(k);
        return true;
    };
    std::string err;
    std::vector<NavPoint> route;
    auto cross = [&] { return tour::FindNavPath(w.mesh(), {-66, 0, 14}, {9, 0, 14}, route); };
    check(w.move(idx, {-1, 0}, 0, read, err) && w.resident() == 1 && !w.connected() && !cross(),
          "nav cold");
    check(!w.move(
              idx, {-1, 0}, 1, [](auto, auto&) { return false; }, err) &&
              w.resident() == 1,
          "nav missing payload");
    check(w.move(idx, {-1, 0}, 1, read, err) && w.resident() == 9 && reads == 9 && w.connected() &&
              cross(),
          "nav seams");
    check(w.move(idx, {-1, 0}, 0, read, err) && !cross() && !w.connected(), "nav evict");
    check(w.move(idx, {-1, 0}, 1, read, err) && reads == 17 && cross(), "nav resume");
    c.terrain = false;
    check(!cook(r.profile(), c, {}, flat, b), "nav terrain opt out");
    c.terrain = true;
    auto gap = [](double x, double) -> std::optional<double> {
        if (x > -5 && x < 5)
            return {};
        return 0.;
    };
    auto traverse = [&] {
        w = {};
        check(cook(r.profile(), c, {}, gap, b) && w.move(b.index, {-1, 0}, 1, read, err),
              "nav portal read");
    };
    traverse();
    check(cross() && !tour::FindNavPath(w.mesh(), {9, 0, 14}, {-66, 0, 14}, route), "nav one way");
    c.links[0].width = .2;
    traverse();
    check(!cross(), "nav narrow link");
    c.links[0].width = 10;
    c.links[0].both = c.links[0].bridge = true;
    traverse();
    check(tour::LocateNavTriangle(w.mesh(), {0, 0, 10}).has_value() && cross(), "nav bridge deck");
    c.links.clear();
    c.radius = 0;
    std::vector<Face> walls{{{-32, .1, 0}, {-32, 3, 0}, {-32, 3, 64}, true}};
    check(cook(r.profile(), c, walls, flat, b), "nav obstacles");
    w = {};
    check(w.move(b.index, {-1, 0}, 0, read, err) &&
              !tour::FindNavPath(w.mesh(), {-48, 0, 10}, {-12, 0, 10}, route),
          "nav vertical wall");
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
        canopyEdgeMix();
        brushContacts();
        penReports();
        penWindowRouting();
        interruptedSave(dir / "batch");
        test(dir);
        firstMeadowDab(dir / "first_meadow");
        tileLoading(dir / "grid");
        galleryLayout();
        navigationPages();
        splineRoads(dir / "roads");
        sourceResolution(dir / "resolution");
        indexedPaint(dir / "palette");
        restoreSource(dir / "restore");
        patchHistory(dir / "patches");
        fs::create_directory(dir / "panel");
        fixture(dir / "panel");
        sparseWeights();
        wideBrush(dir / "panel");
        panelGesture(dir / "panel");
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        result = 1;
    }
    std::filesystem::remove_all(dir);
    return result;
}
