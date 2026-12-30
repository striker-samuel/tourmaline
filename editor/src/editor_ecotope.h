// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include "editor_brush_presets.h"
#include "editor_mask_revision.h"
#include "editor_terrain_grid.h"
#include <Engine/Rendergraph/terrain_hfield.h>
#include <Engine/Rendergraph/terrain_meta.h>
#include <Engine/Rendergraph/terrain_pack.h>
#include <Engine/WorldPartition/EcotopeTable.h>

#include <algorithm>
#include <array>
#include <bit>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <vector>

namespace terraincook {
struct PlacementPlan;
class RoadLayers;
} // namespace terraincook

namespace tour {
struct TerrainSource;
struct WorldPage;
namespace worldchannels {
class WorldChannels;
struct EcotopeCollections;
} // namespace worldchannels
} // namespace tour

namespace editor::ecotope {
using tour::worldchannels::EcotopeMix;
using tour::worldchannels::EcotopeTable;

// Read the source tiles once into the renderer's packed layout.
void LoadTerrainSource(const std::filesystem::path& directory,
                       smvk::terrain::TerrainHField& field,
                       std::vector<std::vector<uint8_t>>& masks);

// Source-only renderer binding. Placement consumes live scene tables.
// A broken optional rule set leaves the base terrain available for editing.
struct PlacementPreview {
    std::shared_ptr<terraincook::PlacementPlan> plan;
    std::shared_ptr<tour::worldchannels::EcotopeCollections> collections;
    std::vector<uint32_t> changedStands;
    bool membershipChanged = false;
};
std::shared_ptr<PlacementPreview> LoadTerrainPreview(
    const std::filesystem::path& directory,
    tour::TerrainSource& source,
    const std::vector<const tour::WorldPage*>& pages,
    std::string& placementError,
    const std::filesystem::path& contentDir,
    uint32_t editedWidth = 0);
void LoadTerrainEffects(const std::filesystem::path& directory,
                        tour::TerrainSource& source,
                        tour::worldchannels::WorldChannels& channels,
                        const std::function<std::filesystem::path(const std::string&)>& resolve);

enum class Mode { Paint, Smooth, Restore };
struct Brush {
    Mode mode = Mode::Paint;
    editor::brush::WorldPaint channels;
    tour::brush::Tip tip;
    float radius = 45, hardness = 0.55f, flow = 0.35f, spacing = 0.22f;
    float low = -10000, high = 10000, slope = 90;
    bool filterHeight = false, filterSlope = false;
    Brush applied(float pitch,
                  float radiusScale,
                  float flowScale,
                  bool smooth,
                  bool restore) const {
        auto result = *this;
        result.radius = std::max(pitch, radius * radiusScale);
        result.flow *= flowScale;
        if (smooth)
            result.mode = Mode::Smooth;
        if (restore)
            result.mode = Mode::Restore;
        return result;
    }
};

// The terrain limits apply to individual mask texels. This readout does
// not predict coverage, tip opacity or the result across a whole dab.
struct FilterSample {
    glm::vec2 cell;
    float height, degrees;
    bool heightBlocked, slopeBlocked;
    bool blocked() const {
        return heightBlocked || slopeBlocked;
    }
    void label(char* text, size_t size) const;
};

// One hypothetical contact. Changes count source texels even if two
// palette indices happen to resolve to the same rendered colour.
struct DabPreview {
    enum class State { Ready, Invalid, TooLarge, Unsupported };
    State state = State::Invalid;
    float radius{};
    unsigned changed{}, tiles{}, ecotope{}, density{}, coverage{}, holes{}, filled{};
    glm::u8vec4 pixel{};
    EcotopeMix mix{};
    void label(char* text, size_t size) const;
};

// One terrain.meta source directory. Cooked files are never modified.
// Keep the live planes contiguous for publication. History and the Restore
// brush retain only modified blocks, independently for each plane.
class Document {
  public:
    static constexpr int side = smvk::terrain::kMaskTileRes;
    using Pixel = glm::u8vec4;
    void load(const std::filesystem::path& directory);
    void reloadRoads();
    void save();
    SourceGrid grid; // Proposed copy dimensions, separate from shared source settings.
    unsigned sourceWidth() const {
        return unsigned(heightWidth);
    }
    SourceGrid originalGrid() const {
        return {sourceWidth() / SourceGrid::tile, unsigned(blocks), meta.worldSize};
    }
    bool resizing() const {
        return grid.width() != sourceWidth() || grid.blocks != unsigned(blocks) ||
               grid.metres != meta.worldSize;
    }
    GridCopy snapshotGrid(std::span<const std::pair<uint32_t, uint16_t>> sculpt,
                          unsigned editWidth) const;
    glm::vec2 origin() const {
        return {meta.originX, meta.originZ};
    }
    float pitch() const {
        return meta.gBlock / side;
    }
    float maxBrushRadius() const {
        return std::min({meta.worldSize, pitch() * 256.f, 40000.f});
    }
    float elevation(glm::vec2 p) const;
    Pixel sample(glm::vec2 p) const;
    std::optional<FilterSample> filterAt(
        glm::vec2 p,
        const Brush& brush,
        const smvk::terrain::TerrainHField* surface = nullptr) const;
    EcotopeMix painted(glm::vec2 p) const;
    DabPreview footprint(glm::vec2 center,
                         const Brush& brush,
                         const smvk::terrain::TerrainHField* surface = nullptr) const;
    EcotopeTable ecotopes;
    // The viewport can supply the current sculpted surface. Source-map
    // sessions use the full-resolution height tiles saved on disk.
    void stroke(glm::vec2 p,
                const Brush& brush,
                const smvk::terrain::TerrainHField* surface = nullptr);
    // Consecutive contacts with one tip, pressure and mode. Retain every
    // change of direction and carry the spacing remainder between calls.
    void strokePath(std::span<const glm::vec2> points,
                    const Brush& brush,
                    const smvk::terrain::TerrainHField* surface = nullptr);
    // Keep one undo record when a viewport ray jumps over hidden ground.
    std::optional<glm::vec2> lastHit() const {
        return anchor;
    }
    glm::vec2 strokeDirection() const {
        return anchor ? direction : glm::vec2(0);
    }
    void breakSegment() {
        anchor.reset();
    }
    void finish();
    void cancel();
    // Palette and paint share the same ordered history. Undoing an append is
    // safe only after undoing every stroke that could reference its ID.
    bool setPalette(EcotopeTable rows,
                    tour::worldchannels::WorldPalette colors,
                    unsigned mergeKey = 0);
    void endPaletteEdit() {
        merging = 0;
    }
    void undo();
    void redo();
    bool canUndo() const {
        return !past.empty();
    }
    bool canRedo() const {
        return !future.empty();
    }
    bool drawing() const {
        return anchor.has_value() || !pending.empty();
    }
    struct History {
        size_t undo = 0, redo = 0;
        size_t undoBytes = 0, redoBytes = 0, restoreBytes = 0;
        static constexpr size_t maxGestures = 128, budget = 128u << 20;
    };
    // Count retained data on demand, outside the per-frame UI path.
    History history() const;
    size_t dirtyCount() const;
    // Number of tiles in the most recent finish(), independent of how
    // many of those tiles were already dirty when this gesture began.
    size_t lastStrokeTiles() const {
        return finishedTiles;
    }
    uint64_t previewRevision() const {
        return serial;
    }
    // Publish the latest dabs once per frame, independently of undo boundaries.
    size_t publish(std::vector<std::vector<uint8_t>>& masks,
                   const tour::worldchannels::ResolutionProfile& profile,
                   std::vector<MaskRevision>& revisions,
                   std::vector<uint32_t>& changed,
                   PlacementPreview* placement = nullptr) const;
    bool profileChanged() const {
        return resolution != meta.resolution || palette != meta.palette || ecotopes != savedTable;
    }
    tour::worldchannels::WorldPalette palette;
    tour::worldchannels::ResolutionProfile resolution;
    smvk::terrain::TerrainMeta meta;
    std::filesystem::path root;

