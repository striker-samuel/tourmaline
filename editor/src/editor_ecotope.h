// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include "editor_brush_presets.h"
#include <Engine/Rendergraph/terrain_hfield.h>
#include <Engine/Rendergraph/terrain_meta.h>
#include <Engine/Rendergraph/terrain_pack.h>

#include <deque>
#include <filesystem>
#include <map>
#include <optional>
#include <vector>

namespace editor::ecotope {

// Read the source tiles once into the renderer's packed layout.
void LoadTerrainSource(const std::filesystem::path& directory,
                       smvk::terrain::TerrainHField& field,
                       std::vector<std::vector<uint8_t>>& masks);

enum class Mode { Paint, Smooth, Restore };
struct Brush {
    Mode mode = Mode::Paint;
    editor::brush::WorldPaint channels;
    float radius = 45, hardness = 0.55f, flow = 0.35f, spacing = 0.22f;
    float low = -10000, high = 10000, slope = 90;
    bool filterHeight = false, filterSlope = false;
};

// One terrain.meta source directory. Cooked files are never modified.
// A stroke snapshots only touched tiles. Undo swaps their buffers with
// the previous version so redo does not re-evaluate filters or pressure.
class Document {
  public:
    static constexpr int side = smvk::terrain::kMaskTileRes;
    using Pixel = glm::u8vec4;
    void load(const std::filesystem::path& directory);
    void save();
    glm::vec2 origin() const {
        return {meta.originX, meta.originZ};
    }
    float pitch() const {
        return meta.gBlock / side;
    }
    float elevation(glm::vec2 p) const;
    Pixel sample(glm::vec2 p) const;
    void stroke(glm::vec2 p, const Brush& brush);
    // Keep one undo record when a viewport ray jumps over hidden ground.
    std::optional<glm::vec2> lastHit() const {
        return anchor;
    }
    void breakSegment() {
        anchor.reset();
    }
    void finish();
    void cancel();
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
    size_t dirtyCount() const;
    // Publish the latest dabs once per frame, independently of undo boundaries.
    size_t publish(std::vector<std::vector<uint8_t>>& masks,
                   const tour::worldchannels::ResolutionProfile& profile,
                   std::vector<uint64_t>& revisions,
                   std::vector<uint32_t>& changed) const;
    bool profileChanged() const {
        return resolution != meta.resolution || palette != meta.palette;
    }
    tour::worldchannels::WorldPalette palette;
    tour::worldchannels::ResolutionProfile resolution;
    smvk::terrain::TerrainMeta meta;
    std::filesystem::path root;

  private:
    struct Tile {
        std::vector<Pixel> pixels;
        uint64_t revision = 0;
    };
    struct Source {
        Tile live;
        uint64_t saved = 0;
        uint64_t fingerprint = 0;
        std::vector<Pixel> original;
    };
    using Edit = std::map<int, Tile>;
    int blocks = 0, heightWidth = 0;
    uint64_t serial = 0, metaFingerprint = 0;
    std::vector<uint16_t> heights;
    std::vector<Source> tiles;
    std::deque<Edit> past, future;
    Edit pending;
    std::optional<glm::vec2> anchor;
    float toNext = 0;
    void exchange(Edit& change);
    void dab(glm::vec2 center, const Brush& brush);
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
