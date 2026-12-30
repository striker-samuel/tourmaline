// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Exercise both hosts' real ImGui item lifecycle without SDL or a GPU.
#include <Engine/ImGui/world_map_canvas.h>
#include <cstdio>

namespace {
namespace wm = tour::worldmap;
int failures = 0;
void check(bool pass, const char* message) {
    if (!pass) {
        ++failures;
        std::fprintf(stderr, "FAIL %s\n", message);
    }
}

void shading() {
    check(wm::reliefLight(0, 0) == 1.f, "flat land keeps its color");
    check(wm::reliefLight(.2f, .2f) > 1.f && wm::reliefLight(-.2f, -.2f) < 1.f,
          "northwest light separates opposing slopes");
    check(wm::reliefLight(1, -1) < 1.f, "cross-light slopes still show relief");
    check(wm::reliefLight(-80, -80) >= .6f, "cliffs retain ambient light");
    const auto base = wm::ecotopeColor(0, 0);
    const auto heath = wm::ecotopeColor(1, 0);
    const auto wet = wm::ecotopeColor(0, 1);
    check(base.g > base.r && heath.r > heath.b && wet.b > wet.g, "distinct ecotope hues");
    check(wm::ecotopeColor(1, 1) == (heath + wet) * .5f, "normalize overlapping channels");
}

void navigation() {
    wm::View v;
    const wm::Bounds valley{{-20000, -20000}, {20000, 20000}};
    v.fit(valley, {180, 650});
    check(v.offset(valley.hi).x < 90 && v.offset(valley.hi).x > 80, "fit across narrow docks");
    const glm::vec2 mouse(-47, 126);
    const auto anchor = v.world(mouse);
    v.zoom(6, mouse);
    check(glm::distance(v.world(mouse), anchor) < .01f, "wheel keeps cursor fixed");
    v.follow = true;
    const auto center = v.center;
    v.zoom(2, mouse);
    check(v.center == center, "follow zoom stays on camera");
    v.pan({12, -15});
    check(!v.follow && glm::distance(v.offset(center), glm::vec2(12, -15)) < .01f,
          "pan breaks follow");
    check(wm::division(1890) == 1000 && wm::division(.26f) == .2f, "metric bar");
    check(!valley.contains({0, -20001}) && valley.contains({-20000, 20000}), "height domain");
}

void reliefCache() {
    wm::State state;
    state.view.scale = 2.f;
    wm::ReliefSource source{1, 2, 0};
    wm::Bounds bounds{{-200, -200}, {200, 200}};
    float level = 0.f;
    int width = 300;
    const wm::Bounds stroke{{-8.f, -4.f}, {6.f, 8.f}};
    bool painted = false;
    bool raised = false;
    const auto draw = [&](bool hit,
                          bool immutable = true,
                          bool local = false,
                          wm::ReliefChange kind = wm::ReliefChange::Paint) {
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize({float(width), 240});
        ImGui::Begin("Relief", nullptr, ImGuiWindowFlags_NoDecoration);
        wm::Canvas canvas{state};
        int reads = 0, colors = 0;
        const auto shade = [&](glm::vec2 p, glm::vec3 color, float) {
            ++colors;
            return painted && stroke.contains(p) ? glm::vec3(200.f, 25.f, 80.f) : color;
        };
        const auto interval = wm::relief(
            canvas,
            bounds,
            -40,
            40,
            level,
            [&](glm::vec2 p) {
                ++reads;
                return p.x * .2f + (raised && stroke.contains(p) ? 50.f : 0.f);
            },
            [&](glm::vec2 p, glm::vec3 color) { return shade(p, color, 0.f); },
            shade,
            immutable ? &source : nullptr,
            local ? &stroke : nullptr,
            kind);
        if (local && hit && kind == wm::ReliefChange::Height) {
            check(reads > 0 && size_t(reads) < state.heights.size() / 4 && colors > reads,
                  "local sculpt refreshes samples and the gradient halo");
        } else if (local && hit) {
            check(reads == 0 && colors > 0 && size_t(colors) < state.colors.size() / 4,
                  "local paint only recolors affected relief vertices");
        } else {
            check((reads == 0) == hit && (!hit || colors == 0), "relief cache lookup");
        }
        check(state.heights.size() <= 161 * 161 && state.colors.size() <= 161 * 161,
              "only the visible relief grid is retained");
        check((interval > 0) == state.contours, "contours follow the live switch");
        check(canvas.dl->VtxBuffer.Size > 100, "cache hits still emit geometry");
        ImGui::End();
        ImGui::Render();
    };
    draw(false);
    draw(true);
    state.pin = glm::vec2{1, 2};
    state.tiles = false;
    state.contours = false;
    draw(true);
    ++source.maskPages;
    draw(false);
    ++source.heightPages;
    draw(false);
    ++source.revision;
    draw(false);
    ++source.palette.words[0];
    draw(false);
    level += 2.f;
    draw(false);
    state.water = false;
    draw(false);
    state.ecotopes = true;
    draw(false);
    const auto original = state.colors;
    painted = true;
    ++source.revision;
    draw(true, true, true);
    const auto partial = state.colors;
    check(partial != original, "paint changes visible samples");
    draw(false, false);
    check(partial == state.colors, "bounded paint is pixel-identical to full relief");
    draw(false);
    ++source.heightPages;
    draw(false, true, true);
    painted = false;
    ++source.revision;
    draw(false);
    check(state.colors == original, "undo invalidates the previously painted area");
    state.contours = true;
    draw(true);
    const auto previous = state.contourSegments;
    const auto oldTop = state.top;
    check(state.contoursReady && !previous.empty(), "contours enabled on existing grid");
    raised = true;
    ++source.revision;
    draw(true, true, true, wm::ReliefChange::Height);
    const auto raisedColors = state.colors;
    const auto raisedContours = state.contourSegments;
    check(raisedContours != previous && state.top > oldTop, "sculpt moves contours");
    draw(false, false);
    check(state.contourSegments == raisedContours && state.colors == raisedColors,
          "local sculpt matches full contours and shading");
    draw(false);
    raised = false;
    ++source.revision;
    draw(true, true, true, wm::ReliefChange::Height);
    check(state.top == oldTop && state.colors == original && state.contourSegments == previous,
          "undo restores interval, contour endpoints and shaded samples");
    state.view.pan({1, 0});
    draw(false);
    state.view.scale *= 2;
    draw(false);
    width += 40;
    draw(false);
    draw(true);
    draw(false, false);
    draw(false, false);
    draw(false);
    draw(true);
}

void gestures() {
    ImGui::CreateContext();
    auto& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.DisplaySize = {920, 720};
    io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset;
    unsigned char* pixels = nullptr;
    int width = 0, height = 0;
    io.Fonts->GetTexDataAsRGBA32(&pixels, &width, &height);
    wm::State state;
    const wm::Bounds bounds{{-200, -200}, {200, 200}};
    int clicks = 0, stamps = 0;
    const auto frame = [&](float x, float y, int button = -1, bool down = false) {
        io.AddMousePosEvent(x, y);
        if (button >= 0)
            io.AddMouseButtonEvent(button, down);
        ImGui::NewFrame();
        ImGui::SetNextWindowPos({0, 0});
        ImGui::SetNextWindowSize({800, 640});
        ImGui::Begin("Map", nullptr, ImGuiWindowFlags_NoDecoration);
        wm::toolbar(state, bounds, {0, 0}, true, true, [] {}, [] {});
        wm::Canvas canvas{state};
        if (canvas.begin(bounds, {0, 0})) {
            clicks += canvas.click;
            stamps += canvas.painting;
            int samples = 0;
            const auto spacing = wm::relief(
                canvas,
                bounds,
                -40,
                40,
                0.f,
                [&](glm::vec2 p) {
                    ++samples;
                    return p.x * .2f;
                },
                [](glm::vec2, glm::vec3 color) { return color; });
            check(samples > 0 && samples <= 161 * 161 && spacing > 0,
                  "bounded terrain and contours");
            canvas.grid();
            canvas.camera({0, 0}, {0, -1});
            canvas.finish({0, 0}, [](glm::vec2 p) { return std::optional<float>(p.x * .2f); });
        }
        ImGui::End();
        ImGui::Render();
        const auto* draw = ImGui::GetDrawData();
        check(draw && draw->TotalVtxCount > 0, "submitted map geometry");
    };
    frame(300, 300);
    frame(300, 300, 0, true);
    check(!clicks, "no teleport at mouse down");
    frame(360, 300);
    frame(360, 300, 0, false);
    check(!clicks && state.view.center.x < 0, "drag pans without teleport");
    frame(360, 300, 0, true);
    frame(360, 300, 0, false);
    check(clicks == 1, "one navigation per release");
    frame(360, 300, 0, true);
    frame(880, 300, 0, false);
    check(clicks == 1, "release outside ignored");
    frame(300, 300);
    state.tool = wm::Tool::Pin;
    frame(300, 300, 0, true);
    frame(300, 300, 0, false);
    check(state.pin.has_value(), "click places pin");
    state.tool = wm::Tool::Ruler;
    frame(300, 300, 0, true);
    frame(300, 300, 0, false);
    frame(400, 300);
    frame(400, 300, 0, true);
    frame(400, 300, 0, false);
    check(state.start && state.end &&
              std::abs(glm::distance(*state.start, *state.end) * state.view.scale - 100.f) < .01f,
          "ruler uses world distance");
    state.tool = wm::Tool::Sculpt;
    frame(400, 300, 1, true);
    frame(440, 300);
    frame(440, 300, 1, false);
    check(stamps == 0 && clicks == 1, "right pan and measuring never stamp or teleport");
    frame(440, 300, 0, true);
    frame(440, 300, 0, false);
    check(stamps == 1 && clicks == 1, "sculpt segregated from navigation");
    // A compact dock without terrain should wrap the toolbar, retain
    // usable space below it and leave an old brush mode safely.
    ImGui::NewFrame();
    ImGui::SetNextWindowSize({228, 480});
    ImGui::Begin("Narrow dock", nullptr, ImGuiWindowFlags_NoDecoration);
    wm::toolbar(state, bounds, {0, 0}, false, true, [] {}, [] {});
    wm::Canvas dock{state};
    check(state.tool == wm::Tool::Navigate && dock.size.y > 260 && dock.size.x > 180,
          "terrain-free narrow dock");
    if (dock.begin(bounds, {0, 0})) {
        dock.grid(1, 64);
        dock.finish({0, 0}, [](glm::vec2) { return std::optional<float>{}; });
    } else {
        check(false, "compact dock has a canvas");
    }
    ImGui::End();
    ImGui::Render();
    // A host toolbar dispatches the same operations with no extra row.
    ImGui::NewFrame();
    ImGui::SetNextWindowSize({540, 420});
    ImGui::Begin("Host toolbar", nullptr, ImGuiWindowFlags_NoDecoration);
    const auto top = ImGui::GetCursorPosY();
    const auto action = [&](wm::Command c, bool terrain = true) {
        wm::toolbar(state, bounds, {5, 6}, terrain, true, [] {}, [] {}, "Paint", c);
    };
    action(wm::Command::Clear);
    check(!state.start && !state.end && !state.pin, "host clears pin and ruler");
    action(wm::Command::Paint);
    check(state.tool == wm::Tool::Sculpt, "host enters paint");
    action(wm::Command::Paint, false);
    check(state.tool == wm::Tool::Navigate, "host cannot paint without terrain");
    action(wm::Command::Fit);
    check(state.frame && state.frame->lo == bounds.lo && state.frame->hi == bounds.hi, "host fit");
    action(wm::Command::Ruler);
    action(wm::Command::None);
    check(state.tool == wm::Tool::Ruler && ImGui::GetCursorPosY() == top,
          "toolbar consumes no map space");
    wm::Canvas full{state};
    std::string readout;
    if (full.begin(bounds, {5, 6}))
        full.finish(
            {5, 6}, [](glm::vec2) { return std::optional<float>(33); }, "Active layer", &readout);
    check(readout.find("H 33.0 m") != std::string::npos && readout.ends_with("Active layer"),
          "host receives coordinates and sample details");
    ImGui::End();
    ImGui::Render();
    reliefCache();
    ImGui::DestroyContext();
}
} // namespace

int main() {
    shading();
    navigation();
    gestures();
    return failures ? 1 : 0;
}
