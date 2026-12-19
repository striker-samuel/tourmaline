// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_ecotope_panel.h"
#include "editor_brush_presets.h"
#include "editor_map_canvas.h"
namespace editor::ecotope {
namespace ui = editor::controls;
}
#ifdef EDITOR_NATIVE_TOOLS
#include <Engine/App/world_palette_preview.h>
namespace editor::ecotope {
static void DrawWorldPalette(tour::worldchannels::WorldPalette& palette, bool preview) {
    using namespace tour::worldchannels;
    if (!ui::Fold("World palette"))
        return;
    ui::Note("Ecotope weights blend these values across the world. Color controls use sRGB.");
    ui::Note("64 bytes per world when enabled. No extra mask texture.");
    constexpr const char* names[] = {"Deep water", "Shallows", "Soil", "Grass", "Simulation"};
    constexpr const char* scalar[] = {
        "Absorption", "Ripple strength", "Dry roughness", "Blade height (m)"};
    constexpr const char* sim[] = {"Moisture", "Fertility", "Traction", "Warmth"};
    for (unsigned b = 0; b < palette.banks.size(); ++b) {
        auto bank = PaletteBank(b);
        ui::Push(int(b));
        bool on = palette.Enabled(bank);
        if (ui::Check(names[b], &on)) {
            if (on)
                palette.Enable(bank);
            else
                palette.Reset(bank);
        }
        ui::Hint("Clear to restore the built-in values for this group.");
        if (on) {

            for (unsigned k = 0; k < palette.keys.size(); ++k) {
                const auto key = PaletteKey(k);
                auto v = palette.Get(bank, key);
                ui::Push(int(k));
                ui::Note("%s", palette.keys[k].data());
#ifndef EDITOR_NATIVE_TOOLS
                ImGui::SameLine();
#endif
                if (ui::Button("Apply to all")) {
                    for (unsigned i = 0; i < palette.keys.size(); ++i)
                        palette.Set(bank, PaletteKey(i), v);
                }
                bool changed = false;
                if (bank == PaletteBank::Simulation) {
                    for (int i = 0; i < 4; ++i)
                        changed |= ui::Float(sim[i], &v[i], .01f, 0.f, 1.f);
                } else {
                    changed = ui::Vector("Color", &v.x, 3, .01f, 0, 1);
                    changed |= ui::Float(scalar[b], &v.w, .01f, 0.f, palette.range[b]);
                }
                if (changed)
                    palette.Set(bank, key, v);
                ui::Pop();
            }
        }
        ui::Pop();
    }
    if (preview)
        ui::Note("Preview changes last until the world reloads. Copy these rows into "
                 "terrain.meta and recook to keep them.");
    if (ui::Button("Copy palette rows"))
        ui::Copy(PaletteText(palette).c_str());
}
} // namespace editor::ecotope

#else
#include <Engine/ImGui/world_palette_controls.h>
namespace editor::ecotope {
using tour::ui::DrawWorldPalette;
}
#endif
#include <SDL3/SDL_filesystem.h>
#include <chrono>
#include <cstdio>
#include <glm/gtc/color_space.hpp>

namespace editor {
bool NativePickFolder(std::string& path);
}

