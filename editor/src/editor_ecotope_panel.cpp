// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_ecotope_panel.h"
#include "editor_brush_cursor.h"
#include "editor_brush_path.h"
#include "editor_brush_presets.h"
#include "editor_brush_tip_ui.h"
#include "editor_brush_trace.h"
#include "editor_map_layers.h"
#include "editor_map_path.h"
#include <Engine/App/world.h>
#include <Engine/Graph/world_effects.h>
#include <Engine/ImGui/world_map_canvas.h>
#include <Engine/ImGui/world_palette_controls.h>
#include <SDL3/SDL_filesystem.h>
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <glm/gtc/color_space.hpp>
#include <iterator>

namespace editor {
bool NativePickFolder(std::string& path);
}

namespace editor::ecotope {
namespace wm = tour::worldmap;

void Panel::deactivate() {
    radiusDrag = {};
    if (focus && doc && !viewportStroke)
        doc->finish();
    focus = false;
}
bool Panel::cancel() {
    if (viewportStroke)
        return false;
    if (picking) {
        picking = false;
        return true;
    }
    if (!focused() || !doc->drawing())
        return false;
    doc->cancel();
    suppress = true;
    return true;
}
bool Panel::undo() {
    if (!doc)
        return false;
    // Only the remainder of a live gesture needs suppressing. With
    // the map closed, the next contact may come from a different view.
    suppress = suppress || doc->drawing();
    doc->undo();
    return true;
}
bool Panel::redo() {
    if (!doc)
        return false;
    suppress = suppress || doc->drawing();
    doc->redo();
    return true;
}
bool Panel::save() {
    if (!doc)
        return true;
    suppress = suppress || doc->drawing();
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
    if (!source || dirty() || loading.valid() || viewportStroke || (doc && doc->drawing()))
        return false;
    doc = std::move(source);
    ++documentGeneration;
    canopy = {};
    active = true;
    overlay = 1.f;
    map = {};
    paintChange.reset();
    map.ecotopes = true;
    map.water = false;
    map.contours = false;
    map.tiles = false;
    map.tool = wm::Tool::Sculpt;
    brush = {};
    brush.channels.first = doc->ecotopes.rows.empty() ? -1 : 0;
    picking = false;
    suppress = false;
    overlayChannel = previewMode = 0;
    if (requestedLayer >= 0) {
        selectLayer(requestedLayer);
        requestedLayer = -1;
    }
    std::snprintf(presetMenu.name, sizeof(presetMenu.name), "Custom");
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

void Panel::poll() {
    if (loading.valid() && loading.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try {
            attach(loading.get());
        } catch (const std::exception& e) {
            message = e.what();
        }
    }
}

bool Panel::bindScene(const std::filesystem::path& directory) {
    poll();
    if (loading.valid())
        return false;
    if (bound(directory))
        return true;
    if (dirty()) {
        ImGui::TextWrapped(
            "Save or revert the other terrain in World Map before switching sources.");
        return false;
    }
    if (requested != directory || ImGui::Button("Reload source")) {
        requested = directory;
        const auto path = directory.u8string();
        if (path.size() >= sizeof(folder)) {
            message = "Terrain path is too long.";
            return false;
        }
        std::snprintf(folder, sizeof(folder), "%s", reinterpret_cast<const char*>(path.c_str()));
        open();
    }
    return false;
}

bool Panel::pick(glm::vec2 p, bool temporary) {
    if (!doc || doc->drawing())
        return false;
    const auto origin = doc->origin();
    const auto limit = origin + doc->meta.worldSize;
    if (!(p.x >= origin.x && p.y >= origin.y && p.x <= limit.x && p.y <= limit.y))
        return false;
    const auto sample = doc->sample(p);
    auto& c = brush.channels;
    const float total = float(std::max(255, int(sample.r) + int(sample.b)));
    c.heath = sample.r / total;
    c.wetland = sample.b / total;
    c.meadow = std::max(0.f, 1 - c.heath - c.wetland);
    c.useSample(doc->painted(p));
    c.densityOp = c.coverageOp = "set";
    setTargets(sample.g / 255.f, sample.a / 255.f);
    if (!temporary) {
        brush.mode = Mode::Paint;
        map.tool = wm::Tool::Sculpt;
    }
    picking = suppress = false;
    return true;
}

void Panel::paint(glm::vec2 p,
                  float radiusScale,
                  float flowScale,
                  bool restore,
                  const smvk::terrain::TerrainHField* surface,
                  bool smooth) {
    if (!doc || (doc->drawing() && !viewportStroke))
        return;
    viewportStroke = true;
    if (picking) {
        pick(p);
        suppress = true;
    }
    if (suppress)
        return;
    if (!doc->drawing())
        message.clear();
    const auto applied = brush.applied(doc->pitch(), radiusScale, flowScale, smooth, restore);
    strokePath(std::span(&p, 1), applied, surface);
}

void Panel::strokePath(std::span<const glm::vec2> points,
                       const Brush& applied,
                       const smvk::terrain::TerrainHField* surface) {
    if (points.empty())
        return;
    const auto revision = doc->previewRevision();
    const auto from = doc->lastHit().value_or(points.front());
    doc->strokePath(points, applied, surface);
    if (!map.reliefKey || revision == doc->previewRevision())
        return;
    if (map.reliefKey->source.revision == revision)
        paintChange.reset();
    else if (!paintChange || paintRevision != revision) {
        // An undo, cancellation or another writer changed the document.
        // Leave the map's full refresh path in charge.
        paintChange.reset();
        return;
    }
    auto lo = from, hi = from;
    for (auto at : points) {
        lo = glm::min(lo, at);
        hi = glm::max(hi, at);
    }
    float pad = applied.radius + doc->pitch();
    if (paintChange) {
        paintChange->lo = glm::min(paintChange->lo, lo - pad);
        paintChange->hi = glm::max(paintChange->hi, hi + pad);
    } else
        paintChange = wm::Bounds{lo - pad, hi + pad};
    paintRevision = doc->previewRevision();
}

void Panel::finishViewport(bool cancel) {
    if (!viewportStroke)
        return;
    viewportStroke = false;
    if (doc) {
        if (cancel)
            doc->cancel();
        else
            doc->finish();
    }
    suppress = false;
}

// Only the matching registry can resolve a channel operation. Keep this
// binding shared between the menus, TCP enumeration and exact key lookup.
template <class Paint, class Visitor>
static void VisitOperation(Paint& paint, Panel::Surface channel, Visitor visit) {
    switch (channel) {
    case Panel::Surface::Ecotope:
        visit(paint.ecotopeOp, editor::brush::PaletteMasks());
        break;
    case Panel::Surface::Density:
        visit(paint.densityOp, editor::brush::ScalarMasks());
        break;
    case Panel::Surface::Coverage:
        visit(paint.coverageOp, editor::brush::ScalarMasks());
        break;
    default:
        break;
    }
}

std::optional<Panel::Operation> Panel::operation(Surface channel,
                                                 std::optional<size_t> cursor) const {
    std::optional<Operation> out;
    VisitOperation(brush.channels, channel, [&](const auto& current, const auto& registry) {
        const auto& entries = registry.Entries();
        if (cursor && *cursor >= entries.size())
            return;
        const auto it = cursor ? std::next(entries.begin(), *cursor) : entries.find(current);
        if (it != entries.end())
            out = Operation{it->first, it->second.label, entries.size(), it->first == current};
    });
    return out;
}

bool Panel::selectOperation(Surface channel, std::string_view key) {
    if (!doc || doc->drawing())
        return false;
    bool applied = false;
    VisitOperation(brush.channels, channel, [&](auto& current, const auto& registry) {
        if (registry.Find(key)) {
            current = key;
            applied = true;
        }
    });
    if (applied) {
        brush.mode = Mode::Paint;
        map.tool = wm::Tool::Sculpt;
        picking = suppress = false;
    }
    return applied;
}

void Panel::operationControl(Surface channel, const char* label) {
    VisitOperation(brush.channels, channel, [&](const auto& id, const auto& registry) {
        const auto* op = registry.Find(id);
        if (ImGui::BeginCombo(label, op ? op->label.c_str() : "Unavailable")) {
            for (const auto& [key, entry] : registry.Entries()) {
                ImGui::PushID(key.c_str());
                if (ImGui::Selectable(entry.label.c_str(), key == id))
                    selectOperation(channel, key);
                ImGui::SetItemTooltip("%s", key.c_str());
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    });
}

void Panel::paintOnly(int layer) {
    if (layer < 0 || layer > 2)
        return;
    setWeights(float(layer == 0), float(layer == 1), float(layer == 2));
}

void Panel::setWeights(float ecotope, float density, float coverage) {
    auto& c = brush.channels;
    c.ecotope = ecotope;
    c.density = density;
    c.coverage = coverage;
    const float weights[]{ecotope, density, coverage};
    if (weights[previewMode] == 0) {
        previewMode = ecotope > 0 ? 0 : density > 0 ? 1 : 2;
        if (overlayChannel < 3)
            overlayChannel = previewMode;
    }
    picking = suppress = false;
}

void Panel::setTargets(float density, float coverage) {
    auto& c = brush.channels;
    c.densityTarget = density;
    c.coverageTarget = coverage;
}

bool Panel::setElevation(float low, float high) {
    if (!doc || !std::isfinite(low) || !std::isfinite(high) || low > high ||
        low < doc->meta.baseY || high > doc->meta.baseY + doc->meta.range)
        return false;
    brush.low = low;
    brush.high = high;
    brush.filterHeight = true;
    return true;
}

bool Panel::setSlope(float degrees) {
    if (!(degrees >= 0 && degrees <= 90))
        return false;
    brush.slope = degrees;
    brush.filterSlope = true;
    return true;
}

void Panel::terrainFilters() {
    // Use the entire terrain extent even on a narrow dock. Ctrl-click
    // provides exact metre values without dragging across a mountain.
    const float lo = doc->meta.baseY, hi = lo + doc->meta.range;
    constexpr auto clamp = ImGuiSliderFlags_AlwaysClamp;
    ImGui::Checkbox("Height range (m)", &brush.filterHeight);
    if (brush.filterHeight) {
        float low = brush.low, high = brush.high;
        if (ImGui::SliderFloat("Min height", &low, lo, hi, "%.2f m", clamp))
            setElevation(low, std::clamp(high, low, hi));
        ImGui::SetItemTooltip("Ctrl-click to type an exact elevation.");
        if (ImGui::SliderFloat("Max height", &high, lo, hi, "%.2f m", clamp))
            setElevation(std::clamp(brush.low, lo, high), high);
        ImGui::SetItemTooltip("Ctrl-click to type an exact elevation.");
    }
    ImGui::Checkbox("Limit slope", &brush.filterSlope);
    if (brush.filterSlope) {
        float slope = brush.slope;
        if (ImGui::SliderFloat("Max slope", &slope, 0, 90, "%.1f deg", clamp))
            setSlope(slope);
    }
}

void Panel::channelSelector(bool viewport) {
    auto& c = brush.channels;
    const int enabled = (c.ecotope > 0) + (c.density > 0) + (c.coverage > 0);
    if (enabled == 1)
        previewMode = c.ecotope > 0 ? 0 : c.density > 0 ? 1 : 2;
    constexpr const char* names[] = {"Ecotope weights", "Placement density", "Terrain coverage"};
    if (viewport) {
        ImGui::Checkbox("3D overlay", &showOverlay);
        ImGui::SameLine();
        ImGui::SetNextItemWidth(-1);
    }
    if (ImGui::BeginCombo(viewport ? "##channel" : "Layer",
                          enabled ? names[previewMode] : "No channels")) {
        ImGui::SeparatorText("Paint only");
        for (int i = 0; i < 3; ++i) {
            if (ImGui::Selectable(names[i], enabled == 1 && previewMode == i)) {
                paintOnly(i);
                if (!viewport)
                    overlayChannel = i;
            }
        }
        if (enabled > 1) {
            ImGui::SeparatorText("Preview weighted mix");
            ImGui::PushID("mixed");
            for (int i = 0; i < 3; ++i)
                if (ImGui::Selectable(names[i], previewMode == i)) {
                    previewMode = i;
                    if (!viewport)
                        overlayChannel = i;
                }
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    if (enabled > 1)
        ImGui::TextWrapped("Mix   Ecotope %.0f%%   Density %.0f%%   Coverage %.0f%%",
                           c.ecotope * 100.f,
                           c.density * 100.f,
                           c.coverage * 100.f);
}

void Panel::channelTargets() {
    ImGui::Checkbox("Preview dab", &showDab);
    ImGui::SetItemTooltip(
        "Hover to count changed mask cells before painting. Includes holes cut or filled.");
    auto& c = brush.channels;
    if (c.ecotope > 0)
        ecotopeControls();
    if (brush.mode != Mode::Paint)
        return;
    if (c.density > 0) {
        operationControl(Surface::Density, "Density op");
        ImGui::SliderFloat(
            "Density target", &c.densityTarget, 0, 1, "%.3f", ImGuiSliderFlags_AlwaysClamp);
    }
    if (c.coverage > 0) {
        operationControl(Surface::Coverage, "Coverage op");
        ImGui::SliderFloat(
            "Solid target", &c.coverageTarget, 0, 1, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::TextWrapped("Coverage below 0.5 cuts holes. Use Set with a target of 1 to fill.");
    }
}

void Panel::channelControls(glm::vec2 p, bool onMap) {
    if (!doc)
        return;
    if (!ImGui::IsMouseDown(0) && !doc->drawing())
        suppress = false;
    if (onMap)
        p = mapSample;
    const auto sample = doc->sample(p);
    const int meadow = std::max(0, 255 - int(sample.r) - int(sample.b));
    const float label =
        ImGui::CalcTextSize("Row operation").x + 2 * ImGui::GetStyle().ItemSpacing.x;
    ImGui::PushItemWidth(-label);
    channelSelector(!onMap);
    presets();
    if (ImGui::TreeNode("Sample preview")) {
        // A local, north-up preview of the actual painted samples. Fixed work
        // independent of source dimensions, centered on the last brush hit.
        const float width = std::max(32.f, ImGui::GetContentRegionAvail().x);
        const float height = std::clamp(width * .38f, 68.f, 140.f);
        const float scale = std::max(brush.radius * 6.f, doc->pitch() * 48.f) / height;
        const auto a = ImGui::GetCursorScreenPos();
        auto* dl = ImGui::GetWindowDrawList();
        const auto loc = [&](float x, float z) { return ImVec2(a.x + x, a.y + z); };
        constexpr int cols = 96, rows = 36;
        for (int z = 0; z < rows; ++z)
            for (int x = 0; x < cols; ++x) {
                const float u = width / cols, v = height / rows;
                const auto texel = doc->sample(
                    p +
                    glm::vec2((x + .5f) * u - width * .5f, (z + .5f) * v - height * .5f) * scale);
                glm::vec3 color;
                if (!previewMode) {
                    const float heath = texel.r / 255.f, wet = texel.b / 255.f;
                    color = wm::ecotopeColor(heath, wet);
                } else {
                    const float value = (previewMode == 1 ? texel.g : texel.a) / 255.f;
                    color = glm::mix(glm::vec3(30, 34, 41), glm::vec3(106, 233, 200), value);
                }
                if (texel.a < 128 && previewMode != 2)
                    color = glm::vec3(24);
                dl->AddRectFilled(loc(x * u, z * v),
                                  loc((x + 1) * u + .5f, (z + 1) * v + .5f),
                                  IM_COL32(int(color.r), int(color.g), int(color.b), 255));
            }
        dl->AddCircle(
            loc(width * .5f, height * .5f), brush.radius / scale, IM_COL32_WHITE, 40, 1.5f);
        dl->AddCircleFilled(loc(width * .5f, height * .5f), 2, IM_COL32_WHITE);
        ImGui::Dummy({width, height + 2.f});
        if (!previewMode) {
            const auto mix = doc->painted(p);
            for (unsigned i = 0; i < mix.weight.size(); ++i)
                if (mix.weight[i])
                    ImGui::Text("%u  %s  %.0f%%",
                                unsigned(mix.index[i]),
                                doc->ecotopes.rows[mix.index[i]].Name(),
                                mix.weight[i] * (100.f / 255.f));
            const float values[] = {float(meadow), float(sample.r), float(sample.b)};
            const char* legend[] = {"Base", "Red", "Blue"};
            for (int i = 0; i < 3; i++) {
                if (i)
                    ImGui::SameLine();
                const auto tint = wm::ecotopeColor(i == 1, i == 2) / 255.f;
                const auto p = ImGui::GetCursorScreenPos();
                const auto u = ImGui::GetFontSize();
                ImGui::GetWindowDrawList()->AddRectFilled(
                    {p.x, p.y + u * .2f},
                    {p.x + .65f * u, p.y + u * .85f},
                    ImGui::GetColorU32(ImVec4(tint.r, tint.g, tint.b, 1.f)),
                    2.f);
                ImGui::Dummy({u * .6f, u});
                ImGui::SameLine(0, 4.f);
                ImGui::Text("%s %.0f%%", legend[i], values[i] * (100.f / 255.f));
            }
        } else
            ImGui::Text("Sample %.3f", (previewMode == 1 ? sample.g : sample.a) / 255.f);
        ImGui::TreePop();
    }
    ImGui::SeparatorText("Brush");
    int op = int(brush.mode);
    ImGui::SetNextItemWidth(-85);
    if (ImGui::Combo("##mode", &op, "Paint\0Smooth\0Restore\0")) {
        brush.mode = Mode(op);
        if (onMap)
            map.tool = wm::Tool::Sculpt;
        picking = false;
    }
    ImGui::SameLine();
    if (ImGui::Button(picking ? "Picking" : "Pick"))
        togglePick();
    ImGui::SetItemTooltip("Sample palette and channel values. Alt + click samples temporarily.");
    editor::brush::Value(
        "Radius", brush.radius, doc->pitch(), doc->maxBrushRadius(), "%.2f m", true);
    editor::brush::Value("Flow", brush.flow, .01f, 1.f);
    editor::brush::Value("Hardness", brush.hardness, 0.f, 1.f);
    editor::brush::Value("Spacing", brush.spacing, .05f, .9f);
    ImGui::SetItemTooltip("Distance between stamps as a fraction of brush radius.");
    editor::brush::DrawTipControls(brush.tip, false, brush.radius, true, false, brush.hardness);
    ImGui::SeparatorText("Targets");
    channelTargets();
    if (ImGui::TreeNode("Elevation and slope")) {
        terrainFilters();
        ImGui::TreePop();
    }
    ImGui::PopItemWidth();
    if (!brush.channels.valid())
        ImGui::TextWrapped("Give at least one channel a nonzero weight.");
}

bool Panel::selectRows(int first, int second, float blend) {
    if (!doc || doc->drawing())
        return false;
    const auto count = int(doc->ecotopes.rows.size());
    if (first < 0 || first >= count || second < -1 || second >= count ||
        !(blend >= 0 && blend <= 1))
        return false;
    auto& c = brush.channels;
    c.useRows(first);
    c.second = second;
    c.blend = second >= 0 ? blend : 0.f;
    brush.mode = Mode::Paint;
    map.tool = wm::Tool::Sculpt;
    // A previous map undo may have suppressed the rest of that drag.
    // Selecting a target starts a fresh gesture even with the map closed.
    suppress = picking = false;
    return true;
}

void Panel::ecotopeControls() {
    auto& rows = doc->ecotopes.rows;
    auto& c = brush.channels;
    operationControl(Surface::Ecotope, "Row operation");
    if (c.picked) {
        ImGui::TextDisabled("Sampled mix");
        for (size_t i = 0; i < c.picked->index.size(); ++i) {
            const size_t id = c.picked->index[i];
            if (c.picked->weight[i])
                ImGui::TextWrapped("%u%%  %s",
                                   unsigned(std::lround(c.picked->weight[i] / 2.55f)),
                                   id < rows.size() ? rows[id].Name() : "Missing row");
        }
        ImGui::TextDisabled("%.1f%% source retained", (255u - c.picked->Total()) / 2.55f);
    }
    auto label = [&](int i) {
        if (c.picked && i < 0)
            return std::string("Sampled mix");
        if (i < 0)
            return std::string("Foundation mix");
        return std::to_string(i) + "  " + (i < int(rows.size()) ? rows[i].Name() : "Missing row");
    };
    auto choose = [&](const char* title, int id, bool secondary) {
        if (ImGui::BeginCombo(title, label(id).c_str())) {
            for (int i = 0; i < int(rows.size()); ++i) {
                ImGui::PushID(i);
                if (ImGui::Selectable(label(i).c_str(), i == id)) {
                    if (secondary)
                        selectRows(c.first, i, c.blend);
                    else
                        selectRows(i, c.second < int(rows.size()) ? c.second : -1, c.blend);
                }
                ImGui::PopID();
            }
            ImGui::EndCombo();
        }
    };
    choose("Ecotope", c.first, false);
    if (c.first >= 0 && c.first < int(rows.size()) && rows.size() > 1) {
        bool blending = c.second >= 0;
        if (ImGui::Checkbox("Blend rows", &blending)) {
            selectRows(c.first, blending ? (c.first + 1) % int(rows.size()) : -1, .5f);
        }
        if (blending) {
            choose("Second", c.second, true);
            ImGui::SliderFloat("Blend", &c.blend, 0, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        }
    }
    if (!c.hasRows(rows.size()))
        ImGui::TextWrapped(
            "This preset uses an unavailable palette row. Choose a valid index to paint.");
    if (!ImGui::TreeNode("Ecotope table"))
        return;
    ImGui::BeginDisabled(doc->drawing());
    if (ImGui::BeginTable("##indices", 2, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV)) {
        ImGui::TableSetupColumn("ID", ImGuiTableColumnFlags_WidthFixed, 33.f);
        ImGui::TableSetupColumn("Ecotope");
        ImGui::TableHeadersRow();
        for (int i = 0; i < int(rows.size()); ++i) {
            ImGui::PushID(i);
            ImGui::TableNextColumn();
            ImGui::Text("%d", i);
            ImGui::TableNextColumn();
            if (ImGui::Selectable(rows[i].Name(), i == c.first))
                selectRows(i);
            ImGui::PopID();
        }
        ImGui::EndTable();
    }
    if (!rows.empty() && ImGui::TreeNode("Source mask bindings")) {
        ImGui::TextWrapped("Choose which biome contributes placement dependencies for "
                           "each unpainted source component.");
        const char* components[] = {"Base", "Red", "Blue"};
        auto& bindings = doc->ecotopes.foundation;
        for (unsigned k = 0; k < bindings.size(); ++k) {
            auto& id = bindings[k];
            const char* current = id == EcotopeTable::Unbound ? "None" : rows[id].Name();
            if (ImGui::BeginCombo(components[k], current)) {
                if (ImGui::Selectable("None", id == EcotopeTable::Unbound))
                    id = EcotopeTable::Unbound;
                for (unsigned j = 0; j < rows.size(); ++j) {
                    ImGui::PushID(int(j));
                    if (ImGui::Selectable(label(int(j)).c_str(), id == j))
                        id = uint8_t(j);
                    ImGui::PopID();
                }
                ImGui::EndCombo();
            }
        }
        ImGui::TreePop();
    }
    ImGui::BeginDisabled(rows.size() >= EcotopeTable::Capacity);
    if (ImGui::Button("Add ecotope")) {
        c.useRows(int(rows.size()));
        rows.push_back({"Ecotope " + std::to_string(c.first), 0, 0});
    }
    ImGui::EndDisabled();
    if (c.first >= 0 && c.first < int(rows.size())) {
        auto& row = rows[c.first];
        ImGui::PushID(c.first);
        char name[tour::worldchannels::EcotopeRow::MaxNameBytes + 1]{};
        std::snprintf(name, sizeof(name), "%s", row.Name());
        if (ImGui::InputText("Name", name, sizeof(name)) && name[0])
            row.SetName(name);
        ImGui::TextDisabled("Surface weights for row %d", c.first);
        int h = row.heath, w = row.wetland;
        if (ImGui::SliderInt("Red", &h, 0, 255, "%d", ImGuiSliderFlags_AlwaysClamp))
            w = std::min(w, 255 - h);
        if (ImGui::SliderInt("Blue", &w, 0, 255, "%d", ImGuiSliderFlags_AlwaysClamp))
            h = std::min(h, 255 - w);
        row.heath = uint8_t(h);
        row.wetland = uint8_t(w);
        ImGui::Text("Base   %d", 255 - h - w);
        ImGui::PopID();
    }
    ImGui::EndDisabled();
    ImGui::TreePop();
}

bool Panel::applyPreset(const editor::brush::Preset& p) {
    if (!doc || p.kind != editor::brush::Kind::WorldChannels || !editor::brush::Valid(p) ||
        (p.operation == int(Mode::Paint) && p.channels.ecotope > 0 &&
         !p.channels.hasRows(doc->ecotopes.rows.size())))
        return false;
    std::snprintf(presetMenu.name, sizeof(presetMenu.name), "%s", p.name.c_str());
    brush.mode = Mode(p.operation);
    brush.channels = p.channels;
    setWeights(p.channels.ecotope, p.channels.density, p.channels.coverage);
    brush.tip = p.tip;
    pressureSize = p.pressureRadius;
    pressureStrength = p.pressureStrength;
    brush.radius = std::clamp(p.radius, doc->pitch(), doc->maxBrushRadius());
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
    return true;
}

void Panel::presets() {
    namespace assets = editor::brush;
    assets::DrawPresetAsset(
        presetMenu,
        assets::Kind::WorldChannels,
        brush.tip,
        brush.radius,
        false,
        false,
        brush.hardness,
        [&](const assets::Preset& p) {
            if (!applyPreset(p))
                message = "This preset needs a palette row missing from the current terrain.";
        },
        [&] {
            assets::Preset p;
            p.operation = int(brush.mode);
            p.channels = brush.channels;
            p.tip = brush.tip;
            p.pressureRadius = pressureSize;
            p.pressureStrength = pressureStrength;
            p.hardness = brush.hardness;
            p.radius = brush.radius;
            p.strength = brush.flow;
            p.spacing = brush.spacing;
            p.low = brush.low;
            p.high = brush.high;
            p.filterHeight = brush.filterHeight;
            p.filterSlope = brush.filterSlope;
            p.slope = brush.slope;
            return p;
        });
    if (ImGui::TreeNode("World channel weights and targets")) {
        ImGui::Checkbox("Pressure affects strength", &pressureStrength);
        ImGui::Checkbox("Pressure affects radius", &pressureSize);
        auto& c = brush.channels;
        auto knob = [](const char* name, float& value) {
            return ImGui::SliderFloat(name, &value, 0, 1, "%.3f", ImGuiSliderFlags_AlwaysClamp);
        };
        ImGui::SeparatorText("surface.ecotope");
        float ecotopeValue = c.ecotope;
        if (knob("Ecotope weight", ecotopeValue))
            setWeights(ecotopeValue, c.density, c.coverage);
        if (ImGui::Button("Mix foundation rows")) {
            c.useRows();
        }
        glm::vec3 w(c.meadow, c.heath, c.wetland);
        const char* labels[] = {"Base", "Red", "Blue"};
        for (int i = 0; i < 3; ++i) {
            float amount = w[i];
            if (ImGui::SliderFloat(
                    labels[i], &amount, 0, 1, "%.3f", ImGuiSliderFlags_AlwaysClamp)) {
                int j = (i + 1) % 3, k = (i + 2) % 3;
                const float sum = w[j] + w[k];
                w[j] = (1 - amount) * (sum > 0 ? w[j] / sum : .5f);
                w[k] = std::max(0.f, 1 - amount - w[j]);
                w[i] = amount;
                c.useRows();
                c.meadow = w[0];
                c.heath = w[1];
                c.wetland = w[2];
                brush.mode = Mode::Paint;
                map.tool = wm::Tool::Sculpt;
                picking = false;
            }
        }
        ImGui::SeparatorText("placement.density");
        float densityValue = c.density;
        if (knob("Density weight", densityValue))
            setWeights(c.ecotope, densityValue, c.coverage);
        ImGui::SeparatorText("terrain.coverage");
        float coverageValue = c.coverage;
        if (knob("Coverage weight", coverageValue))
            setWeights(c.ecotope, c.density, coverageValue);
        ImGui::TextWrapped("Zero weight locks a channel. Adjust active targets above.");
        ImGui::TreePop();
    }
}

std::vector<GridChannel> Panel::gridChannels(const tour::World* world) const {
    using namespace tour::worldchannels;
    std::vector<GridChannel> rows;
    if (!doc)
        return rows;
    const auto& g = doc->grid;
    const auto& profile = doc->resolution;
    const auto masks = profile.Textures(SourceGrid::maskTile);
    // S numbers are the serialized resolution slots, not invented registry IDs.
    auto surface = [&](Surface kind, std::string packing, std::string precision) {
        const auto i = size_t(kind);
        const auto width = kind == Surface::Height ? g.width() : g.maskWidth();
        rows.push_back({"S" + std::to_string(i),
                        std::string(profile.names[i]),
                        std::move(packing),
                        std::move(precision),
                        width,
                        profile.Cells(kind, width),
                        g.metres});
    };
    surface(Surface::Height, "RG hi/lo > R16", "UNORM16");
    surface(Surface::Ecotope, masks.count == 1 ? "RB > RGBA.RB" : "RB > RG.RG", "2 x UNORM8");
    surface(Surface::Density,
            masks.count == 1   ? "G > RGBA.G"
            : masks.count == 2 ? "G > RG.R"
                               : "G > R",
            "UNORM8");
    surface(Surface::Coverage,
            masks.count == 1   ? "A > RGBA.A"
            : masks.count == 2 ? "A > RG.G"
                               : "A > R",
            "UNORM8");
    const auto nav = unsigned(Surface::Navigation);
    rows.push_back({"S" + std::to_string(nav),
                    std::string(profile.names[nav]),
                    "Walkable cells",
                    "Mesh",
                    64,
                    profile.Cells(Surface::Navigation, 64),
                    64.});
    rows.push_back({"ECO2",
                    "Painted ecotopes",
                    "RLE IDs + weights",
                    "4 x U8 + 4 x U8",
                    g.maskWidth(),
                    0,
                    g.metres});
    // Descriptors with shared border samples cover N-1 intervals. Only
    // terrain-bound fields acquire the new extent. Others keep their own.
    if (world && world->channels)
        world->channels->ForEachDescriptor([&](const ChannelDesc& d) {
            char id[24];
            std::snprintf(id, sizeof(id), "%016llX", static_cast<unsigned long long>(d.id));
            const unsigned cells =
                d.domain == Domain::Surface2D && d.samplesPerAxis ? d.samplesPerAxis - 1 : 0;
            GridChannel row{id, d.name, "Provider", "Opaque", cells, 0, d.cellSizeMeters};
            if (d.id == CloudCoverChannel::Id) {
                const auto* clouds = world->channels->Get<CloudCoverChannel>(d.id);
                const bool convection = clouds && !clouds->Map().convection.empty();
                row.packing = convection ? "Cover + convection" : "Cover";
                row.precision = convection ? "2 x UNORM8" : "UNORM8";
                row.metres = g.metres;
            } else if (d.id == WindChannel::Id) {
                row.packing = "Velocity XZ";
                row.precision = "2 x SNORM8";
                row.metres = g.metres;
            } else if (d.id == WeatherChannel::Id) {
                row.packing = "Derived profile";
                row.precision = "Float32";
                row.width = 0;
            } else {
                if (d.domain == Domain::SpatialObjects)
                    row.packing = "Spatial objects";
                else if (d.domain == Domain::Volume3D)
                    row.packing = "Volume";
                else if (d.values != ValueKind::Opaque)
                    row.packing = "Surface";
                switch (d.values) {
                case ValueKind::Float32:
                    row.precision = "Float32";
                    break;
                case ValueKind::UInt8:
                    row.precision = "UInt8";
                    break;
                case ValueKind::Vector2:
                    row.precision = "Vector2";
                    break;
                case ValueKind::Vector3:
                    row.precision = "Vector3";
                    break;
                case ValueKind::Opaque:
                    break;
                }
            }
            rows.push_back(std::move(row));
        });
    for (size_t i = 0; i < doc->ecotopes.rows.size(); ++i)
        rows.push_back({"E" + std::to_string(i),
                        doc->ecotopes.rows[i].Name(),
                        "ECO2 row weight",
                        "UNORM8",
                        g.maskWidth(),
                        0,
                        g.metres});
    return rows;
}

namespace {
void channelTable(const std::vector<GridChannel>& rows) {
    const auto line = ImGui::GetTextLineHeightWithSpacing();
    if (!ImGui::BeginTable("##resize_channels",
                           7,
                           ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerV |
                               ImGuiTableFlags_ScrollY | ImGuiTableFlags_ScrollX |
                               ImGuiTableFlags_Resizable,
                           {0, line * std::min(11.f, float(rows.size() + 2))}))
        return;
    ImGui::TableSetupScrollFreeze(0, 1);
    auto col = [](const char* title, float width) {
        ImGui::TableSetupColumn(title, ImGuiTableColumnFlags_WidthFixed, width);
    };
    col("Channel", 198);
    col("# ID", 183);
    col("Packing", 173);
    col("Precision", 141);
    col("Cells/side", 95);
    col("Texels/m", 101);
    col("Cooked/m", 101);
    ImGui::TableHeadersRow();
    for (const auto& row : rows) {
        ImGui::TableNextRow();
        auto cell = [](const std::string& value) {
            ImGui::TableNextColumn();
            ImGui::TextUnformatted(value.c_str());
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s", value.c_str());
        };
        cell(row.name);
        cell(row.id);
        cell(row.packing);
        cell(row.precision);
        ImGui::TableNextColumn();
        if (row.width)
            ImGui::Text("%u", row.width);
        else
            ImGui::TextDisabled("-");
        for (auto n : {row.width, row.cooked}) {
            ImGui::TableNextColumn();
            if (n && row.metres > 0)
                ImGui::Text("%.6g", row.density(n));
            else
                ImGui::TextDisabled("-");
        }
    }
    ImGui::EndTable();
}
} // namespace

bool Panel::resizeWorld(const std::filesystem::path& directory,
                        bool busy,
                        const tour::World* world) {
    if (std::exchange(requestResize, false)) {
        resizeBound = false;
        ImGui::OpenPopup("Resize World");
    }
    const auto* viewport = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(viewport->GetCenter(), ImGuiCond_Always, {.5f, .5f});
    ImGui::SetNextWindowSize({std::min(1120.f, viewport->WorkSize.x * .95f), 0}, ImGuiCond_Always);
    ImGui::SetNextWindowSizeConstraints({0, 0},
                                        {viewport->WorkSize.x, viewport->WorkSize.y * .94f});
    if (!ImGui::BeginPopupModal("Resize World", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
        return false;
    bool copy = false;
    if (directory.empty() || !bindScene(directory)) {
        ImGui::TextWrapped("%s",
                           directory.empty() ? "Open a terrain scene first." : message.c_str());
        if (ImGui::Button("Close"))
            ImGui::CloseCurrentPopup();
    } else {
        auto& grid = doc->grid;
        if (!resizeBound) {
            beforeResize = grid;
            resizeBound = true;
        }
        const auto src = doc->originalGrid();
        ImGui::TextDisabled("Source   %.2f m square    %u height    %u channels",
                            src.metres,
                            src.width(),
                            src.maskWidth());
        const bool columns =
            ImGui::GetContentRegionAvail().x > 960 && ImGui::BeginTable("##resizefields", 2);
        if (columns)
            ImGui::TableNextColumn();
        ImGui::SeparatorText("Dimensions");
        ImGui::PushItemWidth(278);
        float extent = grid.metres;
        if (ImGui::InputFloat("World side (m)", &extent, 0, 0, "%.2f") && std::isfinite(extent))
            grid.metres = extent;
        auto samples = [](const char* title, unsigned& n, unsigned tile, unsigned max) {
            int pixels = int(n * tile);
            if (ImGui::InputInt(title, &pixels, int(tile), int(tile) * 4)) {
                const auto clamped = std::clamp(pixels, int(tile), int(max * tile));
                n = unsigned(clamped + tile / 2) / tile;
            }
            ImGui::SetItemTooltip("Square grid in steps of %u pixels, up to %u.", tile, max * tile);
        };
        samples("Height samples", grid.tiles, SourceGrid::tile, SourceGrid::maxTiles);
        samples("Channel texels", grid.blocks, SourceGrid::maskTile, SourceGrid::maxBlocks);
        float pitch = grid.pitch(grid.metres);
        if (ImGui::InputFloat("Metres / height sample", &pitch, 0, 0, "%.4f"))
            grid.setPitch(grid.metres, pitch);
        int filter = int(grid.filter);
        if (ImGui::Combo(
                "Resample", &filter, "Adaptive (area / bilinear)\0Nearest neighbour\0Bilinear\0"))
            grid.filter = Resample(filter);
        ImGui::PopItemWidth();
        if (ImGui::Button("Half maps")) {
            grid.tiles = std::max(1u, grid.tiles / 2);
            grid.blocks = std::max(1u, grid.blocks / 2);
        }
        ImGui::SameLine();
        if (ImGui::Button("Double maps")) {
            grid.tiles = std::min(SourceGrid::maxTiles, grid.tiles * 2);
            grid.blocks = std::min(SourceGrid::maxBlocks, grid.blocks * 2);
        }
        ImGui::SameLine();
        if (ImGui::Button("Reset"))
            grid = src;
        if (columns)
            ImGui::TableNextColumn();
        ImGui::SeparatorText("New terrain and scene");
        ImGui::Text("Heights    %u x %u    %.4f m/sample",
                    grid.width(),
                    grid.width(),
                    grid.pitch(grid.metres));
        ImGui::Text("Channels   %u x %u    %.4f m/texel",
                    grid.maskWidth(),
                    grid.maskWidth(),
                    grid.metres / grid.maskWidth());
        ImGui::TextDisabled("Raw channel data   %.1f MiB",
                            double(grid.maskWidth()) * grid.maskWidth() * 4 / 1048576.);
        ImGui::TextWrapped("The terrain stays centred. Elevations, scene objects and splines keep "
                           "their world units. Ecotope IDs use nearest neighbour.");
        if (columns)
            ImGui::EndTable();
        ImGui::SeparatorText("Channels at the proposed size");
        channelTable(gridChannels(world));
        ImGui::TextDisabled("S = surface slot    E = ecotope row    Hex = registry ID    > = "
                            "source to cook    - = no separate grid");
        if (!grid.valid())
            ImGui::TextWrapped("Choose a positive side up to %.0f metres.",
                               tour::limits::MaxTerrainWorldSizeMeters);
        if (dirty())
            ImGui::TextWrapped("Save channel changes before resizing.");
        ImGui::Separator();
        ImGui::BeginDisabled(!grid.valid() || !doc->resizing() || dirty() || doc->drawing() ||
                             busy);
        if (ImGui::Button("Create resized copy")) {
            copy = true;
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Cancel") || ImGui::IsKeyPressed(ImGuiKey_Escape, false)) {
            grid = beforeResize;
            ImGui::CloseCurrentPopup();
        }
    }
    ImGui::EndPopup();
    return copy;
}

void Panel::resolutions() {
    using namespace tour::worldchannels;
    if (!doc || !ImGui::TreeNode("World resolution"))
        return;
    const auto world = doc->meta.worldSize;
    const auto width = doc->sourceWidth();
    ImGui::TextDisabled("%.1f m square   %u x %u", world, width, width);
    ImGui::SeparatorText("Channel cooking");
    auto& r = doc->resolution;
    const char* current = "Custom";
    constexpr const char* names[] = {"Full", "Balanced", "Half", "Quarter"};
    for (size_t i = 0; i < worldPresets.size(); ++i) {
        ResolutionProfile preset;
        if (setWorldPreset(preset, worldPresets[i]) && preset == r)
            current = names[i];
    }
    ImGui::PushItemWidth(116);
    if (ImGui::BeginCombo("World preset", current)) {
        for (size_t i = 0; i < worldPresets.size(); ++i)
            if (ImGui::Selectable(names[i], current == names[i]))
                setWorldPreset(r, worldPresets[i]);
        ImGui::EndCombo();
    }
    ImGui::PopItemWidth();
    ImGui::TextWrapped("Presets replace all overrides. Balanced halves ecotope and density only.");
    ImGui::PushTextWrapPos(0.f);
    ImGui::TextDisabled("Cooked heights  %u x %u   %.3f m/sample",
                        r.Cells(Surface::Height, width),
                        r.Cells(Surface::Height, width),
                        world / r.Cells(Surface::Height, width));
    ImGui::PopTextWrapPos();
    if (ImGui::Button("Reset to saved resolution")) {
        r = doc->meta.resolution;
        doc->grid = doc->originalGrid();
    }
    if (!ImGui::TreeNode("Channel overrides")) {
        ImGui::TreePop();
        return;
    }
    auto choice = [](const char* label, Resolution& value, bool inherit) {
        if (ImGui::BeginCombo(label, ResolutionProfile::Label(value).data())) {
            for (auto v :
                 {Resolution::Inherit, Resolution::Full, Resolution::Half, Resolution::Quarter}) {
                if (v == Resolution::Inherit && !inherit)
                    continue;
                if (ImGui::Selectable(ResolutionProfile::Label(v).data(), v == value))
                    value = v;
            }
            ImGui::EndCombo();
        }
    };
    ImGui::PushItemWidth(105);
    choice("World default", r.world, false);
    for (size_t i = 0; i < r.names.size(); ++i) {
        const auto channel = Surface(i);
        choice(r.names[i].data(), r.overrides[i], true);
        const bool nav = channel == Surface::Navigation;
        const bool height = channel == Surface::Height;
        const auto n = r.Cells(channel, nav ? 64 : height ? 1024 : Document::side);
        const auto size = nav ? 64.f : height ? doc->meta.hTileSize : doc->meta.gBlock;
        ImGui::TextDisabled("%u x %u cells, %.2f m pitch", n, n, size / float(n));
    }
    ImGui::PopItemWidth();
    ImGui::TextWrapped(
        "Cooked mask %.1f KiB per tile. The editor keeps the source at full resolution. "
        "Coarser navigation can miss narrow obstacles.",
        r.MaskBytes() / 1024.);
    const auto textures = r.Textures();
    for (size_t i = 0; i < textures.count; ++i) {
        const auto& t = textures.planes[i];
        const char* type = t.format == TextureFormat::RGBA8_UNorm ? "RGBA8"
                           : t.format == TextureFormat::RG8_UNorm ? "RG8"
                                                                  : "R8";
        const char* lanes = textures.count == 1   ? "red / density / blue / coverage"
                            : i == 0              ? "red / blue"
                            : textures.count == 2 ? "density / coverage"
                            : i == 1              ? "density"
                                                  : "coverage";
        ImGui::TextWrapped("%s UNORM  %u x %u  %s", type, t.side, t.side, lanes);
    }
    ImGui::TextDisabled("Height R16 UNORM  %.1f KiB per tile", r.HeightTexture().Bytes() / 1024.);
    ImGui::TreePop();
    ImGui::TreePop();
    return;
}

void Panel::sourceControls() {
    if (!doc)
        return;
    auto& d = *doc;
    ImGui::BeginDisabled(!dirty() || d.drawing());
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
    wm::next("History");
    ImGui::TextDisabled("History");
    if (ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort)) {
        const auto h = d.history();
        constexpr double kib = 1024;
        ImGui::SetTooltip("World Channels\nUndo %zu  |  Redo %zu  |  Limit %zu strokes\n"
                          "History %.1f KiB of %zu MiB\nRestore source %.1f KiB",
                          h.undo,
                          h.redo,
                          h.maxGestures,
                          (h.undoBytes + h.redoBytes) / kib,
                          h.budget >> 20,
                          h.restoreBytes / kib);
    }

    ImGui::PushItemWidth(-ImGui::CalcTextSize("Terrain overlay   ").x);
    tour::ui::DrawWorldPalette(d.palette, d.ecotopes, false);
    if (d.palette != d.meta.palette && ImGui::Button("Reset to saved palette"))
        d.palette = d.meta.palette;
    ImGui::PopItemWidth();
}

namespace {
using namespace tour::worldchannels;
constexpr int layerCount = int(std::size(mapLayers));
constexpr int rowStart = layerCount;
constexpr int registryStart = rowStart + int(EcotopeTable::Capacity);

// A short-lived view of the current world. Provider addresses never escape a draw.
struct MapInputs {
    const WorldChannels* registry;
    const tour::WorldEffects* effects;
    const CloudCoverChannel* cloud;
    const WindChannel* wind;
    const WeatherChannel* weather;
    WorldPalette palette;
    std::vector<const IWorldChannel*> extra;

    MapInputs(const tour::World* world, const Document* doc)
        : registry(world ? world->channels.get() : nullptr),
          effects(world ? world->terrainSource.effects.get() : nullptr),
          cloud(registry ? registry->Get<CloudCoverChannel>(CloudCoverChannel::Id) : nullptr),
          wind(registry ? registry->Get<WindChannel>(WindChannel::Id) : nullptr),
          weather(registry ? registry->Get<WeatherChannel>(WeatherChannel::Id) : nullptr),
          palette(doc ? doc->palette : WorldPalette{}) {
        if (effects)
            effects->ecotopes.ApplyMaterials(palette);
        if (registry)
            registry->ForEachDescriptor([&](const ChannelDesc& d) {
                if (d.id != CloudCoverChannel::Id && d.id != WeatherChannel::Id &&
                    d.id != WindChannel::Id)
                    extra.push_back(registry->Find(d.id));
            });
    }
    const IWorldChannel* provider(int i) const {
        return i >= registryStart && size_t(i - registryStart) < extra.size()
                   ? extra[i - registryStart]
                   : nullptr;
    }
    static int bank(int i) {
        if (i >= 3 && i <= 10)
            return std::min(4, i - 3);
        if (i >= LayerIndex("extinction") && i <= LayerIndex("blade_height"))
            return i - LayerIndex("extinction");
        return -1;
    }
    const char* unavailable(int i) const {
        if (i >= registryStart) {
            const auto* p = provider(i);
            return dynamic_cast<const SurfaceChannel<float>*>(p) ||
                           dynamic_cast<const SurfaceChannel<uint8_t>*>(p)
                       ? nullptr
                       : "No scalar surface on this provider";
        }
        if (i >= rowStart)
            return nullptr;
        const std::string_view group = mapLayers[i].group;
        if (group == "Clouds" && !cloud)
            return "No cloud field in this world";
        if (group == "Wind" && !wind)
            return "No wind field in this world";
        if (group == "Weather" && (!weather || !effects))
            return "No weather profile in this world";
        if (i == LayerIndex("alpine") && !effects)
            return "No altitude overlay in this world";
        if (bank(i) >= 0 && !palette.Enabled(PaletteBank(bank(i))))
            return "Disabled in the world palette";
        return nullptr;
    }
};

glm::vec3 ramp(float t) {
    return glm::mix(glm::vec3(19, 23, 36), glm::vec3(255, 205, 80), std::clamp(t, 0.f, 1.f));
}
} // namespace

const char* Panel::layerName() const {
    if (overlayChannel >= registryStart)
        return "provider";
    return overlayChannel >= rowStart ? "painted_row" : mapLayers[overlayChannel].key;
}

void Panel::selectLayer(int index) {
    if (index < 0)
        return;
    if (!doc || loading.valid())
        requestedLayer = index;
    overlayChannel = index;
    map.ecotopes = map.terrain = true;
    map.water = false;
    map.reliefKey.reset();
}

bool Panel::layerPicker(const tour::World* world, const std::filesystem::path& scene) {
    if (scene.empty() && !doc)
        return false;
    const bool own = doc && !bound(scene);
    const MapInputs data(own ? nullptr : world, doc.get());
    const int row = overlayChannel - rowStart;
    const auto* provider = data.provider(overlayChannel);
    const char* name = !active    ? "Select channel"
                       : provider ? provider->Descriptor().name.c_str()
                       : row < 0  ? mapLayers[overlayChannel].name
                       : doc && size_t(row) < doc->ecotopes.rows.size()
                           ? doc->ecotopes.rows[row].Name()
                           : "Unavailable";
    ImGui::AlignTextToFramePadding();
    ImGui::TextUnformatted("Channel");
    ImGui::SameLine();
    ImGui::SetNextItemWidth(std::min(255.f, std::max(95.f, ImGui::GetContentRegionAvail().x)));
    bool changed = false;
    ImGui::BeginDisabled(viewportStroke || (doc && doc->drawing()));
    if (ImGui::BeginCombo("##displayLayer", name, ImGuiComboFlags_HeightLargest)) {
        auto item = [&](int i, const char* title) {
            const auto* reason = data.unavailable(i);
            ImGui::PushID(i);
            ImGui::BeginDisabled(reason != nullptr);
            if (ImGui::Selectable(title, active && i == overlayChannel)) {
                selectLayer(i);
                changed = true;
            }
            ImGui::EndDisabled();
            if (reason && ImGui::IsItemHovered(ImGuiHoveredFlags_AllowWhenDisabled))
                ImGui::SetTooltip("%s", reason);
            ImGui::PopID();
        };
        for (std::string_view group :
             {"Terrain", "Clouds", "Wind", "Weather", "Palette", "Simulation"}) {
            ImGui::SeparatorText(group.data());
            for (int i = 0; i < layerCount; ++i)
                if (mapLayers[i].group == group)
                    item(i, mapLayers[i].name);
        }
        if (doc && !doc->ecotopes.rows.empty()) {
            ImGui::SeparatorText("Painted row weights");
            for (size_t i = 0; i < doc->ecotopes.rows.size(); ++i)
                item(rowStart + int(i), doc->ecotopes.rows[i].Name());
        }
        if (!data.extra.empty()) {
            ImGui::SeparatorText("Registered channels");
            for (size_t i = 0; i < data.extra.size(); ++i)
                item(registryStart + int(i), data.extra[i]->Descriptor().name.c_str());
        }
        ImGui::EndCombo();
    }
    ImGui::EndDisabled();
    if (active && ImGui::GetContentRegionAvail().x > 430) {
        ImGui::SameLine();
        ImGui::SetNextItemWidth(105.f);
        ImGui::SliderFloat("Opacity", &overlay, 0.f, 1.f, "%.2f");
        if (const auto* reason = data.unavailable(overlayChannel)) {
            ImGui::SameLine();
            ImGui::TextDisabled("%s", reason);
        } else if (data.cloud && overlayChannel >= LayerIndex("clouds") &&
                   overlayChannel <= LayerIndex("cloud_convection")) {
            const auto& c = data.cloud->Map();
            ImGui::SameLine();
            ImGui::TextDisabled("%u x %u   %.0f to %.0f m   Wind %.1f, %.1f m/s",
                                c.side,
                                c.side,
                                c.lowerY,
                                c.upperY,
                                c.windX,
                                c.windZ);
        } else if (overlayChannel < layerCount &&
                   std::string_view(mapLayers[overlayChannel].group) == "Weather") {
            ImGui::SameLine();
            ImGui::TextDisabled("Daylight at ground level");
        }
    }
    return changed;
}

void Panel::selectMap(bool enabled) {
    if (enabled == active)
        return;
    deactivate();
    active = enabled;
    if (enabled)
        overlay = 1.f;
    picking = false;
}

bool Panel::draw(glm::vec3& target,
                 wm::Command command,
                 std::string& readout,
                 tour::ui::PenSample pen,
                 bool pressureRadius,
                 bool pressureFlow,
                 const std::filesystem::path& scene,
                 const smvk::terrain::TerrainHField* surface,
                 uint64_t heightRevision,
                 const tour::World* world,
                 const tour::AtmosphereSettings* air) {
    if (!active) {
        deactivate();
        return false;
    }
    focus = ImGui::IsWindowFocused(ImGuiFocusedFlags_RootAndChildWindows);
    ImGui::PushID("ecotopeSource");
    poll();
    // Opening the map first must find the same source as painting in 3D.
    // Keep an explicitly opened standalone source until the user switches it.
    if (!scene.empty() && !bound(scene) && !loading.valid() && !dirty()) {
        if (!doc && requested != scene) {
            bindScene(scene);
        } else {
            if (ImGui::Button("Use scene terrain")) {
                requested.clear();
                bindScene(scene);
            }
        }
    }
    const bool sceneBound = !scene.empty() && bound(scene);
    if (!sceneBound)
        surface = nullptr;
    if (!doc || showSource) {
        ImGui::BeginDisabled(dirty() || loading.valid());
        ImGui::SetNextItemWidth(-135.f);
        if (ImGui::InputTextWithHint("##directory",
                                     "Terrain source folder",
                                     folder,
                                     sizeof(folder),
                                     ImGuiInputTextFlags_EnterReturnsTrue) &&
            folder[0])
            open();
        ImGui::SameLine();
        if (ImGui::Button("Browse")) {
            std::string picked;
            if (NativePickFolder(picked) && !picked.empty()) {
                std::snprintf(folder, sizeof(folder), "%s", picked.c_str());
                open();
            }
        }
        ImGui::SameLine();
        if (ImGui::Button("Open") && folder[0])
            open();
        ImGui::EndDisabled();
    }
    if (!doc && !message.empty())
        ImGui::TextWrapped("%s", message.c_str());
    if (!doc || loading.valid()) {
        if (!loading.valid())
            ImGui::TextWrapped("Choose the folder containing terrain.meta, height PNGs and mask "
                               "PNGs. Presets can mix surface ecotopes, density and coverage. "
                               "A zero weight protects a channel.");
        ImGui::PopID();
        return true;
    }
    auto& d = *doc;
    const auto elevation = [&](glm::vec2 at) {
        return surface ? smvk::terrain::SampleHeight(*surface, at.x, at.y) : d.elevation(at);
    };
    const wm::Bounds bounds{d.origin(), d.origin() + d.meta.worldSize};
    const auto eye = wm::xz(target);
    wm::toolbar(
        map,
        bounds,
        eye,
        true,
        true,
        [&] {
            ImGui::Checkbox("Ecotope colors", &map.ecotopes);
            ImGui::Checkbox("Mask tiles", &map.tiles);
            ImGui::Checkbox("Water preview", &map.water);
            if (map.water)
                ImGui::DragFloat("Sea level", &water, .25f);
        },
        [] {},
        "Paint",
        command);
    wm::Canvas canvas{map};
    if (!canvas.begin(bounds, eye)) {
        if (!viewportStroke)
            d.finish();
        ImGui::PopID();
        return true;
    }
    if (!radiusDrag.active)
        radiusDrag.anchor(canvas.cursor.x, canvas.cursor.y);
    const auto p = glm::vec2(radiusDrag.worldX, radiusDrag.worldZ);
    const auto& io = ImGui::GetIO();
    const bool inside = canvas.hovered && bounds.contains(p);
    if (inside)
        mapSample = p;
    if (!viewportStroke && canvas.click && inside)
        target = {p.x, elevation(p), p.y};
    // Undo/redo may arrive between a release and the next press.
    // Suppress only the remainder of the old gesture.
    if (!ImGui::IsMouseDown(0) || ImGui::IsMouseClicked(0))
        suppress = false;
    auto tip = [&](MapSample sample) {
        const auto scales = BrushPressure::scales(
            sample.pressure, pressureFlow && pressureStrength, pressureRadius && pressureSize);
        return brush.applied(
            d.pitch(), scales.radius, scales.strength, sample.shift, sample.eraser || sample.ctrl);
    };
    // ImGui no longer reports IsMouseDown on the release frame. Include
    // the endpoint of a fast drag and finish one transaction on release.
    const bool released = d.drawing() && ImGui::IsMouseReleased(0) && ImGui::IsItemDeactivated() &&
                          map.tool == wm::Tool::Sculpt;
    const bool resizing =
        radiusDrag.update(!viewportStroke && !d.drawing() && inside && canvas.painting &&
                              ImGui::IsMouseClicked(0) && ImGui::IsKeyDown(ImGuiKey_B),
                          ImGui::IsMouseDown(0),
                          canvas.mouse.x,
                          brush.radius,
                          d.pitch(),
                          d.maxBrushRadius());
    if (resizing) {
        if (ImGui::IsMouseClicked(0))
            radiusStartY = canvas.mouse.y;
        if (ImGui::IsMouseReleased(0))
            RestoreMapBrushCursor(radiusDrag.startX, radiusStartY);
        suppress = true;
        ImGui::SetTooltip("Radius %.2f m", brush.radius);
    }
    const bool sampling = picking || (io.KeyAlt && !d.drawing() && !resizing);
    if (sampling && inside && map.tool == wm::Tool::Sculpt)
        ImGui::SetTooltip("Sample channels   Alt + click");
    const bool captured = d.drawing() && !sampling && MapDragCaptured(canvas, released);
    if (!viewportStroke && ((inside && (canvas.painting || released)) || captured) && !suppress) {
        if (sampling) {
            d.finish();
            pick(p, io.KeyAlt && !picking);
            suppress = true;
        } else {
            if (!d.drawing())
                message.clear();
            if (auto* sample = brush_trace::current) {
                sample->tool = "map-channels";
                sample->action = released ? "release" : d.drawing() ? "drag" : "press";
            }
            brush_trace::Span dab(&brush_trace::Sample::dab);
            // A busy frame can carry a whole drag. Group adjacent contacts
            // with identical pressure, but never span an exit or eraser flip.
            std::array<glm::vec2, 64> trail;
            size_t count = 0;
            MapSample previous{};
            auto flush = [&] {
                if (!count)
                    return;
                const auto applied = tip(previous);
                const auto points = std::span(trail).first(count);
                strokePath(points, applied, surface);
                count = 0;
            };
            MapStroke(
                canvas,
                bounds,
                d.drawing(),
                pen,
                [&](glm::vec2 at, MapSample sample) {
                    if (count == trail.size() || previous.pressure != sample.pressure ||
                        previous.eraser != sample.eraser || previous.shift != sample.shift ||
                        previous.ctrl != sample.ctrl)
                        flush();
                    previous = sample;
                    trail[count++] = at;
                },
                [&] {
                    flush();
                    d.breakSegment();
                });
            flush();
        }
    } else if (!viewportStroke && d.drawing() && !inside && ImGui::IsMouseDown(0)) {
        d.breakSegment();
    }
    if (!viewportStroke && (!ImGui::IsMouseDown(0) || suppress))
        d.finish();
    const MapInputs inputs(sceneBound ? world : nullptr, &d);
    const auto& palette = inputs.palette;
    const auto* missing = inputs.unavailable(overlayChannel);
    const auto atmosphere = air ? *air : tour::AtmosphereSettings{};
    if (displayedChannels != inputs.registry || displayedDatum != atmosphere.referenceY ||
        displayedHeightScale != atmosphere.heightScale) {
        displayedChannels = inputs.registry;
        displayedDatum = atmosphere.referenceY;
        displayedHeightScale = atmosphere.heightScale;
        map.reliefKey.reset();
    }
    const auto layer = overlayChannel;
    // Use the same sampler for the legend, the cursor and the relief cache.
    const auto sample = [&](glm::vec2 at, glm::vec3 base, char* label) {
        const auto text = [label](const char* format, auto... args) {
            if (label)
                std::snprintf(label, 112, format, args...);
        };
        if (missing) {
            text("%s", missing);
            return base;
        }
        const auto blend = [&](glm::vec3 color) { return glm::mix(base, color, overlay); };
        const auto scalar = [&](float value, float lo = 0.f, float hi = 1.f) {
            if (layer < layerCount)
                text("%s   %.3f", mapLayers[layer].name, value);
            return blend(ramp((value - lo) / (hi - lo)));
        };
        if (layer >= registryStart) {
            auto* channel = inputs.provider(layer);
            const auto plot = [&](auto* field, float scale) {
                const auto s = field->At(at.x, at.y);
                if (s.status != SampleStatus::Ready) {
                    text("No resident sample");
                    return base;
                }
                text("%s   %.3f", channel->Descriptor().name.c_str(), double(s.value));
                return scalar(float(s.value), 0.f, scale);
            };
            if (auto* values = dynamic_cast<const SurfaceChannel<float>*>(channel))
                return plot(values, 1.f);
            if (auto* bytes = dynamic_cast<const SurfaceChannel<uint8_t>*>(channel))
                return plot(bytes, 255.f);
            return base;
        }
        if (layer >= rowStart) {
            const auto row = layer - rowStart;
            if (size_t(row) >= d.ecotopes.rows.size())
                return base;
            const auto mix = d.painted(at);
            float amount = 0;
            for (size_t i = 0; i < mix.weight.size(); ++i)
                if (mix.index[i] == row)
                    amount += mix.weight[i] / 255.f;
            text("%.1f%%   %s", amount * 100.f, d.ecotopes.rows[row].Name());
            return scalar(amount);
        }
        const auto key = std::string_view(mapLayers[layer].key);
        const auto group = std::string_view(mapLayers[layer].group);
        if (group == "Clouds") {
            const float cover = inputs.cloud->Coverage(at.x, at.y);
            const float towers = inputs.cloud->Convection(at.x, at.y);
            text("Cover %.1f%%   Convection %.1f%%%s",
                 100.f * cover,
                 100.f * towers,
                 inputs.cloud->Map().convection.empty() ? " (default)" : "");
            if (key == "clouds")
                return blend(glm::mix(glm::vec3(19, 40, 67),
                                      glm::mix(glm::vec3(114, 173, 195), glm::vec3(255), towers),
                                      cover));
            return blend(glm::mix(glm::vec3(12, 27, 49),
                                  glm::vec3(236, 250, 255),
                                  key == "cloud_cover" ? cover : towers));
        }
        if (group == "Wind") {
            const auto v = inputs.wind->Velocity(at.x, at.y);
            const float speed = glm::length(v);
            text("Wind   X %+.2f   Z %+.2f   %.2f m/s", v.x, v.y, speed);
            if (key == "wind_direction") {
                if (speed < 1.e-5f)
                    return blend(glm::vec3(50));
                const auto c = ImColor::HSV(.5f + std::atan2(v.y, v.x) / 6.2831853f, .8f, .95f);
                return blend(255.f * glm::vec3(c.Value.x, c.Value.y, c.Value.z));
            }
            const float m = WindMap::MaxSpeed;
            return blend(ramp(key == "wind_speed" ? speed / m
                                                  : .5f + .5f * (key == "wind_x" ? v.x : v.y) / m));
        }
        if (key == "height")
            return scalar(elevation(at), d.meta.baseY, d.meta.baseY + d.meta.range);
        const auto px = d.sample(at);
        const glm::vec4 paint = glm::vec4(px) / 255.f;
        if (group == "Weather" || key == "alpine") {
            const float y = elevation(at);
            const auto weights = inputs.effects->ecotopes.Weights(paint, y);
            if (key == "alpine")
                return scalar(weights[tour::MapEcotopes::Altitude]);
            const auto s = inputs.weather->Sample(
                weights, 1.f, y, atmosphere, -1.f, 0.f, {}, paint.g, glm::vec3(at.x, y, at.y));
            if (key == "temperature")
                return scalar(s.temperatureC, -20.f, 45.f);
            if (key == "rain")
                return scalar(s.Rain());
            if (key == "storm")
                return scalar(s.storm);
            if (key == "heat")
                return scalar(s.heat);
            return scalar(key == "fog"           ? s.fogDensityScale
                          : key == "sun_scatter" ? s.sunScatterScale
                          : key == "ibl"         ? s.iblScale
                          : key == "aerial"      ? s.aerialScale
                                                 : s.windScale,
                          0.f,
                          3.f);
        }
        const auto weights = WorldPalette::Weights(paint.r, paint.b);
        const int bank = MapInputs::bank(layer);
        if (bank >= 0) {
            const auto value = palette.Blend(PaletteBank(bank), weights);
            if (bank == int(PaletteBank::Simulation))
                return scalar(value[layer - LayerIndex("moisture")]);
            if (layer >= LayerIndex("extinction"))
                return scalar(value.w, 0, WorldPalette::range[bank]);
            const auto rgb = 255.f * glm::convertLinearToSRGB(glm::vec3(value));
            text("%s   RGB %.0f %.0f %.0f", mapLayers[layer].name, rgb.r, rgb.g, rgb.b);
            return blend(rgb);
        }
        if (key == "density")
            return scalar(paint.g);
        if (key == "coverage")
            return scalar(paint.a);
        if (key == "base")
            return scalar(weights.x);
        if (key == "red")
            return scalar(weights.y);
        if (key == "blue")
            return scalar(weights.z);
        return px.a < 128 ? glm::vec3(23, 24, 28) : blend(wm::ecotopeColor(paint.r, paint.b));
    };
    if (displayedTable != d.ecotopes || displayedChannel != overlayChannel ||
        displayedOpacity != overlay || displayedScene != (surface != nullptr)) {
        displayedTable = d.ecotopes;
        displayedChannel = overlayChannel;
        displayedOpacity = overlay;
        displayedScene = surface != nullptr;
        map.reliefKey.reset();
    }
    wm::ReliefSource relief{};
    relief.heightPages = surface ? heightRevision : 0;
    relief.revision = d.previewRevision();
    relief.palette = palette;
    relief.channels = d.resolution;
    wm::relief(
        canvas,
        bounds,
        d.meta.baseY,
        d.meta.baseY + d.meta.range,
        water,
        elevation,
        [&](glm::vec2 point, glm::vec3 base) { return sample(point, base, nullptr); },
        [&](glm::vec2 point, glm::vec3 base, float depth) {
            const auto t = d.sample(point);
            return tour::ui::MapWaterColor(d.palette, glm::vec2(t.r, t.b) / 255.f, depth, base);
        },
        &relief,
        paintChange && paintRevision == relief.revision ? &*paintChange : nullptr);
    paintChange.reset();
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
                      "Base %.0f%%  Red %.0f%%  Blue %.0f%%  Density %.0f%%  Solid %.0f%%%s",
                      std::max(0, 255 - px.r - px.b) / 2.55,
                      px.r / 2.55,
                      px.b / 2.55,
                      px.g / 2.55,
                      px.a / 2.55,
                      px.a < 128 ? "   Hole" : "");
        if (layer != 0)
            sample(p, glm::vec3(0), info);
        if (map.tool == wm::Tool::Sculpt) {
            const auto applied = tip({pen, io.KeyShift, io.KeyCtrl});
            const float radius = applied.radius * map.view.scale;
            const bool limits = applied.filterHeight || applied.filterSlope;
            if (showDab && !sampling && !d.drawing() && !released && canvas.size.y > 175) {
                const auto preview = d.footprint(p, applied, surface);
                char label[96];
                preview.label(label, sizeof(label));
                const auto y =
                    23 + 2 * ImGui::GetFontSize() + (limits ? 8 + ImGui::GetFontSize() : 0);
                canvas.tag(
                    canvas.pos + glm::vec2(7, y), label, preview.holes ? wm::gold : wm::mint);
            }
            if (!sampling && limits && canvas.size.y > 150) {
                if (const auto cell = d.filterAt(p, applied, surface)) {
                    char label[96];
                    cell->label(label, sizeof(label));
                    canvas.tag(canvas.pos + glm::vec2(7, 23 + 2 * ImGui::GetFontSize()),
                               label,
                               cell->blocked() ? wm::gold : wm::mint);
                }
            }
            if (!sampling)
                MapTipOutline(canvas,
                              p,
                              applied.tip.oriented(d.strokeDirection().x, d.strokeDirection().y),
                              applied.radius,
                              false,
                              wm::mint);
            const ImVec2 cursor = canvas.project(p);
            if (sampling) {
                canvas.dl->AddCircle(cursor, 6.f, wm::paper, 16, 2);
                canvas.dl->AddLine(cursor, {cursor.x + 14, cursor.y - 14}, wm::gold, 3);
            } else {
                canvas.dl->AddCircle(cursor, radius, wm::ink, 64, 3);
                canvas.dl->AddCircle(cursor, radius, wm::paper, 64, 1.5f);
                canvas.dl->AddCircle(cursor, radius * applied.hardness, wm::gold, 48);
            }
        }
    }
    canvas.finish(
        eye,
        [&](glm::vec2 point) -> std::optional<float> {
            if (!bounds.contains(point))
                return {};
            return elevation(point);
        },
        info,
        &readout);
    ImGui::PopID();
    return true;
}
} // namespace editor::ecotope
