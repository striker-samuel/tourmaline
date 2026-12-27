// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_ecotope.h"
#include "../../tools/pak_cooker/ecotope_collections.h"
#include "../../tools/pak_cooker/terrain_channels.h"
#include <Engine/App/world.h>
#include <Engine/Graph/world_effects.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <stb_image.h>
#include <stb_image_write.h>
#include <stdexcept>
#include <thread>

namespace editor::ecotope {
namespace fs = std::filesystem;
namespace {
using Pixel = Document::Pixel;
static_assert(sizeof(Pixel) == 4);
constexpr int hSide = smvk::terrain::kHeightTileRes;
constexpr int side = Document::side;

std::vector<uint8_t> readFile(const fs::path& path) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    auto n = in.tellg();
    if (n <= 0 || n > 16 * 1024 * 1024)
        throw std::runtime_error("Missing or oversized source " + path.filename().string());
    std::vector<uint8_t> data(static_cast<size_t>(n));
    if (!in.seekg(0).read(reinterpret_cast<char*>(data.data()), std::streamsize(n)))
        throw std::runtime_error("Cannot read " + path.filename().string());
    return data;
}

// Exact conflict and write verification without allocating a second copy
// of the island's compressed paint on every density-only save.
bool matchesFile(const fs::path& path, std::span<const uint8_t> data) {
    if (data.empty())
        return !fs::exists(path);
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in || in.tellg() != std::streamoff(data.size()))
        return false;
    in.seekg(0);
    std::array<uint8_t, 65536> chunk;
    while (!data.empty()) {
        const auto n = std::min(data.size(), chunk.size());
        if (!in.read(reinterpret_cast<char*>(chunk.data()), std::streamsize(n)) ||
            std::memcmp(chunk.data(), data.data(), n))
            return false;
        data = data.subspan(n);
    }
    return true;
}

uint64_t fingerprint(const std::vector<uint8_t>& data) {
    uint64_t hash = 14695981039346656037ull;
    for (uint8_t b : data)
        hash = (hash ^ b) * 1099511628211ull;
    return hash;
}

std::vector<Pixel> decode(const fs::path& path, int size, uint64_t* hash = nullptr) {
    const auto bytes = readFile(path);
    int w, h, channels;
    if (!stbi_info_from_memory(bytes.data(), int(bytes.size()), &w, &h, &channels) || w != size ||
        h != size || channels != 4 || stbi_is_16_bit_from_memory(bytes.data(), int(bytes.size())))
        throw std::runtime_error("Expected RGBA8 " + std::to_string(size) + "px " +
                                 path.filename().string());
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> image(
        stbi_load_from_memory(bytes.data(), int(bytes.size()), &w, &h, &channels, 4),
        stbi_image_free);
    if (!image)
        throw std::runtime_error("Cannot decode " + path.filename().string());
    if (hash)
        *hash = fingerprint(bytes);
    std::vector<Pixel> out(size * size);
    std::memcpy(out.data(), image.get(), out.size() * sizeof(Pixel));
    return out;
}

glm::vec4 weights(Pixel p) {
    return glm::vec4(p) / 255.f;
}

// Short, synchronous CPU work. Keep the editor thread on one partition
// and join before any renderer, history or preview consumer can run.
// Limit fan-out even on workstations with many logical processors.
constexpr size_t maxParts = 8;
size_t partCount(size_t requested) {
    static const size_t available =
        std::clamp<size_t>(std::thread::hardware_concurrency(), 1, maxParts);
    return std::min(requested, available);
}

template <class Run> void runParts(size_t count, const Run& run) {
    if (count <= 1) {
        run(0);
        return;
    }
    std::array<std::future<void>, maxParts - 1> workers;
    for (size_t i = 1; i < count; ++i)
        workers[i - 1] = std::async([&, i] { run(i); });
    run(0);
    for (size_t i = 1; i < count; ++i)
        workers[i - 1].get();
}

// Equal byte counts need not have the same packing (e.g. swapping
// quarter-resolution density and full-resolution coverage). Include
// only the effective mask divisors in the preview revision.
uint64_t maskLayout(const tour::worldchannels::ResolutionProfile& profile) {
    using tour::worldchannels::Surface;
    const auto key = uint64_t(profile.Get(Surface::Ecotope)) |
                     (uint64_t(profile.Get(Surface::Density)) << 8) |
                     (uint64_t(profile.Get(Surface::Coverage)) << 16);
    return key * 1099511628211ull;
}

