// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once
#include "editor_brush_path.h"
#include "editor_ecotope.h"
#include "editor_grid_channel.h"
#include <Engine/App/world_map_view.h>
#include <Engine/ImGui/canopy_inspector.h>
#include <Engine/ImGui/pen_sample.h>
#include <Engine/WorldPartition/ChannelResolution.h>
#include <future>
#include <memory>
#include <optional>
#include <span>
#include <string_view>

namespace tour {
struct World;
struct AtmosphereSettings;
} // namespace tour
namespace editor::ecotope {
class Panel {
  public:
    bool attach(std::unique_ptr<Document> source);
    uint64_t generation() const {
        return documentGeneration;
    }
    bool draw(glm::vec3& target,
              tour::worldmap::Command command,
              std::string& readout,
              tour::ui::PenSample pen,
              bool pressureRadius,
              bool pressureFlow,
              const std::filesystem::path& scene = {},
              const smvk::terrain::TerrainHField* surface = nullptr,
              uint64_t heightRevision = 0,
              const tour::World* world = nullptr,
              const tour::AtmosphereSettings* air = nullptr);
    bool loadingSource() const {
        return loading.valid();
    }
    bool dirty() const {
        return doc && (doc->dirtyCount() || doc->profileChanged());
    }
    bool focused() const {
        return focus && doc;
    }
    void deactivate();
    Document* bound(const std::filesystem::path& directory) const {
        return doc && doc->root == directory ? doc.get() : nullptr;
    }
    bool bindScene(const std::filesystem::path& directory);
    // An explicitly opened map can edit a different source from the 3D viewport.
    bool mapActive() const {
        return active;
    }
    void selectMap(bool enabled);
    float opacity() const {
        return overlay;
    }
    bool layerPicker(const tour::World* world, const std::filesystem::path& scene);
    const char* layerName() const;
    void selectLayer(int index);
    void toggleSource() {
        showSource = !showSource;
    }
    const tour::worldmap::State& mapState() const {
        return map;
    }
    Document* document() const {
        return doc.get();
    }
    void channelControls(glm::vec2 point, bool onMap);
    tour::ui::CanopyInspector canopy;
    glm::vec2 lastMapPoint() const {
        return mapSample;
    }
    void sourceControls();
    bool paletteOpen = false;
    void paletteControls(const tour::World* world);
    bool registerRow(std::string_view name, unsigned red, unsigned blue, int index = -1);
    void paintRow(int index);
    void cancelSize() {
        radiusDrag = {};
    }
    bool requestResize = false, resizeBound = false;
    SourceGrid beforeResize;
    bool resizeWorld(const std::filesystem::path& directory, bool busy, const tour::World* world);
    std::vector<GridChannel> gridChannels(const tour::World* world) const;
    void resolutions();
    bool applyPreset(const editor::brush::Preset& preset);
    void paintOnly(int layer);
    bool selectRows(int first, int second = -1, float blend = 0);
    Brush& liveBrush() {
        return brush;
    }
    float radius() const {
        return brush.radius;
    }
    void paint(glm::vec2 p,
               float radiusScale,
               float flowScale,
               bool restore,
               const smvk::terrain::TerrainHField* surface = nullptr,
               bool smooth = false);
    bool pressureSize = true, pressureStrength = true;
    // A one-shot picker shared by the World Map and the viewport.
    bool pickingSample() const {
        return picking;
    }
    void togglePick() {
        picking = !picking;
        map.tool = tour::worldmap::Tool::Sculpt;
    }
    bool pick(glm::vec2 p, bool temporary = false);
    void setWeights(float ecotope, float density, float coverage);
    void setTargets(float density, float coverage);
    using Surface = tour::worldchannels::Surface;
    struct Operation {
        std::string_view key, label;
        size_t count;
        bool active;
    };
    // Omit the cursor for the current entry. Keys and labels refer to the
    // immutable registered implementations, never to preset text.
    std::optional<Operation> operation(Surface channel, std::optional<size_t> cursor = {}) const;
    bool selectOperation(Surface channel, std::string_view key);
    bool setElevation(float low, float high);
    bool setSlope(float degrees);
    bool showOverlay = true, showDab = false;
    int previewChannel() const {
        return previewMode;
    }
    void finishViewport(bool cancel);
    bool undo();
    bool redo();
    bool cancel();
    bool save();
    std::string message;

  private:
    uint64_t documentGeneration = 0;
    std::unique_ptr<Document> doc;
    std::future<std::unique_ptr<Document>> loading;
    tour::worldmap::State map;
    Brush brush;
    float radiusStartY{};
    RadiusDrag radiusDrag;
    bool active = false, focus = false, suppress = false, picking = false;
    // A visible map and a separate 3D view share the same document.
    // Only the canvas that started a gesture may break or commit its path.
    bool viewportStroke = false;
    // One map can display edits from both map and viewport contacts.
    // The dirty rectangle only covers consecutive revisions since its
    // last refresh. Undo or a separate document edit breaks the chain.
    std::optional<tour::worldmap::Bounds> paintChange;
    uint64_t paintRevision = 0;
    void strokePath(std::span<const glm::vec2> points,
                    const Brush& applied,
                    const smvk::terrain::TerrainHField* surface);
    bool showSource = false;
    EcotopeTable displayedTable;
    int displayedChannel = -1;
    float displayedOpacity = 0;
    bool displayedScene = false;
    float overlay = 1.f, water = 0;
    char folder[1024]{};
    editor::brush::PresetMenu presetMenu{"Custom", {}};
    void channelSelector(bool viewport);
    void channelTargets();
    void operationControl(Surface channel, const char* label);
    void terrainFilters();
    void ecotopeControls();
    void presets();
    int overlayChannel = 0;
    int requestedLayer = -1;
    float displayedDatum = 0, displayedHeightScale = 0;
    const void* displayedChannels = nullptr;
    glm::vec2 mapSample{};
    void open();
    void poll();
    std::filesystem::path requested;
    int previewMode = 0;
};
} // namespace editor::ecotope
