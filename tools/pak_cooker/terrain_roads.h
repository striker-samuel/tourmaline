// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Source-side procedural. Both editor and cooker combine the same immutable
// splines with the *base* paint and soil pages. No spline evaluator at runtime.
#include <Engine/Asset/shape_asset.h>
#include <Engine/Rendergraph/terrain_meta.h>
#include <Engine/Rendergraph/terrain_pack.h>
#include <Engine/Rendergraph/terrain_surfaces.h>
#include <Engine/WorldPartition/EcotopeTable.h>
#include <map>
#include <stdexcept>

namespace terraincook {
class RoadLayers {
    using Table = tour::worldchannels::EcotopeTable;
    using Mix = tour::worldchannels::EcotopeMix;
    static constexpr int Side = smvk::terrain::kMaskTileRes;
    struct Cell {
        uint8_t amount{}, row{}, density{};
    };
    struct Road {
        unsigned row{};
        float width{}, feather{}, tracks{}, density{};
        tour::ShapeGeometry geometry;
    };
    struct Pixel {
        uint8_t dist = 255, tracks = 0;
    };
    static constexpr int Page = tour::terrain_surfaces::RoadPage;
    static constexpr int Grid = tour::terrain_surfaces::RoadGrid;
    using Patch = std::array<Pixel, Page * Page>;
    std::map<unsigned, Patch> pages;
    std::vector<std::vector<Cell>> tiles;
    std::vector<std::string> shapes;

    static std::string ReadText(const std::filesystem::path& path) {
        if (!std::filesystem::is_regular_file(std::filesystem::symlink_status(path)))
            throw std::runtime_error("Expected regular road input " + path.filename().string());
        std::ifstream input(path, std::ios::binary | std::ios::ate);
        const auto n = input.tellg();
        if (n <= 0 || n > 4 * 1024 * 1024)
            throw std::runtime_error("Missing or oversized road input " + path.filename().string());
        std::string data(size_t(n), '\0');
        if (!input.seekg(0).read(data.data(), n))
            throw std::runtime_error("Cannot read road input " + path.filename().string());
        return data;
    }

    static uint8_t Byte(float value) {
        return uint8_t(std::clamp(value, 0.f, 1.f) * 255.f + .5f);
    }