struct PlacementSource {
    tour::worldchannels::EcotopeCollections collections;
    std::vector<EcotopeTable::Tile> paint;
    tour::worldchannels::EcotopePaint index;
    EcotopeTable table;
};

void loadTiles(const fs::path& directory,
               smvk::terrain::TerrainHField& field,
               std::vector<std::vector<uint8_t>>& masks,
               PlacementSource& source,
               bool preview) {
    namespace t = smvk::terrain;
    const auto text = readFile(directory / "terrain.meta");
    std::string err;
    auto& m = field.meta;
    if (!t::ParseTerrainMetaText({reinterpret_cast<const char*>(text.data()), text.size()}, m, err))
        throw std::runtime_error(err);
    const auto n = t::TilesPerAxis(m), blocks = t::BlocksPerAxis(m);
    if (blocks > 48 || n > 8 || !std::isfinite(m.baseY + m.range))
        throw std::runtime_error("Editor limit is 48 x 48 masks and 8 x 8 height tiles");
    auto& paint = source.paint;
    auto& table = source.table;
    paint.resize(blocks * blocks);
    if (const auto data = EcotopeTable::Read(directory); !data.empty()) {
        table = EcotopeTable::Decode(
            data, blocks, side, [&](unsigned i, auto t) { paint[i] = std::move(t); });
        if (preview)
            source.index.Load(data, blocks, side);
    }
    auto& tiles = source.collections.tiles;
    if (preview && fs::exists(directory / "ecotopes.placement"))
        tiles.resize(blocks * blocks);
    const auto read = [&](std::string name, int size, bool height, unsigned tileId = 0) {
        auto pixels = decode(directory / (name + ".png"), size);
        if (!height) {
            std::span<uint8_t> rgba{reinterpret_cast<uint8_t*>(pixels.data()),
                                    pixels.size() * sizeof(Pixel)};
            if (!tiles.empty())
                tiles[tileId].rows = terraincook::ContributingRows(rgba, paint[tileId], table);
            table.Apply(rgba, paint[tileId]);
        }
        const std::span<const uint8_t> bytes(reinterpret_cast<const uint8_t*>(pixels.data()),
                                             pixels.size() * sizeof(Pixel));
        if (!height)
            return terraincook::CookMasks(bytes, size, m.resolution);
        auto data = terraincook::CookHeights(bytes, size, m.resolution);
        terraincook::PackHeightTexture(data);
        return data;
    };
    field.tiles.resize(n * n);
    for (unsigned i = 0; i < n * n; ++i)
        field.tiles[i] = read(t::HTileName(i % n, i / n), hSide, true);
    masks.resize(blocks * blocks);
    for (unsigned i = 0; i < blocks * blocks; ++i)
        masks[i] = read(t::STileName(i % blocks, i / blocks), side, false, i);
}

} // namespace

void LoadTerrainSource(const fs::path& directory,
                       smvk::terrain::TerrainHField& field,
                       std::vector<std::vector<uint8_t>>& masks) {
    PlacementSource source;
    loadTiles(directory, field, masks, source, false);
}

std::shared_ptr<PlacementPreview> LoadTerrainPreview(
    const fs::path& directory,
    tour::TerrainSource& source,
    const std::vector<const tour::WorldPage*>& pages,
    std::string& placementError,
    const fs::path& contentDir) {
    placementError.clear();
    PlacementSource data;
    loadTiles(directory, source.hfield, source.masks, data, true);
    source.ecotopes = std::move(data.table);
    source.ecotopePaint = std::move(data.index);
    source.ecotopeCollections.reset();
    if (data.collections.tiles.empty())
        return {};
    try {
        auto placement = std::make_shared<PlacementPreview>();
        placement->plan = std::make_shared<terraincook::PlacementPlan>();
        const auto text = readFile(directory / "ecotopes.placement");
        terraincook::BuildEcotopeCollections(data.collections,
                                             std::string(text.begin(), text.end()),
                                             source.hfield.meta,
                                             source.ecotopes.rows.size(),
                                             pages,
                                             data.paint,
                                             (contentDir / "").generic_string(),
                                             placement->plan.get());
        placement->collections =
            std::make_shared<tour::worldchannels::EcotopeCollections>(std::move(data.collections));
        source.ecotopeCollections = placement->collections;
        return placement;
    } catch (const std::exception& e) {
        placementError = e.what();
        return {};
    }
}