namespace editor::ecotope {
namespace wm = editor::mapui;

void Panel::deactivate() {
    focus = false;
    if (doc)
        doc->finish();
}
bool Panel::cancel() {
    if (!focused() || !doc->drawing())
        return false;
    doc->cancel();
    suppress = true;
    return true;
}
bool Panel::undo() {
    if (!focused())
        return false;
    doc->undo();
    suppress = true;
    return true;
}
bool Panel::redo() {
    if (!focused())
        return false;
    doc->redo();
    suppress = true;
    return true;
}
bool Panel::save() {
    if (!doc)
        return true;
    suppress = true;
    try {
        doc->save();
        message = "Source saved. Recook the terrain pak to update the game.";
        return true;
    } catch (const std::exception& e) {
        message = e.what();
        return false;
    }
}

bool Panel::attach(std::unique_ptr<Document> source) {
    if (!source || dirty() || loading.valid())
        return false;
    doc = std::move(source);
    active = true;
    map = {};
    map.ecotopes = true;
    map.water = false;
    map.contours = false;
    map.tiles = false;
    map.tool = wm::Tool::Sculpt;
    brush = {};
    picking = false;
    suppress = false;
    overlayChannel = 0;
    std::snprintf(presetName, sizeof(presetName), "Custom");
    brush.low = doc->meta.baseY;
    brush.high = brush.low + doc->meta.range;
    brush.radius = doc->pitch() * 10;
    message.clear();
    return true;
}

void Panel::open() {
    if (dirty() || loading.valid())
        return;
    try {
        auto path = std::filesystem::u8path(folder);
        if (path.filename() == "terrain.meta")
            path = path.parent_path();
        loading = std::async(std::launch::async, [path] {
            auto source = std::make_unique<Document>();
            source->load(path);
            return source;
        });
        message = "Loading height and mask tiles...";
    } catch (const std::exception& e) {
        message = e.what();
    }
}

void Panel::presets() {
    namespace assets = editor::brush;
    if (ui::Menu("Brush preset", presetName)) {
        std::map<std::string, assets::Preset> choices;
        const auto scan = [&](const std::filesystem::path& dir) {
            for (const auto& path : assets::Assets(dir)) {
                assets::Preset p;
                if (assets::Load(path, p) && p.kind == assets::Kind::WorldChannels)
                    choices[p.name] = p;
            }
        };
        if (const char* base = SDL_GetBasePath())
            scan(std::filesystem::u8path(base) / "brush_defaults");
        scan(assets::Directory());
        for (const auto& [name, p] : choices) {
            if (ui::MenuItem(name.c_str())) {
                std::snprintf(presetName, sizeof(presetName), "%s", name.c_str());
                brush.mode = Mode(p.operation);
                brush.channels = p.channels;
                brush.radius = std::max(doc->pitch(), p.radius);
                brush.flow = p.strength;
                brush.spacing = p.spacing;
                brush.hardness = p.hardness;
                brush.filterHeight = p.filterHeight;
                brush.low = p.low;
                brush.high = p.high;
                brush.filterSlope = p.filterSlope;
                brush.slope = p.slope;
                picking = false;
                map.tool = wm::Tool::Sculpt;
            }
        }
        ui::EndMenu();
    }
    if (ui::Fold("World channel weights and targets")) {
        auto& c = brush.channels;
        auto knob = [](const char* name, float& value) { ui::Float(name, &value, .01f, 0, 1); };
        ui::Heading("surface.ecotope");
        knob("Ecotope weight", c.ecotope);
        glm::vec3 w(c.meadow, c.heath, c.wetland);
        const char* labels[] = {"Meadow", "Heath", "Wetland"};
        for (int i = 0; i < 3; ++i) {
            float amount = w[i];
            if (ui::Float(labels[i], &amount, .01f, 0, 1)) {
                int j = (i + 1) % 3, k = (i + 2) % 3;
                const float sum = w[j] + w[k];
                w[j] = (1 - amount) * (sum > 0 ? w[j] / sum : .5f);
                w[k] = std::max(0.f, 1 - amount - w[j]);
                w[i] = amount;
                c.meadow = w[0];
                c.heath = w[1];
                c.wetland = w[2];
                brush.mode = Mode::Paint;
                map.tool = wm::Tool::Sculpt;
                picking = false;
            }
        }
        ui::Heading("placement.density");
        knob("Density weight", c.density);
        knob("Density target", c.densityTarget);
        ui::Heading("terrain.coverage");
        knob("Coverage weight", c.coverage);
        knob("Solid target", c.coverageTarget);
        ui::Note("Zero weight locks a channel. Coverage below 0.5 cuts holes. "
                 "Use full coverage to fill them.");
#ifndef EDITOR_NATIVE_TOOLS
        ImGui::Separator();
#endif
        ui::Edit("Asset name", presetName, sizeof(presetName));
        if (ui::Button("Save preset")) {
            assets::Preset p;
            p.kind = assets::Kind::WorldChannels;
            p.name = presetName;
            p.operation = int(brush.mode);
            p.channels = brush.channels;
            p.hardness = brush.hardness;
            p.radius = brush.radius;
            p.strength = brush.flow;
            p.spacing = brush.spacing;
            p.low = brush.low;
            p.high = brush.high;
            p.filterHeight = brush.filterHeight;
            p.filterSlope = brush.filterSlope;
            p.slope = brush.slope;
            message = assets::Save(p) ? "Saved preset " + p.name
                                      : "Check the preset name, filters and write permissions.";
        }
        wm::hint("Change the name to save a copy. Existing presets of the same kind and name are "
                 "updated.");
    }
}

void Panel::resolutions() {
    using namespace tour::worldchannels;
    if (!ui::Fold("World channel resolution"))
        return;
    auto& r = doc->resolution;
    auto choice = [](const char* label, Resolution& value, bool inherit) {
        if (ui::Menu(label, ResolutionProfile::Label(value).data())) {
            for (auto v :
                 {Resolution::Inherit, Resolution::Full, Resolution::Half, Resolution::Quarter}) {
                if (v == Resolution::Inherit && !inherit)
                    continue;
                if (ui::MenuItem(ResolutionProfile::Label(v).data(), v == value))
                    value = v;
            }
            ui::EndMenu();
        }
    };
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::PushItemWidth(105);
#endif
    choice("World default", r.world, false);
    for (size_t i = 0; i < r.names.size(); ++i) {
        const auto channel = Surface(i);
        choice(r.names[i].data(), r.overrides[i], true);
        const bool nav = channel == Surface::Navigation;
        const bool height = channel == Surface::Height;
        const auto n = r.Cells(channel, nav ? 64 : height ? 1024 : Document::side);
        const auto size = nav ? 64.f : height ? doc->meta.hTileSize : doc->meta.gBlock;
        ui::Note("%u x %u cells, %.2f m pitch", n, n, size / float(n));
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::PopItemWidth();
#endif
    ui::Note("Cooked mask %.1f KiB per tile. The editor keeps the source at full resolution. "
             "Coarser navigation can miss narrow obstacles.",
             r.MaskBytes() / 1024.);
    const auto textures = r.Textures();
    for (size_t i = 0; i < textures.count; ++i) {
        const auto& t = textures.planes[i];
        const char* type = t.format == TextureFormat::RGBA8_UNorm ? "RGBA8"
                           : t.format == TextureFormat::RG8_UNorm ? "RG8"
                                                                  : "R8";
        const char* lanes = textures.count == 1   ? "heath / density / wetland / coverage"
                            : i == 0              ? "heath / wetland"
                            : textures.count == 2 ? "density / coverage"
                            : i == 1              ? "density"
                                                  : "coverage";
        ui::Note("%s UNORM  %u x %u  %s", type, t.side, t.side, lanes);
    }
    ui::Note("Height R16 UNORM  %.1f KiB per tile", r.HeightTexture().Bytes() / 1024.);
    if (ui::Button("Reset to saved resolution"))
        r = doc->meta.resolution;
}

void Panel::controls() {
    auto& d = *doc;
    ui::Disable(!d.canUndo());
    if (ui::Button("Undo", 'Z'))
        d.undo();
    ui::Enable();
    wm::next("Redo");
    ui::Disable(!d.canRedo());
    if (ui::Button("Redo", 'Y'))
        d.redo();
    ui::Enable();
    wm::next("Save source");
    ui::Disable(!dirty());
    if (ui::Button("Save source", 'S'))
        save();
    wm::next("Revert");
#ifdef EDITOR_NATIVE_TOOLS
    bool revert = ui::Button("Revert");
    ui::Enable();
    if (revert &&
        native::Confirm("Reload world settings and masks from disk and clear undo history?")) {
        const auto path = d.root.u8string();
        std::snprintf(folder, sizeof(folder), "%s", reinterpret_cast<const char*>(path.c_str()));
        doc.reset();
        open();
        return;
    }
#else
    if (ImGui::Button("Revert"))
        ImGui::OpenPopup("Discard paint?");
    ImGui::EndDisabled();
    if (ImGui::BeginPopup("Discard paint?")) {
        ImGui::TextUnformatted("Reload world settings and masks from disk and clear undo history?");
        if (ImGui::Button("Discard edits")) {
            const auto path = d.root.u8string();
            std::snprintf(
                folder, sizeof(folder), "%s", reinterpret_cast<const char*>(path.c_str()));
            doc.reset();
            open();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel"))
            ImGui::CloseCurrentPopup();
        ImGui::EndPopup();
        if (!doc)
            return;
    }
#endif
    wm::next("Status");
    ui::Note("%zu dirty  |  %.2f m/px", d.dirtyCount(), d.pitch());

    resolutions();
    DrawWorldPalette(d.palette, false);
    if (d.palette != d.meta.palette && ui::Button("Reset to saved palette"))
        d.palette = d.meta.palette;
    presets();
    ui::Choice("Overlay channel",
               &overlayChannel,
               "Ecotope\0Placement density\0Coverage\0Deep "
               "water\0Shallows\0Soil\0Grass\0Moisture\0Fertility\0Traction\0Warmth\0");
    if (overlayChannel >= 3 &&
        !d.palette.Enabled(tour::worldchannels::PaletteBank(std::min(4, overlayChannel - 3))))
        ui::Note("Enable this group under World palette to preview it.");
    if (wm::toggle("Apply", brush.mode == Mode::Paint && !picking)) {
        brush.mode = Mode::Paint;
        map.tool = wm::Tool::Sculpt;
        picking = false;
    }
    wm::next("Pick");
    if (wm::toggle("Pick", picking)) {
        picking = !picking;
        map.tool = wm::Tool::Sculpt;
    }
    wm::hint("Sample the exact mixture. Hold Alt to sample while painting.");
    for (auto mode : {Mode::Smooth, Mode::Restore}) {
        const auto label = mode == Mode::Smooth ? "Smooth" : "Restore";
        wm::next(label);
        if (wm::toggle(label, brush.mode == mode && !picking)) {
            brush.mode = mode;
            map.tool = wm::Tool::Sculpt;
            picking = false;
        }
        wm::hint(mode == Mode::Smooth ? "Blend a 3 x 3 neighbourhood, including adjacent tiles."
                                      : "Return to the masks as opened, even after saving.");
    }
    if (map.tool != wm::Tool::Sculpt)
        return;
    const auto pitch = d.pitch();
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::PushItemWidth(-95);
#endif
#ifdef EDITOR_NATIVE_TOOLS
    ui::Float("Radius (m)",
              &brush.radius,
              pitch,
              pitch,
              std::max(2 * pitch, std::min(500.f, pitch * 128)));
#else
    ImGui::SliderFloat("Radius (m)",
                       &brush.radius,
                       pitch,
                       std::max(2 * pitch, std::min(500.f, pitch * 128)),
                       "%.2f",
                       ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
#endif
    ui::Float("Flow", &brush.flow, .01f, 0.01f, 1.f);
    ui::Float("Hardness", &brush.hardness, .01f, 0.f, 1.f);
    if (ui::Fold("Spacing, terrain filters and overlay")) {
        ui::Float("Spacing", &brush.spacing, .01f, 0.05f, .9f);
        ui::Check("Height range (m)", &brush.filterHeight);
#ifdef EDITOR_NATIVE_TOOLS
        if (brush.filterHeight) {
            ui::Float("Minimum height", &brush.low, .25f, d.meta.baseY, brush.high);
            ui::Float("Maximum height", &brush.high, .25f, brush.low, d.meta.baseY + d.meta.range);
        }
#else
        if (brush.filterHeight)
            ImGui::DragFloatRange2("Elevation",
                                   &brush.low,
                                   &brush.high,
                                   0.25f,
                                   d.meta.baseY,
                                   d.meta.baseY + d.meta.range,
                                   "%.2f");
#endif
        ui::Check("Limit slope", &brush.filterSlope);
        if (brush.filterSlope)
            ui::Float("Max slope", &brush.slope, .01f, 0, 90);
        ui::Float("Overlay", &overlay, .01f, 0, 1);
        ui::Note("Alt picks. Shift smooths. Ctrl restores. Esc cancels the stroke. "
                 "Middle or right drag pans.");
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::PopItemWidth();
#endif
}

bool Panel::draw(glm::vec3& target, float pressure, bool pressureRadius, bool pressureFlow) {
    if (wm::toggle("Scene", !active))
        active = false;
    wm::next("Ecotopes *");
    if (wm::toggle(dirty() ? "Ecotopes *" : "Ecotopes", active))
        active = true;
    wm::hint("Edit world channel weights and resolution in a terrain.meta source folder.");
    if (!active) {
        deactivate();
        return false;
    }
    focus = ui::Focused();
    ui::Push("ecotopeSource");
    if (loading.valid() && loading.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try {
            attach(loading.get());
        } catch (const std::exception& e) {
            message = e.what();
        }
    }
    ui::Disable(dirty() || loading.valid());
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SetNextItemWidth(-135.f);
#endif
#ifdef EDITOR_NATIVE_TOOLS
    if (ui::Edit("Terrain source folder", folder, sizeof(folder)) && folder[0])
        open();
#else
    if (ImGui::InputTextWithHint("##directory",
                                 "Terrain source folder",
                                 folder,
                                 sizeof(folder),
                                 ImGuiInputTextFlags_EnterReturnsTrue) &&
        folder[0])
        open();
#endif
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    if (ui::Button("Browse")) {
        std::string picked;
        if (NativePickFolder(picked) && !picked.empty()) {
            std::snprintf(folder, sizeof(folder), "%s", picked.c_str());
            open();
        }
    }
#ifndef EDITOR_NATIVE_TOOLS
    ImGui::SameLine();
#endif
    if (ui::Button("Open") && folder[0])
        open();
    ui::Enable();
    if (!message.empty())
        ui::Note("%s", message.c_str());
    if (!doc || loading.valid()) {
        if (!loading.valid())
            ui::Note("Choose the folder containing terrain.meta, height PNGs and mask "
                     "PNGs. Presets can mix surface ecotopes, density and coverage. "
                     "A zero weight protects a channel.");
        ui::Pop();
        return true;
    }
    const auto path = doc->root.u8string();
    ui::Note("%s", reinterpret_cast<const char*>(path.c_str()));
    // Keep room for the canvas when the property editors are expanded.
#ifdef EDITOR_NATIVE_TOOLS
    controls();
#else
    const float h = std::max(90.f, ImGui::GetContentRegionAvail().y * .48f);
    if (ImGui::BeginChild("Brush settings", ImVec2(0, h)))
        controls();
    ImGui::EndChild();
#endif
    if (!doc) {
        ui::Pop();
        return true;
    }
    auto& d = *doc;
    const wm::Bounds bounds{d.origin(), d.origin() + d.meta.worldSize};
    const auto eye = wm::xz(target);
    wm::toolbar(
        map,
        bounds,
        eye,
        true,
        true,
        [&] {
            ui::Check("Ecotope colors", &map.ecotopes);
            ui::Check("Mask tiles", &map.tiles);
            ui::Check("Water preview", &map.water);
            if (map.water)
                ui::Float("Sea level", &water, .25f);
        },
        [] {},
        "Paint");
    wm::Canvas canvas{map};
    if (!canvas.begin(bounds, eye)) {
        d.finish();
        ui::Pop();
        return true;
    }
    const auto p = canvas.cursor;
#ifdef EDITOR_NATIVE_TOOLS
    auto& io = canvas.input;
#else
    const auto& io = ImGui::GetIO();
#endif
    const bool inside = canvas.hovered && bounds.contains(p);
    if (canvas.click && inside)
        target = {p.x, d.elevation(p), p.y};
    // Undo/redo may arrive between a release and the next press.
    // Suppress only the remainder of the old gesture.
#ifdef EDITOR_NATIVE_TOOLS
    if (!io.down || io.click)
        suppress = false;
    if (io.escape)
        cancel();
#else
    if (!ImGui::IsMouseDown(0) || ImGui::IsMouseClicked(0))
        suppress = false;
#endif
    Brush applied = brush;
    pressure = std::clamp(pressure, 0.f, 1.f);
    if (pressureRadius)
        applied.radius = std::max(d.pitch(), applied.radius * (.05f + .95f * pressure));
    if (pressureFlow)
        applied.flow *= pressure;
#ifdef EDITOR_NATIVE_TOOLS
    if (io.shift)
        applied.mode = Mode::Smooth;
    if (io.ctrl)
        applied.mode = Mode::Restore;
    if (inside && canvas.painting && !suppress) {
        if (picking || io.alt) {
#else
    if (io.KeyShift)
        applied.mode = Mode::Smooth;
    if (io.KeyCtrl)
        applied.mode = Mode::Restore;
    if (inside && canvas.painting && !suppress) {
        if (picking || io.KeyAlt) {
#endif
            d.finish();
            const auto sample = d.sample(p);
            auto& c = brush.channels;
            const float total = float(std::max(255, int(sample.r) + int(sample.b)));
            c.heath = sample.r / total;
            c.wetland = sample.b / total;
            c.meadow = std::max(0.f, 1 - c.heath - c.wetland);
            c.densityTarget = sample.g / 255.f;
            c.coverageTarget = sample.a / 255.f;
            brush.mode = Mode::Paint;
            picking = false;
            suppress = true;
        } else {
            if (!d.drawing())
                message.clear();
            d.stroke(p, applied);
        }
    } else
        d.finish();
    wm::relief(
        canvas,
        bounds,
        d.meta.baseY,
        d.meta.baseY + d.meta.range,
        water,
        [&](glm::vec2 point) { return d.elevation(point); },
        [&](glm::vec2 point, glm::vec3 base) {
            const auto t = d.sample(point);
            if (overlayChannel >= 3) {
                using namespace tour::worldchannels;
                const auto bank = PaletteBank(std::min(4, overlayChannel - 3));
                if (!d.palette.Enabled(bank))
                    return base;
                const auto weights = WorldPalette::Weights(t.r / 255.f, t.b / 255.f);
                const auto value = d.palette.Blend(bank, weights);
                if (bank == PaletteBank::Simulation)
                    return glm::mix(base, glm::vec3(255.f * value[overlayChannel - 7]), overlay);
                return glm::mix(base, 255.f * glm::convertLinearToSRGB(glm::vec3(value)), overlay);
            }
            if (overlayChannel != 0) {
                const float v = (overlayChannel == 1 ? t.g : t.a) / 255.f;
                return glm::mix(
                    base, glm::mix(glm::vec3(19, 23, 36), glm::vec3(255, 205, 80), v), overlay);
            }
            if (t.a < 128)
                return glm::vec3(23, 24, 28);
            const float heath = t.r / 255.f, wet = t.b / 255.f;
            const auto rgb = glm::vec3(132, 182, 68) * std::max(0.f, 1 - heath - wet) +
                             glm::vec3(215, 125, 61) * heath + glm::vec3(36, 161, 165) * wet;
            return glm::mix(base, rgb, overlay);
        },
        [&](glm::vec2 point, glm::vec3 base, float depth) {
            const auto t = d.sample(point);
            return tour::ui::MapWaterColor(d.palette, glm::vec2(t.r, t.b) / 255.f, depth, base);
        });
    canvas.grid();
    if (map.tiles) {
        const int n = int(smvk::terrain::BlocksPerAxis(d.meta));
        for (int i = 0; i <= n; ++i) {
            const float offset = i * d.meta.gBlock;
            canvas.dl->AddLine(canvas.project(bounds.lo + glm::vec2(offset, 0)),
                               canvas.project({bounds.lo.x + offset, bounds.hi.y}),
                               wm::gold);
            canvas.dl->AddLine(canvas.project(bounds.lo + glm::vec2(0, offset)),
                               canvas.project({bounds.hi.x, bounds.lo.y + offset}),
                               wm::gold);
        }
    }
    canvas.camera(eye, {0, 0});
    char info[112]{};
    if (inside) {
        const auto px = d.sample(p);
        std::snprintf(info,
                      sizeof(info),
                      "Meadow %.0f%%  Heath %.0f%%  Wetland %.0f%%  Density %.0f%%  Solid %.0f%%%s",
                      std::max(0, 255 - px.r - px.b) / 2.55,
                      px.r / 2.55,
                      px.b / 2.55,
                      px.g / 2.55,
                      px.a / 2.55,
                      px.a < 128 ? "   Hole" : "");
        if (overlayChannel >= 7 &&
            d.palette.Enabled(tour::worldchannels::PaletteBank::Simulation)) {
            const auto v = d.palette.Blend(tour::worldchannels::PaletteBank::Simulation,
                                           d.palette.Weights(px.r / 255.f, px.b / 255.f));
            std::snprintf(info,
                          sizeof(info),
                          "Moisture %.2f  Fertility %.2f  Traction %.2f  Warmth %.2f",
                          v.x,
                          v.y,
                          v.z,
                          v.w);
        }
        if (map.tool == wm::Tool::Sculpt) {
            const float radius = applied.radius * map.view.scale;
            const auto cursor = wm::pixel(canvas.mouse);
            canvas.dl->AddCircle(cursor, radius, wm::ink, 64, 3);
            canvas.dl->AddCircle(cursor, radius, wm::paper, 64, 1.5f);
            canvas.dl->AddCircle(cursor, radius * applied.hardness, wm::gold, 48);
        }
    }
    canvas.finish(
        eye,
        [&](glm::vec2 point) -> std::optional<float> {
            if (!bounds.contains(point))
                return {};
            return d.elevation(point);
        },
        info);
    ui::Pop();
    return true;
}
} // namespace editor::ecotope
