// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_ecotope_panel.h"
#include "editor_brush_path.h"
#include "editor_brush_presets.h"
#include "editor_brush_tip_ui.h"
#include "editor_brush_trace.h"
#include "editor_map_path.h"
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
    if (!focused())
        return false;
    // Only the remainder of a live gesture needs suppressing. With
    // the map closed, the next contact may come from a different view.
    suppress = suppress || doc->drawing();
    doc->undo();
    return true;
}
bool Panel::redo() {
    if (!focused())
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
    active = true;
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

bool Panel::pick(glm::vec2 p) {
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
    brush.mode = Mode::Paint;
    map.tool = wm::Tool::Sculpt;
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
    if (ImGui::BeginCombo(viewport ? "##channel" : "Paint",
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

void Panel::channelControls(glm::vec2 p) {
    if (!doc)
        return;
    if (!ImGui::IsMouseDown(0) && !doc->drawing())
        suppress = false;
    const auto sample = doc->sample(p);
    const int meadow = std::max(0, 255 - int(sample.r) - int(sample.b));
    channelSelector(true);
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
                p + glm::vec2((x + .5f) * u - width * .5f, (z + .5f) * v - height * .5f) * scale);
            glm::vec3 color;
            if (!previewMode) {
                const float heath = texel.r / 255.f, wet = texel.b / 255.f;
                color = glm::vec3(103, 173, 91) * std::max(0.f, 1.f - heath - wet) +
                        glm::vec3(227, 166, 76) * heath + glm::vec3(87, 175, 227) * wet;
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
    dl->AddCircle(loc(width * .5f, height * .5f), brush.radius / scale, IM_COL32_WHITE, 40, 1.5f);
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
        const ImVec4 colors[] = {{.50f, .85f, .48f, 1}, {1, .74f, .38f, 1}, {.45f, .79f, 1, 1}};
        for (int i = 0; i < 3; i++) {
            if (i)
                ImGui::SameLine();
            ImGui::TextColored(colors[i], "%s %.0f%%", legend[i], values[i] * (100.f / 255.f));
        }
    } else
        ImGui::Text("Sample %.3f", (previewMode == 1 ? sample.g : sample.a) / 255.f);
    int op = int(brush.mode);
    ImGui::SetNextItemWidth(-85);
    if (ImGui::Combo("##mode", &op, "Paint\0Smooth\0Restore\0")) {
        brush.mode = Mode(op);
        picking = false;
    }
    ImGui::SameLine();
    if (ImGui::Button(picking ? "Picking" : "Pick"))
        togglePick();
    ImGui::SetItemTooltip(
        "Sample palette and scalar targets at the next map or viewport click. Esc cancels.");
    ImGui::PushItemWidth(-90.f);
    ImGui::SliderFloat("Radius",
                       &brush.radius,
                       doc->pitch(),
                       doc->maxBrushRadius(),
                       "%.1f m",
                       ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
    ImGui::SliderFloat("Flow", &brush.flow, .01f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    ImGui::SliderFloat("Hardness", &brush.hardness, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    ImGui::SliderFloat(
        "Spacing", &brush.spacing, .05f, .9f, "%.2f radii", ImGuiSliderFlags_AlwaysClamp);
    editor::brush::DrawTipControls(brush.tip, false, brush.radius, true, false, brush.hardness);
    channelTargets();
    if (ImGui::TreeNode("Elevation and slope")) {
        terrainFilters();
        ImGui::TreePop();
    }
    ImGui::PushItemWidth(-145.f);
    presets();
    ImGui::PopItemWidth();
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
    if (ImGui::BeginCombo("Brush preset", presetMenu.name)) {
        if (ImGui::IsWindowAppearing())
            presetMenu.entries = assets::Choices(assets::Kind::WorldChannels, SDL_GetBasePath());
        for (const auto& [name, p] : presetMenu.entries) {
            if (ImGui::Selectable(name.c_str(), name == presetMenu.name) && !applyPreset(p))
                message = "This preset needs a palette row missing from the current terrain.";
        }
        ImGui::EndCombo();
    }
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
        ImGui::Separator();
        ImGui::InputText("Asset name", presetMenu.name, sizeof(presetMenu.name));
        if (ImGui::Button("Save preset")) {
            assets::Preset p;
            p.kind = assets::Kind::WorldChannels;
            p.name = presetMenu.name;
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
            message = assets::Save(p) ? "Saved preset " + p.name
                                      : "Check the preset name, filters and write permissions.";
        }
        wm::hint("Change the name to save a copy. Existing presets of the same kind and name are "
                 "updated.");
        ImGui::TreePop();
    }
}

bool Panel::resolutions(bool scene, bool busy) {
    using namespace tour::worldchannels;
    if (!doc || !ImGui::TreeNode("World resolution"))
        return false;
    bool copy = false;
    const auto world = doc->meta.worldSize;
    const auto width = doc->sourceWidth();
    ImGui::PushTextWrapPos(0.f);
    ImGui::TextDisabled(
        "%.0f m square   %u x %u   %.3f m/sample", world, width, width, world / width);
    ImGui::PopTextWrapPos();
    auto& grid = doc->grid;
    const auto label = [](unsigned w) { return std::to_string(w) + " x " + std::to_string(w); };
    // Size the value separately from the dropdown arrow at desktop font sizes.
    const auto widest = label(SourceGrid::maxTiles * SourceGrid::tile);
    ImGui::PushItemWidth(ImGui::CalcTextSize(widest.c_str()).x + ImGui::GetFrameHeight() +
                         2 * ImGui::GetStyle().FramePadding.x);
    if (ImGui::BeginCombo("Source grid", label(grid.width()).c_str())) {
        for (unsigned n = 1; n <= SourceGrid::maxTiles; ++n) {
            unsigned w = n * SourceGrid::tile;
            if (ImGui::Selectable(label(w).c_str(), w == grid.width()))
                grid.setWidth(w);
        }
        ImGui::EndCombo();
    }
    float pitch = grid.pitch(world);
    if (ImGui::InputFloat("Metres / sample", &pitch, 0, 0, "%.4f"))
        grid.setPitch(world, pitch);
    ImGui::SetItemTooltip("Snaps to whole 1024-sample tiles. World size stays fixed.");
    ImGui::PopItemWidth();
    if (grid.width() != width) {
        ImGui::TextWrapped(
            "New grid  %u x %u   %.4f m/sample", grid.width(), grid.width(), grid.pitch(world));
        ImGui::TextWrapped(grid.width() < width ? "Reduces fine relief in the new terrain."
                                                : "Interpolates heights for finer sculpting.");
        if (scene) {
            ImGui::BeginDisabled(dirty() || doc->drawing() || busy);
            copy = ImGui::Button("Create resized copy");
            ImGui::EndDisabled();
            ImGui::SetItemTooltip("Creates a new terrain and scene with current sculpt edits baked "
                                  "into the heights.");
            if (dirty())
                ImGui::TextWrapped("Save or revert the shared source first.");
        } else
            ImGui::TextWrapped("Use World Channels in the open terrain scene to create the copy.");
    }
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
        grid.setWidth(width);
    }
    if (!ImGui::TreeNode("Channel overrides")) {
        ImGui::TreePop();
        return copy;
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
    return copy;
}

void Panel::controls() {
    auto& d = *doc;
    ImGui::BeginDisabled(!d.canUndo());
    if (ImGui::Button("Undo"))
        d.undo();
    ImGui::EndDisabled();
    wm::next("Redo");
    ImGui::BeginDisabled(!d.canRedo());
    if (ImGui::Button("Redo"))
        d.redo();
    ImGui::EndDisabled();
    wm::next("Save source");
    ImGui::BeginDisabled(!dirty());
    if (ImGui::Button("Save source"))
        save();
    wm::next("Revert");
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
    wm::next("Status");
    ImGui::TextDisabled("%zu dirty  |  %.2f m/px", d.dirtyCount(), d.pitch());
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

    channelSelector(false);
    channelTargets();
    resolutions();
    tour::ui::DrawWorldPalette(d.palette, d.ecotopes, false);
    if (d.palette != d.meta.palette && ImGui::Button("Reset to saved palette"))
        d.palette = d.meta.palette;
    presets();
    ImGui::Combo("Overlay",
                 &overlayChannel,
                 "Ecotope\0Placement density\0Coverage\0Deep "
                 "water\0Shallows\0Soil\0Grass\0Moisture\0Fertility\0Traction\0Warmth\0");
    if (overlayChannel >= 3 &&
        !d.palette.Enabled(tour::worldchannels::PaletteBank(std::min(4, overlayChannel - 3))))
        ImGui::TextDisabled("Enable this group under World palette to preview it.");
    if (wm::toggle("Apply", brush.mode == Mode::Paint && !picking)) {
        brush.mode = Mode::Paint;
        map.tool = wm::Tool::Sculpt;
        picking = false;
    }
    wm::next("Pick");
    if (wm::toggle("Pick", picking))
        togglePick();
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
    ImGui::PushItemWidth(-95);
    ImGui::SliderFloat("Radius (m)",
                       &brush.radius,
                       pitch,
                       d.maxBrushRadius(),
                       "%.2f",
                       ImGuiSliderFlags_Logarithmic | ImGuiSliderFlags_AlwaysClamp);
    ImGui::SliderFloat("Flow", &brush.flow, 0.01f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    editor::brush::DrawTipControls(brush.tip, false, brush.radius, true, false, brush.hardness);
    ImGui::SliderFloat("Hardness", &brush.hardness, 0.f, 1.f, "%.2f", ImGuiSliderFlags_AlwaysClamp);
    if (ImGui::TreeNode("Spacing, terrain filters and overlay")) {
        ImGui::SliderFloat(
            "Spacing", &brush.spacing, 0.05f, .9f, "%.2f radii", ImGuiSliderFlags_AlwaysClamp);
        terrainFilters();
        ImGui::SliderFloat("Overlay", &overlay, 0, 1, "%.2f", ImGuiSliderFlags_AlwaysClamp);
        ImGui::TextWrapped("Alt picks. Shift smooths. Ctrl restores. Esc cancels the stroke. "
                           "Middle or right drag pans.");
        ImGui::TreePop();
    }
    ImGui::PopItemWidth();
}

bool Panel::draw(glm::vec3& target,
                 tour::ui::PenSample pen,
                 bool pressureRadius,
                 bool pressureFlow,
                 const std::filesystem::path& scene,
                 const smvk::terrain::TerrainHField* surface,
                 uint64_t heightRevision) {
    if (wm::toggle("Scene", !active))
        active = false;
    wm::next("Ecotopes *");
    if (wm::toggle(dirty() ? "Ecotopes *" : "Ecotopes", active))
        active = true;
    wm::hint("Paint channel weights on the scene terrain or open a separate terrain source.");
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
            wm::next("Use scene terrain");
            if (ImGui::Button("Use scene terrain")) {
                requested.clear();
                bindScene(scene);
            }
        }
    }
    const bool sceneBound = !scene.empty() && bound(scene);
    if (!sceneBound)
        surface = nullptr;
    if (doc) {
        wm::next("Source");
        if (wm::toggle("Source", showSource))
            showSource = !showSource;
        const auto label = doc->root.filename().u8string();
        wm::next("Terrain");
        ImGui::TextDisabled(
            "%s%s", reinterpret_cast<const char*>(label.c_str()), sceneBound ? "  (scene)" : "");
        const auto path = doc->root.u8string();
        ImGui::SetItemTooltip("%s", reinterpret_cast<const char*>(path.c_str()));
    }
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
    if (!message.empty())
        ImGui::TextWrapped("%s", message.c_str());
    if (!doc || loading.valid()) {
        if (!loading.valid())
            ImGui::TextWrapped("Choose the folder containing terrain.meta, height PNGs and mask "
                               "PNGs. Presets can mix surface ecotopes, density and coverage. "
                               "A zero weight protects a channel.");
        ImGui::PopID();
        return true;
    }
    // Give the full island the panel height on a wide dock. Stack only
    // when the controls would crowd the canvas out of a narrow panel.
    const auto avail = ImGui::GetContentRegionAvail();
    const float sidebar = 21.f * ImGui::GetFontSize();
    const bool wide = avail.x >= sidebar * 2.1f;
    const auto start = ImGui::GetCursorPos();
    if (ImGui::BeginChild("Brush settings",
                          wide ? ImVec2(sidebar, 0) : ImVec2(0, std::max(90.f, avail.y * .38f)))) {
        ImGui::PushItemWidth(-114.f);
        controls();
        ImGui::PopItemWidth();
    }
    ImGui::EndChild();
    if (!doc) {
        ImGui::PopID();
        return true;
    }
    const float indent = sidebar + ImGui::GetStyle().ItemSpacing.x;
    if (wide) {
        ImGui::SetCursorPos(start);
        ImGui::Indent(indent);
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
        "Paint");
    wm::Canvas canvas{map};
    if (!canvas.begin(bounds, eye)) {
        if (wide)
            ImGui::Unindent(indent);
        if (!viewportStroke)
            d.finish();
        ImGui::PopID();
        return true;
    }
    const auto p = canvas.cursor;
    const auto& io = ImGui::GetIO();
    const bool inside = canvas.hovered && bounds.contains(p);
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
    const bool sampling = picking || io.KeyAlt;
    const bool captured = d.drawing() && !sampling && MapDragCaptured(canvas, released);
    if (!viewportStroke && ((inside && (canvas.painting || released)) || captured) && !suppress) {
        if (sampling) {
            d.finish();
            pick(p);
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
    relief.palette = d.palette;
    relief.channels = d.resolution;
    wm::relief(
        canvas,
        bounds,
        d.meta.baseY,
        d.meta.baseY + d.meta.range,
        water,
        elevation,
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
                              applied.tip.oriented(d.strokeDirection().x, d.strokeDirection().y),
                              applied.radius,
                              false,
                              wm::mint);
            const ImVec2 cursor = wm::pixel(canvas.mouse);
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
            return elevation(point);
        },
        info);
    if (wide)
        ImGui::Unindent(indent);
    ImGui::PopID();
    return true;
}
} // namespace editor::ecotope