void LoadTerrainEffects(const fs::path& directory,
                        tour::TerrainSource& source,
                        tour::worldchannels::WorldChannels& channels,
                        const std::function<fs::path(const std::string&)>& resolve) {
    const auto path = directory / "world.effects";
    if (!fs::exists(path))
        return;
    const auto text = readFile(path);
    auto effects = std::make_shared<tour::WorldEffects>(
        tour::WorldEffects::Read(nlohmann::json::parse(text), [&](const std::string& guid) {
            return tour::ProceduralGraph::Load(resolve(guid));
        }));
    auto meta = source.hfield.meta;
    effects->BindTerrain(meta, channels);
    source.hfield.meta.palette = std::move(meta.palette);
    source.effects = std::move(effects);
}

fs::path Document::mask(int id) const {
    return root / (smvk::terrain::STileName(id % blocks, id / blocks) + ".png");
}

void Document::load(const fs::path& directory) {
    // Decode off the UI thread into a fresh document. A failed import
    // must not affect the open source or an in-progress edit.
    if (!tiles.empty())
        throw std::logic_error("Open terrain in a fresh document");
    root = fs::absolute(directory);
    const auto text = readFile(root / "terrain.meta");
    std::string err;
    if (!smvk::terrain::ParseTerrainMetaText(
            {reinterpret_cast<const char*>(text.data()), text.size()}, meta, err))
        throw std::runtime_error(err);
    resolution = meta.resolution;
    palette = meta.palette;
    metaFingerprint = fingerprint(text);
    blocks = int(smvk::terrain::BlocksPerAxis(meta));
    const int n = int(smvk::terrain::TilesPerAxis(meta));
    heightWidth = n * hSide;
    // The full 40 km test source uses 432 MiB. Bound eager loading
    // independently of the much larger paged runtime limit.
    if (blocks > 48 || n > 8 || !std::isfinite(meta.baseY + meta.range))
        throw std::runtime_error("Editor limit is 48 x 48 masks and 8 x 8 height tiles");
    heights.resize(size_t(heightWidth) * heightWidth);
    for (int z = 0; z < n; ++z)
        for (int x = 0; x < n; ++x) {
            const auto pixels = decode(root / (smvk::terrain::HTileName(x, z) + ".png"), hSide);
            for (int j = 0; j < hSide; ++j)
                for (int i = 0; i < hSide; ++i) {
                    const auto p = pixels[j * hSide + i];
                    heights[(z * hSide + j) * heightWidth + x * hSide + i] =
                        uint16_t(p.r * 256 + p.g);
                }
        }
    tiles.resize(blocks * blocks);
    savedEcotopeBytes = EcotopeTable::Read(root);
    const auto& data = savedEcotopeBytes;
    if (!data.empty())
        ecotopes = EcotopeTable::Decode(data, blocks, side, [&](unsigned i, auto t) {
            auto& live = tiles[i].live;
            for (const auto& m : t)
                for (unsigned j = 0; j < 4; ++j)
                    if (m.weight[j])
                        live.used |= 1u << m.index[j];
            live.paint = std::move(t);
        });
    savedTable = ecotopes;
    for (int i = 0; i < blocks * blocks; ++i) {
        tiles[i].live.pixels = decode(mask(i), side, &tiles[i].fingerprint);
        tiles[i].savedStamp = tiles[i].live.stamp(ecotopes) ^ maskLayout(meta.resolution);
    }
}