    void Stamp(const smvk::terrain::TerrainMeta& meta, const Road& r, size_t& budget) {
        const unsigned n = smvk::terrain::BlocksPerAxis(meta);
        if (tiles.empty())
            tiles.resize(size_t(n) * n);
        const glm::vec2 origin(meta.originX, meta.originZ);
        const float reach = std::max(r.width, r.width * .5f + r.feather);
        const auto& g = r.geometry;
        for (size_t i = 0; i < g.indices.size(); i += 2) {
            const auto& p = g.vertices[g.indices[i]];
            const auto& q = g.vertices[g.indices[i + 1]];
            const glm::vec2 a = glm::vec2(p.x, p.z) - origin;
            const glm::vec2 b = glm::vec2(q.x, q.z) - origin;
            const auto d = b - a;
            const float length2 = glm::dot(d, d);
            if (!std::isfinite(length2))
                throw std::runtime_error("Road coordinates out of range");
            if (length2 < 1.e-10f)
                continue;
            const auto lo = glm::min(a, b) - reach, hi = glm::max(a, b) + reach;
            const auto distance = [&](glm::vec2 xz) {
                const float t = std::clamp(glm::dot(xz - a, d) / length2, 0.f, 1.f);
                return glm::length(xz - (a + t * d));
            };
            // Enumerate only the expanded segment bounds. The table stores
            // 62 interior texels plus a duplicate border on either side.
            const auto raster = [&](int count, int apron, auto emit) {
                const float pitch = meta.worldSize / float(count);
                const glm::ivec2 first(glm::floor(glm::clamp(lo / pitch, 0.f, float(count))));
                const glm::ivec2 end(glm::ceil(glm::clamp(hi / pitch, 0.f, float(count))));
                const size_t cost =
                    size_t(end.x - first.x + apron * 2) * size_t(end.y - first.y + apron * 2);
                if (cost > budget)
                    throw std::runtime_error("Road raster budget exceeded");
                budget -= cost;
                for (int z = first.y - apron; z < end.y + apron; ++z)
                    for (int x = first.x - apron; x < end.x + apron; ++x) {
                        const float dist = distance((glm::vec2(x, z) + .5f) * pitch);
                        if (dist < reach)
                            emit(x, z, dist);
                    }
            };
            raster(int(n) * Side, 0, [&](int x, int z, float dist) {
                const float half = r.width * .5f;
                const auto amount = Byte(1.f - glm::smoothstep(half, half + r.feather, dist));
                if (!amount)
                    return;
                auto& tile = tiles[z / Side * n + x / Side];
                if (tile.empty())
                    tile.resize(Side * Side);
                auto& cell = tile[z % Side * Side + x % Side];
                if (amount > cell.amount)
                    cell = {amount, uint8_t(r.row), Byte(r.density)};
            });
            constexpr int inner = Page - 2;
            raster(Grid * inner, 1, [&](int x, int z, float dist) {
                if (dist >= r.width)
                    return;
                // Include guard copies, including diagonal page neighbours.
                for (int j = std::max(0, z - 1) / inner; j <= std::min(Grid - 1, (z + 1) / inner);
                     ++j)
                    for (int k = std::max(0, x - 1) / inner;
                         k <= std::min(Grid - 1, (x + 1) / inner);
                         ++k) {
                        auto& page = pages[j * Grid + k];
                        if (pages.size() > tour::terrain_surfaces::RoadColumns *
                                               tour::terrain_surfaces::RoadMaxRows)
                            throw std::runtime_error("Road layer exceeds the surface atlas");
                        auto& dst = page[(z - j * inner + 1) * Page + x - k * inner + 1];
                        const uint8_t value = Byte(dist / r.width);
                        if (value < dst.dist)
                            dst = {value, Byte(r.tracks)};
                    }
            });
        }
    }

  public:
    static constexpr const char* File = "roads.placement";
    static RoadLayers Read(const std::filesystem::path& root,
                           const smvk::terrain::TerrainMeta& meta,
                           size_t rowCount) {
        RoadLayers result;
        if (!std::filesystem::exists(root / File))
            return result;
        std::istringstream input(ReadText(root / File));
        input.imbue(std::locale::classic());
        std::string tag, path;
        unsigned version;
        if (!(input >> tag >> version) || tag != "roads" || version != 1)
            throw std::runtime_error("Invalid roads.placement header");
        size_t budget = 32 * 1024 * 1024;
        while (input >> tag) {
            Road r;
            if (tag != "road" || result.shapes.size() >= 256 ||
                !(input >> std::quoted(path) >> r.row >> r.width >> r.feather >> r.tracks >>
                  r.density) ||
                path.find_first_of("/\\:") != std::string::npos ||
                path.find('\0') != std::string::npos || !path.ends_with(".shape") ||
                r.row >= rowCount || r.row >= Table::Capacity ||
                !(r.width > 0 && r.width <= 128 && r.feather > 0 && r.feather <= 128 &&
                  r.tracks >= 0 && r.tracks <= 1 && r.density >= 0 && r.density <= 1))
                throw std::runtime_error("Invalid road placement rule or ecotope row");
            std::string error;
            tour::ShapeAsset shape;
            if (!tour::ParseShapeAsset(ReadText(root / path), shape, error) ||
                shape.kind != tour::ShapeKind::Spline ||
                !tour::TessellateShape(shape, r.geometry, error))
                throw std::runtime_error("Invalid road spline " + path + " " + error);
            result.Stamp(meta, r, budget);
            result.shapes.push_back(path);
        }
        if (result.shapes.empty() || !input.eof())
            throw std::runtime_error("Expected road spline rules");
        return result;
    }