  private:
    struct Tile {
        std::vector<Pixel> pixels;
        // Flat ocean tiles share a read-only plane until their first stroke.
        std::shared_ptr<const std::vector<Pixel>> shared;
        const std::vector<Pixel>& plane() const {
            return shared ? *shared : pixels;
        }
        void writable() {
            if (shared) {
                pixels = *shared;
                shared.reset();
            }
        }
        EcotopeTable::Tile paint;
        uint32_t used = 0;
        EcotopeMix mix(int i) const {
            return paint.empty() ? EcotopeMix{} : paint[i];
        }
        MaskRevision stamp(const EcotopeTable& table, uint32_t layout) const;
        uint64_t revision = 0, paintRevision = 0;
    };
    static constexpr int blockSide = 32, across = side / blockSide;
    static_assert(side % blockSide == 0 && across * across <= 64);
    static constexpr int block(int i) {
        return i / (side * blockSide) * across + i % side / blockSide;
    }
    template <class T> struct Blocks {
        using Block = std::array<T, blockSide * blockSide>;
        std::array<std::unique_ptr<Block>, across * across> data;
        uint64_t occupied = 0;
        size_t bytes() const {
            return std::popcount(occupied) * sizeof(Block);
        }
        const T& at(int i, const T& fallback) const {
            const auto& b = data[block(i)];
            return b ? (*b)[i / side % blockSide * blockSide + i % blockSide] : fallback;
        }
        void capture(const std::vector<T>& live, uint64_t mask);
        void exchange(std::vector<T>& live);
        void retain(uint64_t mask);
    };
    struct Snapshot {
        Blocks<Pixel> pixels;
        Blocks<EcotopeMix> paint;
        size_t blockBytes() const {
            return pixels.bytes() + paint.bytes();
        }
    };
    struct Patch : Snapshot {
        Patch(const Tile& t, const Snapshot* original)
            : priorPixels(original ? original->pixels.occupied : 0),
              priorPaint(original ? original->paint.occupied : 0), revision(t.revision),
              paintRevision(t.paintRevision), used(t.used), hadPaint(!t.paint.empty()) {}
        size_t bytes() const {
            return sizeof(*this) + blockBytes();
        }
        // Returning to a partially edited tile can still free the Restore
        // blocks introduced by this gesture.
        uint64_t priorPixels, priorPaint;
        uint64_t revision, paintRevision;
        uint32_t used;
        bool hadPaint;
    };
    struct Source {
        Tile live;
        uint64_t saved = 0, savedPaint = 0;
        bool dirty() const {
            return live.revision != saved || live.paintRevision != savedPaint;
        }
        uint64_t fingerprint = 0;
        std::unique_ptr<Snapshot> original;
        void remember(uint64_t pixels, uint64_t paint);
        MaskRevision savedStamp;
    };
    using Edit = std::map<int, Patch>;
    static size_t editBytes(const Edit& change);
    int blocks = 0, heightWidth = 0;
    uint64_t serial = 0, metaFingerprint = 0;
    std::shared_ptr<const terraincook::RoadLayers> roads;
    std::vector<uint8_t> savedEcotopeBytes;
    uint64_t savedPaintStamp{};
    EcotopeTable savedTable;
    std::vector<uint16_t> heights;
    std::vector<uint64_t> heightStamps;
    std::vector<Source> tiles;
    // Block exchange changes values, never the occupied masks or patch size.
    struct PaletteEdit {
        EcotopeTable rows;
        tour::worldchannels::WorldPalette colors;
    };
    struct Gesture {
        Edit edit;
        size_t bytes;
        std::unique_ptr<PaletteEdit> palette;
    };
    unsigned merging = 0;
    void push(Gesture gesture);
    void exchange(Gesture& gesture);
    std::deque<Gesture> past, future;
    size_t pastBytes = 0;
    Edit pending;
    size_t finishedTiles = 0;
    std::optional<glm::vec2> anchor;
    glm::vec2 direction{};
    editor::brush::MaskProgram program;
    float toNext = 0;
    void exchange(Edit& change);
    Tile& editTile(int id, uint64_t revision, uint64_t pixels, uint64_t paint);
    struct Row;
    void paintRun(std::span<const glm::vec2> centers, const Brush& brush);
    void dab(glm::vec2 center, const Brush& brush, const smvk::terrain::TerrainHField* surface);
    template <bool Preview, class Put, class Commit = std::nullptr_t>
    void visitDab(glm::vec2 center,
                  const Brush& brush,
                  const smvk::terrain::TerrainHField* surface,
                  const editor::brush::MaskProgram& bound,
                  Put put,
                  Commit commit = nullptr) const;
    int tile(int x, int z) const {
        return z / side * blocks + x / side;
    }
    static int index(int x, int z) {
        return z % side * side + x % side;
    }
    Pixel texel(int x, int z) const;
    std::filesystem::path mask(int id) const;
};
} // namespace editor::ecotope