void Document::save() {
    finish();
    const auto source = root / "terrain.meta";
    const auto text = readFile(source);
    if (fingerprint(text) != metaFingerprint)
        throw std::runtime_error("Modified outside the editor: terrain.meta");
    if (!resolution.Valid())
        throw std::runtime_error("Invalid world resolution");
    std::vector<int> dirty;
    std::vector<uint8_t> paintEdits(tiles.size());
    bool savePaint = ecotopes != savedTable;
    for (int i = 0; i < int(tiles.size()); ++i) {
        const auto& t = tiles[i];
        if (t.dirty()) {
            if (t.savedPaint != t.live.paintRevision) {
                paintEdits[i] = 1;
                savePaint = true;
            }
            if (fingerprint(readFile(mask(i))) != t.fingerprint)
                throw std::runtime_error("Modified outside the editor: " +
                                         mask(i).filename().string());
            dirty.push_back(i);
        }
    }
    if (!ecotopes.Valid())
        throw std::runtime_error("Invalid ecotope palette");
    if (!matchesFile(root / EcotopeTable::File, savedEcotopeBytes))
        throw std::runtime_error("Modified outside the editor: ecotopes.bin");
    if (resolution != meta.resolution || palette != meta.palette) {
        // Retain comments, source dimensions, spacing and line endings.
        // Rewrite only settings that actually changed.
        std::string input(text.begin(), text.end()), updated;
        const char* eol = input.find("\r\n") == std::string::npos ? "\n" : "\r\n";
        size_t start = 0;
        while (start < input.size()) {
            size_t end = input.find('\n', start);
            end = end == std::string::npos ? input.size() : end + 1;
            const auto line = std::string_view(input).substr(start, end - start);
            const auto first = line.find_first_not_of(" \t");
            const auto body =
                first == std::string_view::npos ? std::string_view{} : line.substr(first);
            if (!(resolution != meta.resolution && body.starts_with("resolution.")) &&
                !(palette != meta.palette && body.starts_with("palette.")))
                updated += line;
            start = end;
        }
        if (!updated.empty() && updated.back() != '\n')
            updated += eol;
        auto add = [&](std::string_view name, auto scale) {
            updated += "resolution.";
            updated += name;
            updated += '=';
            updated += resolution.Label(scale);
            updated += eol;
        };
        if (resolution != meta.resolution) {
            add("world", resolution.world);
            for (size_t i = 0; i < resolution.names.size(); ++i)
                if (resolution.overrides[i] != tour::worldchannels::Resolution::Inherit)
                    add(resolution.names[i], resolution.overrides[i]);
        }
        if (palette != meta.palette)
            updated += tour::worldchannels::PaletteText(palette, eol);
        smvk::terrain::TerrainMeta parsed;
        std::string err;
        if (!smvk::terrain::ParseTerrainMetaText(updated, parsed, err) ||
            parsed.resolution != resolution || parsed.palette != palette)
            throw std::runtime_error("Invalid terrain metadata: " + err);
        auto tmp = source;
        tmp += ".painting";
        if (fs::exists(tmp))
            throw std::runtime_error("Check unfinished terrain.meta.painting");
        try {
            std::ofstream out(tmp, std::ios::binary);
            out << updated;
            out.close();
            const auto bytes = readFile(tmp);
            if (!out || std::string(bytes.begin(), bytes.end()) != updated)
                throw std::runtime_error("Cannot verify terrain.meta");
            fs::rename(tmp, source);
            metaFingerprint = fingerprint(bytes);
            meta = parsed;
        } catch (...) {
            std::error_code ec;
            fs::remove(tmp, ec);
            throw;
        }
    }
    if (savePaint) {
        auto data = ecotopes.Encode(
            blocks,
            side,
            [&](unsigned i) -> const auto& { return tiles[i].live.paint; },
            savedEcotopeBytes,
            paintEdits);
        const auto path = root / EcotopeTable::File;
        auto tmp = path;
        tmp += ".painting";
        if (fs::exists(tmp))
            throw std::runtime_error("Check unfinished ecotopes.bin.painting");
        try {
            std::ofstream out(tmp, std::ios::binary);
            out.write(reinterpret_cast<const char*>(data.data()), std::streamsize(data.size()));
            out.close();
            if (!out || !matchesFile(tmp, data))
                throw std::runtime_error("Cannot verify ecotopes.bin");
            fs::rename(tmp, path);
            savedEcotopeBytes = std::move(data);
            savedTable = ecotopes;
            for (auto& t : tiles)
                t.savedPaint = t.live.paintRevision;
        } catch (...) {
            std::error_code ec;
            fs::remove(tmp, ec);
            throw;
        }
    }
    for (int i : dirty) {
        auto& t = tiles[i];
        // Palette-only strokes leave the independent density/coverage PNG intact.
        const auto path = mask(i);
        if (decode(path, side) == t.live.pixels) {
            t.saved = t.live.revision;
            continue;
        }
        auto tmp = path;
        tmp += ".painting";
        if (fs::exists(tmp))
            throw std::runtime_error("Check unfinished save " + tmp.filename().string());
        // Verify the exact bytes that the cooker will decode. Rename on
        // the same volume only after the new tile has been closed.
        std::ofstream out(tmp, std::ios::binary);
        auto write = [](void* context, void* data, int length) {
            static_cast<std::ofstream*>(context)->write(static_cast<char*>(data), length);
        };
        try {
            if (!out ||
                !stbi_write_png_to_func(write, &out, side, side, 4, t.live.pixels.data(), side * 4))
                throw std::runtime_error("Cannot write " + path.filename().string());
            out.close();
            uint64_t hash;
            if (!out || decode(tmp, side, &hash) != t.live.pixels)
                throw std::runtime_error("Cannot verify " + path.filename().string());
            fs::rename(tmp, path);
            t.fingerprint = hash;
            t.saved = t.live.revision;
        } catch (...) {
            out.close();
            std::error_code ec;
            fs::remove(tmp, ec);
            throw;
        }
    }
    for (auto& t : tiles)
        t.savedStamp = t.live.stamp(ecotopes) ^ maskLayout(meta.resolution);
}