    void ApplyAll(std::vector<Table::Tile>& paint,
                  std::vector<uint8_t>& bytes,
                  unsigned blocks,
                  const Table& table) const {
        if (shapes.empty())
            return;
        std::vector<uint8_t> dirty(paint.size());
        for (unsigned i = 0; i < paint.size(); ++i)
            if (Has(i)) {
                Apply(i, paint[i]);
                dirty[i] = 1;
            }
        bytes = table.Encode(
            blocks, Side, [&](unsigned i) -> const auto& { return paint[i]; }, bytes, dirty);
    }

    const auto& Shapes() const {
        return shapes;
    }
    bool Has(unsigned tile) const {
        return tile < tiles.size() && !tiles[tile].empty();
    }

    Mix Paint(unsigned tile, unsigned i, Mix base) const {
        if (!Has(tile))
            return base;
        const auto c = tiles[tile][i];
        if (!c.amount)
            return base;
        Table::Weights weights;
        weights.Add(base, float(255 - c.amount) / 255.f);
        weights.w[c.row] += c.amount;
        return weights.Pack();
    }

    uint8_t Density(unsigned tile, unsigned i, uint8_t base) const {
        if (!Has(tile))
            return base;
        const auto c = tiles[tile][i];
        return uint8_t(((255 - c.amount) * base + c.amount * c.density + 127) / 255);
    }

    void Apply(unsigned tile, Table::Tile& paint) const {
        if (!Has(tile))
            return;
        paint.resize(Side * Side);
        for (unsigned i = 0; i < paint.size(); ++i)
            paint[i] = Paint(tile, i, paint[i]);
    }

    void ApplyDensity(unsigned tile, std::span<uint8_t> rgba) const {
        if (!Has(tile))
            return;
        if (rgba.size() != Side * Side * 4)
            throw std::runtime_error("Wrong road density tile size");
        for (unsigned i = 0; i < Side * Side; ++i)
            rgba[4 * i + 1] = Density(tile, i, rgba[4 * i + 1]);
    }

    void Compose(std::vector<uint8_t>& surface) const {
        if (pages.empty() || surface.empty())
            return;
        namespace ts = tour::terrain_surfaces;
        ts::SurfaceLayout layout;
        if (!ts::Valid(surface, layout))
            throw std::runtime_error("Invalid road surface set");
        if (!layout.roadHeight)
            return; // A world with no soil material still gets ecotope and density.
        const auto offset = layout.roadOffset;
        unsigned next = layout.roadHeight / Page * ts::RoadColumns;
        const size_t rows = (next + pages.size() + ts::RoadColumns - 1) / ts::RoadColumns;
        if (rows > ts::RoadMaxRows)
            throw std::runtime_error("Road atlas page capacity exceeded");
        surface.resize(offset + rows * ts::RoadRowBytes, 0);
        auto* atlas = surface.data() + offset;
        for (const auto& [key, patch] : pages) {
            auto* entry = atlas + 2 * key;
            const auto old = unsigned(entry[0]) | (unsigned(entry[1]) << 8);
            const auto slot = next++;
            entry[0] = uint8_t(slot);
            entry[1] = uint8_t(slot >> 8);
            const auto address = [&](unsigned s, unsigned x, unsigned z) {
                return atlas + 2 * (((s / ts::RoadColumns) * Page + z) * ts::RoadWidth +
                                    (s % ts::RoadColumns) * Page + x);
            };
            for (unsigned z = 0; z < Page; ++z)
                for (unsigned x = 0; x < Page; ++x) {
                    const auto src = patch[z * Page + x];
                    auto* dst = address(slot, x, z);
                    const auto* base = address(old, x, z);
                    const bool retain = old && base[0] <= src.dist;
                    dst[0] = retain ? base[0] : src.dist;
                    dst[1] = retain ? base[1] : src.tracks;
                }
        }
    }
};
} // namespace terraincook