float Document::elevation(glm::vec2 p) const {
    const auto q =
        glm::clamp((p - origin()) * (hSide / meta.hTileSize) - 0.5f, 0.f, float(heightWidth - 1));
    const int x = int(q.x), z = int(q.y);
    const auto row = [&](int j) {
        const int a = j * heightWidth + x;
        return std::lerp(float(heights[a]), float(heights[a + int(x + 1 < heightWidth)]), q.x - x);
    };
    return meta.baseY + std::lerp(row(z), row(std::min(z + 1, heightWidth - 1)), q.y - z) *
                            (meta.range / 65535.f);
}

Pixel Document::texel(int x, int z) const {
    x = std::clamp(x, 0, blocks * side - 1);
    z = std::clamp(z, 0, blocks * side - 1);
    const auto& t = tiles[tile(x, z)].live;
    return ecotopes.Resolve(t.pixels[index(x, z)], t.mix(index(x, z)));
}

// A row edit invalidates only tiles referencing its ID. Undo/redo keeps
// the raw indices, so a restored tile resolves against the current table.
uint64_t Document::Tile::stamp(const EcotopeTable& table) const {
    uint64_t result = revision;
    for (uint32_t bits = used; bits; bits &= bits - 1) {
        const auto& r = table.rows[std::countr_zero(bits)];
        result = (result ^ uint64_t(1u + unsigned(r.heath) + 256u * r.wetland)) * 1099511628211ull;
    }
    return result;
}

EcotopeMix Document::painted(glm::vec2 p) const {
    const auto q = glm::ivec2(glm::clamp((p - origin()) / pitch(), 0.f, float(blocks * side - 1)));
    return tiles[tile(q.x, q.y)].live.mix(index(q.x, q.y));
}

Pixel Document::sample(glm::vec2 p) const {
    const auto q = (p - origin()) / pitch();
    return texel(int(q.x), int(q.y));
}

size_t Document::publish(std::vector<std::vector<uint8_t>>& masks,
                         const tour::worldchannels::ResolutionProfile& profile,
                         std::vector<uint64_t>& revisions,
                         std::vector<uint32_t>& changed,
                         PlacementPreview* placement) const {
    changed.clear();
    if (placement) {
        placement->changedStands.clear();
        placement->membershipChanged = false;
        if (!placement->collections || !placement->plan ||
            placement->collections->tiles.size() != tiles.size())
            placement = nullptr;
    }
    if (tiles.size() != masks.size() || !profile.Valid())
        return 0;
    const auto layout = maskLayout(profile);
    const auto bytes = profile.MaskBytes(side);
    // A freshly opened scene already contains the last saved masks. A
    // shared document can have older edits undone since the last save.
    if (revisions.size() != tiles.size()) {
        revisions.resize(tiles.size());
        for (size_t i = 0; i < tiles.size(); ++i)
            revisions[i] = tiles[i].savedStamp;
    }
    for (size_t i = 0; i < tiles.size(); ++i) {
        const auto& tile = tiles[i].live;
        const auto stamp = tile.stamp(ecotopes) ^ layout;
        if (revisions[i] == stamp && masks[i].size() == bytes)
            continue;
        changed.push_back(uint32_t(i));
    }
    if (changed.empty())
        return 0;
    // Each job owns a disjoint set of tiles. Only the editor thread
    // appends IDs to shared change lists, in stable tile order.
    struct Effects {
        bool membership{}, stands{};
    };
    std::vector<Effects> effects(changed.size());
    const auto parts = partCount(changed.size());
    runParts(parts, [&](size_t part) {
        for (size_t index = part; index < changed.size(); index += parts) {
            const auto i = changed[index];
            const auto& tile = tiles[i].live;
            const auto* rgba = reinterpret_cast<const uint8_t*>(tile.pixels.data());
            std::span<const uint8_t> pixels(rgba, tile.pixels.size() * sizeof(Pixel));
            // The renderer reads the same collection object during placement
            // harvest. All jobs join before this pre-frame publication point.
            if (placement) {
                auto& c = *placement->collections;
                auto& dst = c.tiles[i];
                const auto& plan = *placement->plan;
                const auto rows = terraincook::ContributingRows(pixels, tile.paint, ecotopes);
                if (dst.rows != rows) {
                    auto oldAssets = std::move(dst.assets);
                    plan.Rebuild(c, uint32_t(i), rows);
                    effects[index].membership = oldAssets != dst.assets;
                }
                if (plan.mixtures.active) {
                    std::vector<uint32_t> previous;
                    previous.swap(dst.stands);
                    plan.mixtures.Bake(dst, tile.paint);
                    effects[index].stands = previous != dst.stands;
                }
            }
            std::vector<uint8_t> resolved;
            if (!tile.paint.empty()) {
                resolved.assign(pixels.begin(), pixels.end());
                ecotopes.Apply(resolved, tile.paint);
                pixels = resolved;
            }
            masks[i] = terraincook::CookMasks(pixels, side, profile);
        }
    });
    for (size_t k = 0; k < changed.size(); ++k) {
        const auto i = changed[k];
        revisions[i] = tiles[i].live.stamp(ecotopes) ^ layout;
        if (placement) {
            placement->membershipChanged |= effects[k].membership;
            if (effects[k].stands)
                placement->changedStands.push_back(i);
        }
    }
    return changed.size();
}

size_t Document::dirtyCount() const {
    return std::count_if(tiles.begin(), tiles.end(), [](const Source& t) { return t.dirty(); });
}

void Document::exchange(Edit& change) {
    // Undo restores older tile revisions. The map cache needs an independent
    // monotonic change signal even when a gesture is cancelled.
    if (!change.empty())
        ++serial;
    for (auto& [id, buffer] : change)
        std::swap(tiles[id].live, buffer);
}

void Document::finish() {
    anchor.reset();
    if (pending.empty())
        return;
    future.clear();
    past.push_back(std::move(pending));
    pending.clear();
    // Retain at most 128 gestures and 128 MiB of old tiles, but never
    // discard part of a stroke, even if it alone exceeds the budget.
    size_t count = 0;
    for (const auto& edit : past)
        for (const auto& [id, t] : edit)
            count += t.paint.empty() ? 1 : 3;
    while (past.size() > 1 && (past.size() > 128 || count > 512)) {
        for (const auto& [id, t] : past.front())
            count -= t.paint.empty() ? 1 : 3;
        past.pop_front();
    }
}

void Document::cancel() {
    anchor.reset();
    exchange(pending);
    pending.clear();
}

void Document::undo() {
    finish();
    if (!past.empty()) {
        exchange(past.back());
        future.push_back(std::move(past.back()));
        past.pop_back();
    }
}

void Document::redo() {
    finish();
    if (!future.empty()) {
        exchange(future.back());
        past.push_back(std::move(future.back()));
        future.pop_back();
    }
}

void Document::stroke(glm::vec2 p, const Brush& b, const smvk::terrain::TerrainHField* surface) {
    // Keep a distance remainder across mouse events. Idle frames must not
    // accumulate opacity and a fast mouse must not skip the tile seam.
    const float step = std::max(pitch() * .5f, b.radius * std::clamp(b.spacing, .05f, .9f));
    if (!anchor) {
        if (!program.bind(b.channels, ecotopes, b.mode == Mode::Paint))
            return;
        dab(p, b, surface);
        toNext = step;
    } else {
        const auto d = p - *anchor;
        const float distance = glm::length(d);
        toNext = std::min(toNext, step);
        if (distance > 0) {
            Brush oriented = b;
            oriented.tip = b.tip.oriented(d.x, d.y);
            // Unprojecting a map contact can leave the line a few ULPs
            // short of a spacing boundary. Snap just that dab to the
            // contact so a drag and its world-space replay agree. Never
            // fill a partial interval merely because the pen lifted.
            const auto extent = glm::max(glm::abs(*anchor), glm::abs(p));
            const float scale = std::max({extent.x, extent.y, distance, step});
            const double tolerance =
                std::min(step * .001f, 4.f * std::numeric_limits<float>::epsilon() * scale);
            double offset = toNext;
            for (; offset < distance - tolerance; offset += step)
                dab(*anchor + float(offset / distance) * d, oriented, surface);
            if (offset <= distance + tolerance) {
                dab(p, oriented, surface);
                toNext = step;
            } else {
                toNext = float(offset - distance);
            }
        }
    }
    anchor = p;
}

void Document::dab(glm::vec2 center, const Brush& b, const smvk::terrain::TerrainHField* surface) {
    const tour::brush::TipSampler sampler(b.tip);
    const auto& c = program.properties;
    const float radius = std::max(pitch(), b.radius);
    const int last = blocks * side - 1;
    const auto box = [&](glm::vec2 p) {
        return glm::ivec2(glm::clamp((p - origin()) / pitch(), 0.f, float(last)));
    };
    const auto lo = box(center - radius), hi = box(center + radius);
    const auto sampleHeight = [&](glm::vec2 xz) {
        return surface ? smvk::terrain::SampleHeight(*surface, xz.x, xz.y) : elevation(xz);
    };
    const float h = surface ? surface->meta.hTileSize / surface->meta.hRes : meta.hTileSize / hSide;
    const float datum = b.tip.depth > 0 ? sampleHeight(center) : 0;
    const float rise = 2 * h * std::tan(glm::radians(std::min(b.slope, 89.99f)));
    struct Change {
        int x, z;
        Pixel value;
        EcotopeMix paint;
    };
    // One snapshot per gesture, but a fresh version for every dab. A fast
    // drag may touch the same tile in many successive rendered frames.
    const uint64_t revision = ++serial;
    auto put = [&](int x, int z, Pixel value, EcotopeMix paint) {
        const int id = tile(x, z);
        auto& t = tiles[id];
        if (t.live.revision != revision) {
            if (!pending.contains(id)) {
                pending.emplace(id, t.live);
                if (t.original.pixels.empty())
                    t.original = t.live;
            }
            t.live.revision = revision;
        }
        t.live.pixels[index(x, z)] = value;
        if (t.live.mix(index(x, z)) != paint) {
            t.live.paintRevision = revision;
            if (t.live.paint.empty())
                t.live.paint.resize(side * side);
            t.live.paint[index(x, z)] = paint;
            for (unsigned k = 0; k < 4; ++k)
                if (paint.weight[k])
                    t.live.used |= 1u << paint.index[k];
        }
    };
    // A project callback can have editor-thread affinity. Restrict
    // parallel evaluation to built-in blend/set or neighborhood reads.
    // Paged terrain can mutate its resident cache on a height query.
    const bool independent =
        (!surface || !surface->pages) &&
        (b.mode != Mode::Paint ||
         ((c.ecotope == 0 || c.ecotopeOp == "blend") && (c.density == 0 || c.densityOp == "set") &&
          (c.coverage == 0 || c.coverageOp == "set")));
    const int width = hi.x - lo.x + 1, rows = hi.y - lo.y + 1;
    const auto parts = independent ? partCount(std::max(1, width * rows / 8192)) : 1;
    std::array<std::vector<Change>, maxParts> changes;
    const bool buffered = parts > 1 || b.mode == Mode::Smooth;
    runParts(parts, [&](size_t part) {
        const int first = lo.y + int(rows * part / parts);
        const int end = lo.y + int(rows * (part + 1) / parts);
        auto& output = changes[part];
        if (buffered)
            output.reserve(size_t(end - first) * width);
        for (int z = first; z < end; ++z)
            for (int x = lo.x; x <= hi.x; ++x) {
                const auto& live = tiles[tile(x, z)].live;
                const auto pixel = live.pixels[index(x, z)];
                const auto paint = live.mix(index(x, z));
                auto result = paint;
                if (pixel.a < 128 && c.coverage == 0)
                    continue;
                const auto p = origin() + (glm::vec2(x, z) + 0.5f) * pitch();
                const float distance = glm::distance(p, center) / radius;
                if (distance >= 1.f)
                    continue;
                float mask = 1;
                if (b.filterHeight || b.tip.depth > 0) {
                    const float y = sampleHeight(p);
                    if (b.filterHeight && (y < b.low || y > b.high))
                        continue;
                    mask = sampler.depthMask(y - datum);
                }
                const auto local = (p - center) / radius;
                const float radial =
                    b.hardness >= 1 ? 0.f : (distance - b.hardness) / (1 - b.hardness);
                const float amount = glm::clamp(
                    b.flow * mask * sampler.influence(radial, local.x, local.y, p.x, p.y),
                    0.f,
                    1.f);
                if (amount <= 0)
                    continue;
                if (b.filterSlope && b.slope < 90) {
                    const float dx =
                        sampleHeight(p + glm::vec2(h, 0)) - sampleHeight(p - glm::vec2(h, 0));
                    const float dz =
                        sampleHeight(p + glm::vec2(0, h)) - sampleHeight(p - glm::vec2(0, h));
                    if (dx * dx + dz * dz > rise * rise)
                        continue;
                }
                glm::vec4 target = weights(pixel);
                if (b.mode == Mode::Paint) {
                    // Saturate before applying flow. An invalid custom result
                    // leaves that lane untouched, including under mixed presets.
                    auto apply = [](tour::brush::ScalarOperation op, float old, float value) {
                        const float result = op(old, value);
                        return std::isfinite(result) ? std::clamp(result, 0.f, 1.f) : old;
                    };
                    if (c.density > 0)
                        target.g = apply(program.density, target.g, c.densityTarget);
                    if (c.coverage > 0)
                        target.a = apply(program.coverage, target.a, c.coverageTarget);
                }
                EcotopeTable::Weights goal;
                if (b.mode == Mode::Restore) {
                    const auto& original = tiles[tile(x, z)].original;
                    if (original.pixels.empty())
                        continue;
                    target = weights(original.pixels[index(x, z)]);
                    goal.Add(original.mix(index(x, z)), 1.f);
                } else if (b.mode == Mode::Smooth) {
                    target = {};
                    int n = 0;
                    float coverage = 0;
                    for (int j = -1; j <= 1; ++j)
                        for (int i = -1; i <= 1; ++i) {
                            const int u = std::clamp(x + i, 0, last),
                                      v = std::clamp(z + j, 0, last);
                            const auto& neighbor = tiles[tile(u, v)].live;
                            const auto t = neighbor.pixels[index(u, v)];
                            coverage += t.a / 255.f;
                            if (t.a >= 128) {
                                goal.Add(neighbor.mix(index(u, v)), 1.f);
                                target += weights(t);
                                ++n;
                            }
                        }
                    target = n ? target / float(n) : weights(pixel);
                    target.a = coverage / 9.f;
                    if (n)
                        for (auto& weight : goal.w)
                            weight /= n;
                } else if (c.ecotope > 0) {
                    goal = program.destination(paint, ecotopes.rows.size());
                }
                const auto strength =
                    glm::vec4(c.ecotope, c.density, c.ecotope, c.coverage) * amount;
                auto mix = glm::mix(weights(pixel), target, strength);
                Pixel out = pixel;
                auto byte = [](float v) {
                    return uint8_t(std::lround(255 * glm::clamp(v, 0.f, 1.f)));
                };
                if (pixel.a >= 128) {
                    if (strength.r > 0) {
                        if (b.mode == Mode::Restore && strength.r == 1.f) {
                            // Source runs need not be sorted by weight. A full
                            // restore keeps the exact slot IDs and base bytes.
                            const auto& original = tiles[tile(x, z)].original;
                            result = original.mix(index(x, z));
                            out.r = original.pixels[index(x, z)].r;
                            out.b = original.pixels[index(x, z)].b;
                        } else {
                            for (auto& weight : goal.w)
                                weight *= strength.r;
                            goal.Add(paint, 1 - strength.r);
                            result = goal.Pack();
                            const float sum = std::max(1.f, mix.r + mix.b);
                            out.r = byte(mix.r / sum);
                            out.b = std::min(uint8_t(255 - out.r), byte(mix.b / sum));
                        }
                    }
                    if (strength.g > 0)
                        out.g = byte(mix.g);
                }
                if (strength.a > 0)
                    out.a = byte(mix.a);
                if (out != pixel || paint != result) {
                    if (buffered)
                        output.push_back({x, z, out, result});
                    else
                        put(x, z, out, result);
                }
            }
    });
    // Preserve row order, including for smooth across tile seams. Undo
    // snapshots and changes to the live document belong to the caller.
    for (size_t i = 0; i < parts; ++i)
        for (const auto& change : changes[i])
            put(change.x, change.z, change.value, change.paint);
}
} // namespace editor::ecotope
