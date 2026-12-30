// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_ecotope.h"
#include "../../tools/pak_cooker/ecotope_collections.h"
#include "../../tools/pak_cooker/terrain_channels.h"
#include "../../tools/pak_cooker/terrain_roads.h"
#include <Engine/App/world.h>
#include <Engine/Graph/world_effects.h>
#include <Engine/Utils/parallel.h>
#include <Engine/Utils/staged_output.h>

#include <algorithm>
#include <bit>
#include <bitset>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <stb_image.h>
#include <stb_image_write.h>
#include <stdexcept>
#include <thread>
#include <type_traits>

namespace editor::ecotope {
namespace fs = std::filesystem;
namespace {
using Pixel = Document::Pixel;
static_assert(sizeof(Pixel) == 4);
constexpr int hSide = smvk::terrain::kHeightTileRes;
constexpr int side = Document::side;
constexpr int maxMaskTilesPerAxis = SourceGrid::maxBlocks;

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

// Source saves span independent files. Hold each original until every replacement
// succeeds. This handles ordinary I/O failures, not process or power loss.
struct SourceChange {
    fs::path path, backup;
    std::unique_ptr<tour::io::StagedOutput> staged;
    bool ownsBackup = false;

    ~SourceChange() {
        if (ownsBackup) {
            std::error_code ec;
            fs::remove(backup, ec);
        }
    }

    tour::io::StagedOutput& begin(const fs::path& target) {
        path = target;
        auto pending = path;
        pending += ".painting";
        backup = pending;
        backup += ".bak";
        for (const auto& file : {pending, backup})
            if (fs::exists(file))
                throw std::runtime_error("Check unfinished save " + file.filename().string());
        staged = std::make_unique<tour::io::StagedOutput>(path);
        if (!staged->File())
            throw std::runtime_error("Cannot stage " + path.filename().string());
        return *staged;
    }

    void stageBytes(const fs::path& target, std::span<const uint8_t> data) {
        auto& out = begin(target);
        if (!out.Write(data.data(), data.size()) || !out.Close() || !matchesFile(out.Path(), data))
            throw std::runtime_error("Cannot verify " + path.filename().string());
    }

    void preserve() {
        // Prefer a cheap second name on the same volume. Neither operation
        // replaces an existing recovery file.
        std::error_code ec;
        fs::create_hard_link(path, backup, ec);
        if (ec && !fs::copy_file(path, backup, ec))
            throw std::runtime_error("Cannot back up " + path.filename().string());
        ownsBackup = true;
    }
};

// Readers on Windows can deny deletion briefly even after staging succeeded.
// Bound the wait across the whole save. Recheck the affected source after
// each wait so a concurrent edit still aborts the transaction.
template <class Unchanged>
void publishChanges(std::vector<SourceChange>& changes, Unchanged unchanged) {
#ifdef _WIN32
    int retries = 0;
#endif
    // Only ecotopes.bin may be brand new. Publish it last, so every earlier
    // change has an original to restore if this or any other rename fails.
    for (size_t i = 0; i < changes.size(); ++i) {
        auto& change = changes[i];
        if (!change.staged)
            continue;
        std::error_code ec;
        bool published = change.staged->Publish(change.ownsBackup, ec);
#ifdef _WIN32
        while (!published && change.ownsBackup && retries < 4 &&
               ec.category() == std::system_category() &&
               (ec.value() == 5 || ec.value() == 32)) { // ACCESS_DENIED / SHARING_VIOLATION
            std::this_thread::sleep_for(std::chrono::milliseconds(4 << retries++));
            if (!unchanged(i, change.path))
                break;
            published = change.staged->Publish(true, ec);
        }
#endif
        // The last preflight check can race a writer finishing inside the
        // rename. On hard-link volumes the backup still names that exact
        // file, including its late writes. Roll this install back too.
        if (published) {
            if (!change.ownsBackup || unchanged(i, change.backup))
                continue;
            ++i;
        }

        const fs::path* recovery = nullptr;
        while (i > 0) {
            auto& prev = changes[--i];
            if (!prev.staged)
                continue;
            prev.ownsBackup = false; // keep the backup for manual recovery on failure
            fs::rename(prev.backup, prev.path, ec);
            if (ec)
                recovery = &prev.backup;
        }
        if (recovery)
            throw std::runtime_error("Rollback failed. Restore remaining .painting.bak files in " +
                                     recovery->parent_path().string());
        throw std::runtime_error("Cannot replace " + change.path.filename().string());
    }
}

uint64_t fingerprint(const std::vector<uint8_t>& data) {
    uint64_t hash = 14695981039346656037ull;
    for (uint8_t b : data)
        hash = (hash ^ b) * 1099511628211ull;
    return hash;
}

std::vector<Pixel> decodeBytes(const fs::path& path, int size, const std::vector<uint8_t>& bytes) {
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
    std::vector<Pixel> out(size * size);
    std::memcpy(out.data(), image.get(), out.size() * sizeof(Pixel));
    return out;
}

std::vector<Pixel> decode(const fs::path& path, int size, uint64_t* hash = nullptr) {
    const auto bytes = readFile(path);
    auto result = decodeBytes(path, size, bytes);
    if (hash)
        *hash = fingerprint(bytes);
    return result;
}

glm::vec4 weights(Pixel p) {
    return glm::vec4(p) / 255.f;
}

uint8_t channelByte(float v) {
    // Match lround on nonnegative values, including just below a half.
    return uint8_t(double(255.f * glm::clamp(v, 0.f, 1.f)) + .5);
}

// Saturate before flow. An invalid custom result leaves this lane untouched.
float scalarTarget(tour::brush::ScalarOperation op, float old, float value) {
    const float result = op(old, value);
    return std::isfinite(result) ? std::clamp(result, 0.f, 1.f) : old;
}

// A wide pointwise pass reuses the same operator and target over thousands
// of byte samples. Only the flow varies per cell. Build these on the calling
// thread once, only for unlocked lanes of a parallel (pure) mask program.
struct ScalarLane {
    struct Range {
        float value, target;
    };
    std::array<Range, 256> entries{};
    ScalarLane(float weight, float target, tour::brush::ScalarOperation op) {
        if (weight > 0) {
            for (size_t i = 0; i < entries.size(); ++i) {
                const float old = float(i) / 255.f;
                entries[i] = {old, scalarTarget(op, old, target)};
            }
        }
    }
    uint8_t apply(uint8_t current, float amount) const {
        const auto [value, target] = entries[current];
        return channelByte(glm::mix(value, target, amount));
    }
};

void setFoundation(Pixel& pixel, glm::vec4 mix) {
    const float sum = std::max(1.f, mix.r + mix.b);
    pixel.r = channelByte(mix.r / sum);
    pixel.b = std::min(uint8_t(255 - pixel.r), channelByte(mix.b / sum));
}

float radialDistance(float distance, float hardness) {
    return hardness >= 1.f ? 0.f : (distance - hardness) / (1.f - hardness);
}

float tipAmount(const Brush& b,
                const tour::brush::TipSampler& sampler,
                float distance,
                glm::vec2 local,
                glm::vec2 p,
                float mask) {
    const float radial = radialDistance(distance, b.hardness);
    return glm::clamp(
        b.flow * mask * sampler.influence(radial, local.x, local.y, p.x, p.y), 0.f, 1.f);
}

// Only rows present in the brush or the current pixel can contribute.
// Accumulate duplicates before sorting, including repeated sampled IDs.
struct RowBlend {
    const EcotopeTable::Weights& target;
    uint32_t selected{};
    explicit RowBlend(const EcotopeTable::Weights& weights) : target(weights) {
        for (size_t i = 0; i < weights.w.size(); ++i)
            if (weights.w[i] > 0)
                selected |= 1u << i;
    }
    EcotopeMix apply(const EcotopeMix& prior, float amount) const {
        EcotopeTable::Weights goal;
        for (auto bits = selected; bits; bits &= bits - 1) {
            const auto id = std::countr_zero(bits);
            goal.w[id] = target.w[id] * amount;
        }
        auto candidates = selected;
        for (size_t i = 0; i < prior.weight.size(); ++i) {
            if (prior.weight[i]) {
                const auto id = prior.index[i];
                candidates |= 1u << id;
                goal.w[id] += prior.weight[i] * (1.f - amount);
            }
        }
        return goal.PackRows(candidates);
    }
};

// Keep the contact list on the stack. A stroke can span any number
// of batches. The distance budget below bounds the row buffers too.
constexpr size_t batchSize = 128;

// Equal byte counts need not have the same packing (e.g. swapping
// quarter-resolution density and full-resolution coverage). Include
// only the effective mask divisors in the preview revision.
uint32_t maskLayout(const tour::worldchannels::ResolutionProfile& profile) {
    using tour::worldchannels::Surface;
    return uint32_t(profile.Get(Surface::Ecotope)) |
           (uint32_t(profile.Get(Surface::Density)) << 8) |
           (uint32_t(profile.Get(Surface::Coverage)) << 16);
}

struct PlacementSource {
    terraincook::RoadLayers roads;
    std::string rules;
    std::vector<std::vector<uint8_t>> green;
    tour::worldchannels::EcotopeCollections collections;
    std::vector<EcotopeTable::Tile> paint;
    tour::worldchannels::EcotopePaint index;
    EcotopeTable table;
};

// Decode into disjoint slots of an unpublished source. Joining here also
// keeps every borrowed palette, path and output alive on a read failure.
// Height PNGs have 16 times the pixels per tile, so limit their scratch.
template <class Load> void loadGrid(unsigned width, unsigned limit, const Load& load) {
    const unsigned count = width * width;
    const auto parts = tour::parallel::partCount(std::min(count, limit));
    tour::parallel::runParts(parts, [&](size_t part) {
        for (size_t i = part; i < count; i += parts)
            load(unsigned(i), unsigned(i % width), unsigned(i / width));
    });
}
constexpr unsigned heightReaders = 4;
constexpr unsigned maskReaders = 8;

void loadTiles(const fs::path& directory,
               smvk::terrain::TerrainHField& field,
               std::vector<std::vector<uint8_t>>& masks,
               PlacementSource& source,
               bool preview,
               uint32_t editedWidth = 0) {
    namespace t = smvk::terrain;
    const auto text = readFile(directory / "terrain.meta");
    std::string err;
    auto& m = field.meta;
    if (!t::ParseTerrainMetaText({reinterpret_cast<const char*>(text.data()), text.size()}, m, err))
        throw std::runtime_error(err);
    const auto n = t::TilesPerAxis(m), blocks = t::BlocksPerAxis(m);
    if (blocks > maxMaskTilesPerAxis || n > SourceGrid::maxTiles ||
        !std::isfinite(m.baseY + m.range))
        throw std::runtime_error("Editor limit is 160 x 160 masks and 8 x 8 height tiles");
    // Authoring always uses the source grid. World/channel cook settings
    // must not reinterpret a saved .tour sculpt index on the next open.
    // If an existing sculpt was made on a reduced grid, keep that exact grid.
    if (preview) {
        auto& height = m.resolution.overrides[size_t(tour::worldchannels::Surface::Height)];
        using tour::worldchannels::Resolution;
        height = Resolution::Full;
        if (editedWidth) {
            if (editedWidth == n * hSide / 2)
                height = Resolution::Half;
            else if (editedWidth == n * hSide / 4)
                height = Resolution::Quarter;
            else if (editedWidth != n * hSide)
                throw std::runtime_error("Height edits do not match the terrain source grid");
        }
        m.hRes = m.resolution.HeightTexture().side;
    }
    auto& paint = source.paint;
    auto& table = source.table;
    paint.resize(blocks * blocks);
    auto data = std::make_shared<std::vector<uint8_t>>(EcotopeTable::Read(directory));
    if (!data->empty())
        table = EcotopeTable::Decode(
            *data, blocks, side, [&](unsigned i, auto t) { paint[i] = std::move(t); });
    source.roads = terraincook::RoadLayers::Read(directory, m, table.rows.size());
    source.roads.ApplyAll(paint, *data, blocks, table);
    if (preview && !data->empty())
        source.index.Load(*data, blocks, side, data);
    auto& tiles = source.collections.tiles;
    if (preview && fs::exists(directory / "ecotopes.placement")) {
        tiles.resize(blocks * blocks);
        const auto text = readFile(directory / "ecotopes.placement");
        source.rules.assign(text.begin(), text.end());
        if (source.rules.find("canopyEdgeMix") != std::string::npos)
            source.green.resize(tiles.size());
    }
    const auto read = [&](std::string name, int size, bool height, unsigned tileId = 0) {
        auto pixels = decode(directory / (name + ".png"), size);
        if (!height) {
            std::span<uint8_t> rgba{reinterpret_cast<uint8_t*>(pixels.data()),
                                    pixels.size() * sizeof(Pixel)};
            if (!tiles.empty())
                tiles[tileId].rows = terraincook::ContributingRows(rgba, paint[tileId], table);
            table.Apply(rgba, paint[tileId]);
            source.roads.ApplyDensity(tileId, rgba);
            if (!source.green.empty() && !paint[tileId].empty())
                source.green[tileId] = terraincook::CanopyMixtures::Green(rgba);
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
    loadGrid(n, heightReaders, [&](unsigned i, unsigned x, unsigned z) {
        field.tiles[i] = read(t::HTileName(x, z), hSide, true);
    });
    masks.resize(blocks * blocks);
    loadGrid(blocks, maskReaders, [&](unsigned i, unsigned x, unsigned z) {
        masks[i] = read(t::STileName(x, z), side, false, i);
    });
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
    const fs::path& contentDir,
    uint32_t editedWidth) {
    placementError.clear();
    PlacementSource data;
    loadTiles(directory, source.hfield, source.masks, data, true, editedWidth);
    if (!tour::terrain_surfaces::Read(directory, source.surfaceMaps))
        throw std::runtime_error("invalid terrain surfaces.bin");
    data.roads.Compose(source.surfaceMaps);
    source.ecotopes = std::move(data.table);
    source.ecotopePaint = std::move(data.index);
    source.ecotopeCollections.reset();
    if (data.collections.tiles.empty())
        return {};
    try {
        auto placement = std::make_shared<PlacementPreview>();
        placement->plan = std::make_shared<terraincook::PlacementPlan>();
        terraincook::BuildEcotopeCollections(data.collections,
                                             data.rules,
                                             source.hfield.meta,
                                             source.ecotopes.rows.size(),
                                             pages,
                                             data.paint,
                                             (contentDir / "").generic_string(),
                                             placement->plan.get(),
                                             data.green);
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
    grid = originalGrid();
    // Up to 6.25 GiB of RGBA before sharing identical ocean tiles. Bound eager loading
    // independently of the much larger paged runtime limit.
    if (blocks > maxMaskTilesPerAxis || n > int(SourceGrid::maxTiles) ||
        !std::isfinite(meta.baseY + meta.range))
        throw std::runtime_error("Editor limit is 160 x 160 masks and 8 x 8 height tiles");
    tiles.resize(blocks * blocks);
    // The paint stream owns paint/used, while mask workers write pixels and
    // fingerprint only. Join before computing revisions or applying roads.
    auto paintLoad = std::async(std::launch::async, [this] {
        savedEcotopeBytes = EcotopeTable::Read(root);
        savedPaintStamp = fingerprint(savedEcotopeBytes);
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
    });
    heights.resize(size_t(heightWidth) * heightWidth);
    heightStamps.resize(n * n);
    loadGrid(n, heightReaders, [&](unsigned tile, unsigned x, unsigned z) {
        const auto pixels =
            decode(root / (smvk::terrain::HTileName(x, z) + ".png"), hSide, &heightStamps[tile]);
        for (int j = 0; j < hSide; ++j)
            for (int i = 0; i < hSide; ++i) {
                const auto p = pixels[j * hSide + i];
                heights[(z * hSide + j) * heightWidth + x * hSide + i] = uint16_t(p.r * 256 + p.g);
            }
    });
    const auto first = mask(0);
    const auto oceanBytes = readFile(first);
    const auto ocean =
        std::make_shared<const std::vector<Pixel>>(decodeBytes(first, side, oceanBytes));
    tiles[0].fingerprint = fingerprint(oceanBytes);
    loadGrid(blocks, maskReaders, [&](unsigned i, unsigned, unsigned) {
        auto& t = tiles[i];
        if (i) {
            const auto file = mask(i);
            const auto bytes = readFile(file);
            // Compare exact compressed bytes. No hash collision can replace a land tile.
            if (bytes != oceanBytes) {
                t.fingerprint = fingerprint(bytes);
                auto decoded = decodeBytes(file, side, bytes);
                if (decoded != *ocean)
                    t.live.pixels = std::move(decoded);
            } else
                t.fingerprint = tiles[0].fingerprint;
        }
        if (t.live.pixels.empty())
            t.live.shared = ocean;
    });
    paintLoad.get();
    reloadRoads();
    serial = 0;
    savedTable = ecotopes;
    const auto layout = maskLayout(meta.resolution);
    for (auto& t : tiles)
        t.savedStamp = t.live.stamp(ecotopes, layout);
}

void Document::reloadRoads() {
    roads = std::make_shared<terraincook::RoadLayers>(
        terraincook::RoadLayers::Read(root, meta, ecotopes.rows.size()));
    for (unsigned i = 0; i < tiles.size(); ++i)
        if (roads->Has(i)) {
            auto& live = tiles[i].live;
            for (unsigned j = 0; j < side * side; ++j) {
                const auto m = roads->Paint(i, j, {});
                if (m.weight[0])
                    live.used |= 1u << m.index[0];
            }
        }
    ++serial;
}

GridCopy Document::snapshotGrid(std::span<const std::pair<uint32_t, uint16_t>> sculpt,
                                unsigned editWidth) const {
    if (drawing() || dirtyCount() || profileChanged())
        throw std::runtime_error("Save the world channel source before creating a copy");
    if (!grid.valid())
        throw std::runtime_error("Invalid target height grid");
    GridCopy copy;
    if (!sculpt.empty()) {
        if (editWidth != sourceWidth() && editWidth != sourceWidth() / 2 &&
            editWidth != sourceWidth() / 4)
            throw std::runtime_error("Height edits do not match the terrain source grid");
        copy.editStep = sourceWidth() / editWidth;
    }
    copy.root = root;
    copy.original = originalGrid();
    copy.target = grid;
    copy.sculpt.assign(sculpt.begin(), sculpt.end());
    copy.metaStamp = metaFingerprint;
    copy.paintStamp = savedPaintStamp;
    copy.heightStamps = heightStamps;
    for (const auto& tile : tiles)
        copy.maskStamps.push_back(tile.fingerprint);
    return copy;
}

namespace {
// Separable filters with integer weights. Derive indices on the whole
// field so bilinear taps on tile edges read the neighbouring source PNG.
// For reductions integrate the exact overlap with each source cell.
struct GridFilter {
    struct Tap {
        unsigned index, weight;
    };
    std::vector<Tap> taps;
    unsigned sum = 0;

    GridFilter(int64_t cell, int64_t from, int64_t to, Resample filter) {
        auto add = [&](int64_t i, int64_t weight) {
            if (weight) {
                taps.push_back({unsigned(std::clamp<int64_t>(i, 0, from - 1)), unsigned(weight)});
                sum += unsigned(weight);
            }
        };
        if (filter == Resample::Nearest) {
            add((2 * cell + 1) * from / (2 * to), 1);
        } else if (to >= from || filter == Resample::Bilinear) {
            const int64_t center = (2 * cell + 1) * from - to;
            const int64_t first = center < 0 ? -1 : center / (2 * to);
            const int64_t remainder = center - first * (2 * to);
            add(first, 2 * to - remainder);
            add(first + 1, remainder);
        } else {
            const int64_t lo = cell * from, hi = lo + from;
            for (int64_t i = lo / to; i * to < hi; ++i)
                add(i, std::min((i + 1) * to, hi) - std::max(i * to, lo));
        }
    }
};

void writeGridTile(const fs::path& path, int width, const std::vector<Pixel>& tile) {
    auto write = [](void* context, void* data, int n) {
        static_cast<std::ofstream*>(context)->write(static_cast<char*>(data), n);
    };
    std::ofstream out(path, std::ios::binary);
    const auto encoded =
        stbi_write_png_to_func(write, &out, width, width, 4, tile.data(), width * 4);
    out.close();
    if (!encoded || !out || decode(path, width) != tile)
        throw std::runtime_error("Cannot verify " + path.filename().string());
}

std::string resizeMeta(const std::vector<uint8_t>& bytes,
                       const SourceGrid& target,
                       smvk::terrain::TerrainMeta& m) {
    std::string input(bytes.begin(), bytes.end()), result, error;
    if (!smvk::terrain::ParseTerrainMetaText(input, m, error))
        throw std::runtime_error(error);
    const auto offset = (m.worldSize - target.metres) * .5f;
    const auto value = [&](std::string_view key) -> std::optional<float> {
        if (key == "worldSize")
            return target.metres;
        if (key == "originX")
            return m.originX + offset;
        if (key == "originZ")
            return m.originZ + offset;
        if (key == "hTileSize")
            return target.metres / target.tiles;
        if (key == "gBlock")
            return target.metres / target.blocks;
        return {};
    };
    for (size_t start = 0; start < input.size();) {
        auto end = input.find('\n', start);
        end = end == std::string::npos ? input.size() : end + 1;
        const auto line = std::string_view(input).substr(start, end - start);
        auto key = line.substr(0, line.find('='));
        const auto first = key.find_first_not_of(" \t");
        if (first != std::string_view::npos)
            key = key.substr(first, key.find_last_not_of(" \t") - first + 1);
        if (auto v = value(key)) {
            char text[48]{};
            const auto size = std::to_chars(text, text + sizeof(text), *v);
            if (size.ec != std::errc{})
                throw std::runtime_error("Invalid grid dimensions");
            result += key;
            result += '=';
            result.append(text, size.ptr);
            if (line.ends_with("\r\n"))
                result += "\r\n";
            else if (line.ends_with("\n"))
                result += '\n';
        } else
            result += line;
        start = end;
    }
    smvk::terrain::TerrainMeta check;
    if (!smvk::terrain::ParseTerrainMetaText(result, check, error) ||
        smvk::terrain::TilesPerAxis(check) != target.tiles ||
        smvk::terrain::BlocksPerAxis(check) != target.blocks || check.worldSize != target.metres)
        throw std::runtime_error("Invalid output terrain metadata: " + error);
    return result;
}

// Palette IDs are categorical. Remap complete four-way mixes by source
// texel, never average IDs. Decode only the runs that touch this output.
void resizePaint(const std::vector<uint8_t>& bytes,
                 unsigned from,
                 unsigned to,
                 const fs::path& output) {
    if (bytes.empty())
        return;
    EcotopeTable::RunIndex index;
    const auto table = EcotopeTable::Decode(bytes, from, side, &index);
    const auto nearest = [&](unsigned x) { return (2 * x + 1) * from / (2 * to); };
    auto data = table.Encode(to, side, [&](unsigned id) {
        EcotopeTable::Tile result;
        const unsigned x0 = id % to * side, z0 = id / to * side;
        // A tile is scanned in row order within each source tile. Every
        // source run is visited at most once per overlapping output tile.
        for (unsigned tz = nearest(z0) / side; tz <= nearest(z0 + side - 1) / side; ++tz)
            for (unsigned tx = nearest(x0) / side; tx <= nearest(x0 + side - 1) / side; ++tx) {
                auto runs = index[tz * from + tx];
                if (runs.empty())
                    continue;
                if (result.empty())
                    result.resize(side * side);
                unsigned end = 0;
                EcotopeMix mix{};
                for (unsigned z = 0; z < side; ++z) {
                    unsigned v = nearest(z0 + z);
                    if (v / side != tz)
                        continue;
                    // Repeated rows on enlargement must not rewind the run cursor.
                    if (z && nearest(z0 + z - 1) == v) {
                        for (unsigned x = 0; x < side; ++x)
                            if (nearest(x0 + x) / side == tx)
                                result[z * side + x] = result[(z - 1) * side + x];
                        continue;
                    }
                    for (unsigned x = 0; x < side; ++x) {
                        const unsigned u = nearest(x0 + x);
                        if (u / side != tx)
                            continue;
                        const unsigned pos = (v % side) * side + (u % side);
                        while (pos >= end) {
                            if (runs.size() < 12)
                                throw std::runtime_error("Truncated ecotope run");
                            end += unsigned(runs[0]) | (unsigned(runs[1]) << 8) |
                                   (unsigned(runs[2]) << 16) | (unsigned(runs[3]) << 24);
                            std::copy_n(runs.begin() + 4, 4, mix.index.begin());
                            std::copy_n(runs.begin() + 8, 4, mix.weight.begin());
                            runs = runs.subspan(12);
                        }
                        result[z * side + x] = mix;
                    }
                }
            }
        return result;
    });
    if (data.size() > size_t(2) * 1024 * 1024 * 1024)
        throw std::runtime_error("Resized ecotope paint exceeds the editor file limit");
    std::ofstream out(output / EcotopeTable::File, std::ios::binary);
    out.write(reinterpret_cast<const char*>(data.data()), data.size());
    out.close();
    if (!out || !matchesFile(output / EcotopeTable::File, data))
        throw std::runtime_error("Could not verify resized ecotope paint");
}
} // namespace

void GridCopy::write(const fs::path& output) const {
    namespace t = smvk::terrain;
    if (!original.valid() || !target.valid() || (editStep != 1 && editStep != 2 && editStep != 4) ||
        heightStamps.size() != original.tiles * original.tiles)
        throw std::runtime_error("Invalid height grid");
    // Reserve a new staging directory. Never replace a source file.
    if (!fs::create_directory(output))
        throw std::runtime_error("The grid output folder already exists");
    const auto sourceFile = [&](const fs::path& name) {
        const auto path = root / name;
        if (!fs::is_regular_file(fs::symlink_status(path)))
            throw std::runtime_error("Expected a regular terrain file: " + name.string());
        return path;
    };
    const auto text = readFile(sourceFile("terrain.meta"));
    if (fingerprint(text) != metaStamp)
        throw std::runtime_error("The terrain settings changed outside the editor");
    t::TerrainMeta meta;
    const auto updated = resizeMeta(text, target, meta);
    const auto blocks = t::BlocksPerAxis(meta);
    if (t::TilesPerAxis(meta) != original.tiles || blocks != original.blocks ||
        meta.worldSize != original.metres || maskStamps.size() != size_t(blocks) * blocks)
        throw std::runtime_error("The source grid changed");
    if (target.tiles == original.tiles && editStep == 1 && sculpt.empty()) {
        // Keep the exact PNG and metadata bytes against which an external
        // terrain edit was reviewed. No resampling buffers on this path.
        loadGrid(original.tiles, heightReaders, [&](unsigned i, unsigned x, unsigned z) {
            const auto name = t::HTileName(x, z) + ".png";
            fs::copy_file(sourceFile(name), output / name);
            if (fingerprint(readFile(output / name)) != heightStamps[i])
                throw std::runtime_error("A height tile changed outside the editor");
        });
    } else {
        const unsigned from = original.width() / editStep, to = target.width(),
                       sideIn = hSide / editStep;
        std::vector<Pixel> samples(size_t(from) * from);
        loadGrid(original.tiles, heightReaders, [&](unsigned i, unsigned tx, unsigned tz) {
            uint64_t stamp;
            auto pixels = decode(sourceFile(t::HTileName(tx, tz) + ".png"), hSide, &stamp);
            if (stamp != heightStamps[i])
                throw std::runtime_error("A height tile changed outside the editor");
            if (editStep > 1) {
                // Reconstruct exactly the grid the older scene was sculpted on
                // before applying overrides. A new cook preset must not affect it.
                tour::worldchannels::ResolutionProfile reduced;
                reduced.world = tour::worldchannels::Resolution(editStep);
                const auto bytes =
                    terraincook::CookHeights({reinterpret_cast<const uint8_t*>(pixels.data()),
                                              pixels.size() * sizeof(Pixel)},
                                             hSide,
                                             reduced);
                std::memcpy(pixels.data(), bytes.data(), bytes.size());
            }
            for (unsigned z = 0; z < sideIn; ++z)
                std::copy_n(
                    &pixels[z * sideIn], sideIn, &samples[(tz * sideIn + z) * from + tx * sideIn]);
        });
        for (const auto& [index, value] : sculpt) {
            auto& sample = samples.at(index);
            sample.r = uint8_t(value >> 8);
            sample.g = uint8_t(value);
        }
        const auto nearest = [from, to](unsigned i) { return (2 * i + 1) * from / (2 * to); };
        std::vector<GridFilter> axis;
        axis.reserve(to);
        for (unsigned i = 0; i < to; ++i)
            axis.emplace_back(i, from, to, target.filter);
        loadGrid(target.tiles, heightReaders, [&](unsigned, unsigned tx, unsigned tz) {
            std::vector<Pixel> tile(size_t(hSide) * hSide);
            for (int z = 0; z < hSide; ++z) {
                const auto& row = axis[tz * hSide + z];
                for (int x = 0; x < hSide; ++x) {
                    const auto& col = axis[tx * hSide + x];
                    uint64_t total = 0;
                    for (unsigned j = 0; j < row.taps.size(); ++j) {
                        const auto [v, wz] = row.taps[j];
                        for (unsigned k = 0; k < col.taps.size(); ++k) {
                            const auto [u, wx] = col.taps[k];
                            const auto p = samples[v * from + u];
                            total += uint64_t(p.r * 256u + p.g) * wz * wx;
                        }
                    }
                    const auto area = col.sum * row.sum;
                    const auto height = (total + area / 2) / area;
                    // Keep the reserved B/A lanes from the nearest source sample.
                    const auto p =
                        samples[nearest(tz * hSide + z) * from + nearest(tx * hSide + x)];
                    tile[z * hSide + x] = Pixel(uint8_t(height >> 8), uint8_t(height), p.b, p.a);
                }
            }
            const auto path = output / (t::HTileName(tx, tz) + ".png");
            writeGridTile(path, hSide, tile);
        });
    }
    const auto paintBytes = EcotopeTable::Read(root);
    if (fingerprint(paintBytes) != paintStamp)
        throw std::runtime_error("The ecotope table changed outside the editor");
    if (blocks == target.blocks) {
        loadGrid(blocks, maskReaders, [&](unsigned i, unsigned x, unsigned z) {
            const auto file = t::STileName(x, z) + ".png";
            fs::copy_file(sourceFile(file), output / file);
            if (fingerprint(readFile(output / file)) != maskStamps[i])
                throw std::runtime_error("A mask changed outside the editor");
        });
        if (!paintBytes.empty()) {
            fs::copy_file(sourceFile(EcotopeTable::File), output / EcotopeTable::File);
            if (!matchesFile(output / EcotopeTable::File, paintBytes))
                throw std::runtime_error("The ecotope table changed outside the editor");
        }
    } else {
        const auto first = sourceFile(t::STileName(0, 0) + ".png");
        const auto commonBytes = readFile(first);
        const auto common = decodeBytes(first, side, commonBytes);
        std::vector<std::vector<Pixel>> unique(size_t(blocks) * blocks);
        std::vector<const Pixel*> planes(unique.size(), common.data());
        loadGrid(blocks, maskReaders, [&](unsigned i, unsigned x, unsigned z) {
            const auto file = sourceFile(t::STileName(x, z) + ".png");
            auto bytes = readFile(file);
            if (fingerprint(bytes) != maskStamps[i])
                throw std::runtime_error("A mask changed outside the editor");
            if (bytes != commonBytes) {
                unique[i] = decodeBytes(file, side, bytes);
                planes[i] = unique[i].data();
            }
        });
        std::vector<GridFilter> axis;
        axis.reserve(target.maskWidth());
        for (unsigned x = 0; x < target.maskWidth(); ++x)
            axis.emplace_back(x, blocks * side, target.maskWidth(), target.filter);
        loadGrid(target.blocks, maskReaders, [&](unsigned, unsigned tx, unsigned tz) {
            std::vector<Pixel> tile(size_t(side) * side);
            for (unsigned z = 0; z < side; ++z) {
                const auto& row = axis[tz * side + z];
                for (unsigned x = 0; x < side; ++x) {
                    const auto& col = axis[tx * side + x];
                    const uint64_t area = uint64_t(row.sum) * col.sum;
                    std::array<uint64_t, 4> sum{};
                    for (const auto [v, wz] : row.taps)
                        for (const auto [u, wx] : col.taps) {
                            const auto p =
                                planes[v / side * blocks + u / side][v % side * side + u % side];
                            for (unsigned c = 0; c < 4; ++c)
                                sum[c] += uint64_t(p[c]) * wz * wx;
                        }
                    for (unsigned c = 0; c < 4; ++c)
                        tile[z * side + x][c] = uint8_t((sum[c] + area / 2) / area);
                }
            }
            writeGridTile(output / (t::STileName(tx, tz) + ".png"), side, tile);
        });
        resizePaint(paintBytes, blocks, target.blocks, output);
    }
    // These are the terrain cook inputs. The graphs referenced by
    // world.effects keep their registry IDs and are shared with the source.
    for (const auto* name : {"ecotopes.placement",
                             "spline.placement",
                             terraincook::RoadLayers::File,
                             "world.effects",
                             "surfaces.bin",
                             "rivers.bin"}) {
        if (fs::exists(root / name))
            fs::copy_file(sourceFile(name), output / name);
    }
    if (fs::exists(output / terraincook::RoadLayers::File)) {
        const auto layers = terraincook::RoadLayers::Read(
            root, meta, EcotopeTable::DecodeRows(paintBytes, blocks, side).rows.size());
        for (const auto& shape : layers.Shapes())
            fs::copy_file(sourceFile(shape), output / shape, fs::copy_options::skip_existing);
    }
    std::ofstream out(output / "terrain.meta", std::ios::binary);
    if (target.tiles == original.tiles && target.blocks == original.blocks &&
        target.metres == original.metres)
        out.write(reinterpret_cast<const char*>(text.data()), std::streamsize(text.size()));
    else
        out.write(updated.data(), std::streamsize(updated.size()));
    out.close();
    if (!out)
        throw std::runtime_error("Cannot write terrain metadata");
}

void Document::save() {
    endPaletteEdit();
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
            dirty.push_back(i);
        }
    }
    if (!ecotopes.Valid())
        throw std::runtime_error("Invalid ecotope palette");
    std::vector<SourceChange> changes(dirty.size() + 2);
    auto nextMeta = meta;
    auto nextMetaFingerprint = metaFingerprint;
    const bool saveMeta = resolution != meta.resolution || palette != meta.palette;
    if (saveMeta) {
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
        std::string err;
        if (!smvk::terrain::ParseTerrainMetaText(updated, nextMeta, err) ||
            nextMeta.resolution != resolution || nextMeta.palette != palette)
            throw std::runtime_error("Invalid terrain metadata: " + err);
        const std::vector<uint8_t> bytes(updated.begin(), updated.end());
        changes.front().stageBytes(source, bytes);
        nextMetaFingerprint = fingerprint(bytes);
    }

    // Workers own disjoint staging slots. No worker changes document state.
    std::vector<uint64_t> hashes(dirty.size());
    const auto parts = tour::parallel::partCount(dirty.size());
    tour::parallel::runParts(parts, [&](size_t part) {
        for (size_t k = part; k < dirty.size(); k += parts) {
            const auto path = mask(dirty[k]);
            const auto& t = tiles[dirty[k]];
            // Palette-only strokes leave the independent density/coverage PNG intact.
            if (decode(path, side) == t.live.plane())
                continue;
            auto& out = changes[k + 1].begin(path);
            auto write = [](void* context, void* data, int length) {
                static_cast<tour::io::StagedOutput*>(context)->Write(data, size_t(length));
            };
            if (!stbi_write_png_to_func(
                    write, &out, side, side, 4, t.live.plane().data(), side * 4) ||
                !out.Close() || decode(out.Path(), side, &hashes[k]) != t.live.plane())
                throw std::runtime_error("Cannot verify " + path.filename().string());
        }
    });

    const auto table = root / EcotopeTable::File;
    std::vector<uint8_t> data;
    EcotopeTable nextTable;
    if (savePaint) {
        nextTable = ecotopes;
        data = ecotopes.Encode(
            blocks,
            side,
            [&](unsigned i) -> const auto& { return tiles[i].live.paint; },
            savedEcotopeBytes,
            paintEdits);
        changes.back().stageBytes(table, data);
    }
    // Check source conflicts again after the slow encoding work. All backups
    // and new bytes must exist before the first replacement is published.
    if (saveMeta)
        changes.front().preserve();
    if (savePaint && !savedEcotopeBytes.empty())
        changes.back().preserve();
    tour::parallel::runParts(parts, [&](size_t part) {
        for (size_t k = part; k < dirty.size(); k += parts) {
            auto& file = changes[k + 1];
            if (file.staged)
                file.preserve();
            const auto path = mask(dirty[k]);
            if (fingerprint(readFile(path)) != tiles[dirty[k]].fingerprint)
                throw std::runtime_error("Modified outside the editor: " +
                                         path.filename().string());
        }
    });
    if (!matchesFile(source, text))
        throw std::runtime_error("Modified outside the editor: terrain.meta");
    if (!matchesFile(table, savedEcotopeBytes))
        throw std::runtime_error("Modified outside the editor: ecotopes.bin");
    publishChanges(changes, [&](size_t i, const fs::path& path) noexcept {
        try {
            if (i == 0)
                return matchesFile(path, text);
            if (i == changes.size() - 1)
                return matchesFile(path, savedEcotopeBytes);
            return fingerprint(readFile(path)) == tiles[dirty[i - 1]].fingerprint;
        } catch (...) {
            // An inaccessible source must still roll back prior renames.
            return false;
        }
    });

    if (saveMeta) {
        meta = std::move(nextMeta);
        metaFingerprint = nextMetaFingerprint;
    }
    if (savePaint) {
        savedEcotopeBytes = std::move(data);
        savedPaintStamp = fingerprint(savedEcotopeBytes);
        savedTable = std::move(nextTable);
    }
    for (size_t k = 0; k < dirty.size(); ++k) {
        auto& t = tiles[dirty[k]];
        if (changes[k + 1].staged)
            t.fingerprint = hashes[k];
        t.saved = t.live.revision;
        t.savedPaint = t.live.paintRevision;
    }
    for (auto& t : tiles)
        t.savedStamp = t.live.stamp(ecotopes, maskLayout(meta.resolution));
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
    const int id = tile(x, z), i = index(x, z);
    const auto& t = tiles[id].live;
    auto p = t.plane()[i];
    auto m = t.mix(i);
    if (roads && roads->Has(id)) {
        m = roads->Paint(id, i, m);
        p.g = roads->Density(id, i, p.g);
    }
    return ecotopes.Resolve(p, m);
}

// A row edit invalidates only tiles referencing its ID. Undo/redo keeps
// the raw indices, so a restored tile resolves against the current table.
MaskRevision Document::Tile::stamp(const EcotopeTable& table, uint32_t layout) const {
    MaskRevision result{revision, layout, used};
    for (uint32_t bits = used; bits; bits &= bits - 1) {
        const auto row = std::countr_zero(bits);
        const auto& r = table.rows[row];
        result.rows[row] = uint16_t(r.heath | (unsigned(r.wetland) << 8));
    }
    return result;
}

EcotopeMix Document::painted(glm::vec2 p) const {
    const auto q = glm::ivec2(glm::clamp((p - origin()) / pitch(), 0.f, float(blocks * side - 1)));
    const int id = tile(q.x, q.y), i = index(q.x, q.y);
    const auto m = tiles[id].live.mix(i);
    return roads ? roads->Paint(id, i, m) : m;
}

Pixel Document::sample(glm::vec2 p) const {
    const auto q = (p - origin()) / pitch();
    return texel(int(q.x), int(q.y));
}

size_t Document::publish(std::vector<std::vector<uint8_t>>& masks,
                         const tour::worldchannels::ResolutionProfile& profile,
                         std::vector<MaskRevision>& revisions,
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
        const auto stamp = tile.stamp(ecotopes, layout);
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
    const auto parts = tour::parallel::partCount(changed.size());
    tour::parallel::runParts(parts, [&](size_t part) {
        for (size_t index = part; index < changed.size(); index += parts) {
            const auto i = changed[index];
            const auto& tile = tiles[i].live;
            const auto* rgba = reinterpret_cast<const uint8_t*>(tile.plane().data());
            std::span<const uint8_t> pixels(rgba, tile.plane().size() * sizeof(Pixel));
            const auto original = pixels;
            std::vector<uint8_t> resolved;
            EcotopeTable::Tile roadPaint;
            const bool road = roads && roads->Has(uint32_t(i));
            if (road) {
                roadPaint = tile.paint;
                roads->Apply(uint32_t(i), roadPaint);
            }
            const auto& paint = road ? roadPaint : tile.paint;
            if (!paint.empty()) {
                resolved.assign(pixels.begin(), pixels.end());
                ecotopes.Apply(resolved, paint);
                if (road)
                    roads->ApplyDensity(uint32_t(i), resolved);
                pixels = resolved;
            }
            // The renderer reads the same collection object during placement
            // harvest. All jobs join before this pre-frame publication point.
            if (placement) {
                auto& c = *placement->collections;
                auto& dst = c.tiles[i];
                const auto& plan = *placement->plan;
                const auto rows = terraincook::ContributingRows(original, paint, ecotopes);
                if (dst.rows != rows) {
                    auto oldAssets = std::move(dst.assets);
                    plan.Rebuild(c, uint32_t(i), rows);
                    effects[index].membership = oldAssets != dst.assets;
                }
                if (plan.mixtures.active) {
                    std::vector<uint32_t> previous;
                    previous.swap(dst.stands);
                    std::vector<uint8_t> green;
                    if (plan.mixtures.edgeRows && !paint.empty())
                        green = terraincook::CanopyMixtures::Green(pixels);
                    plan.mixtures.Bake(dst, paint, green);
                    effects[index].stands = previous != dst.stands;
                }
            }
            masks[i] = terraincook::CookMasks(pixels, side, profile);
        }
    });
    for (size_t k = 0; k < changed.size(); ++k) {
        const auto i = changed[k];
        revisions[i] = tiles[i].live.stamp(ecotopes, layout);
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

// A block contains 32 short rows in the source tile. Copy only on
// first write, even when a drag crosses itself or changes brush mode.
template <class T> void Document::Blocks<T>::capture(const std::vector<T>& live, uint64_t mask) {
    for (mask &= ~occupied; mask; mask &= mask - 1) {
        const int slot = std::countr_zero(mask);
        auto& dst = data[slot];
        if (live.empty())
            dst = std::make_unique<Block>();
        else {
            dst = std::make_unique_for_overwrite<Block>();
            const int base = (slot / across * side + slot % across) * blockSide;
            for (int z = 0; z < blockSide; ++z)
                std::copy_n(live.data() + base + z * side, blockSide, dst->data() + z * blockSide);
        }
        occupied |= uint64_t{1} << slot;
    }
}

template <class T> void Document::Blocks<T>::retain(uint64_t mask) {
    for (auto release = occupied & ~mask; release; release &= release - 1)
        data[std::countr_zero(release)].reset();
    occupied &= mask;
}

template <class T> void Document::Blocks<T>::exchange(std::vector<T>& live) {
    for (auto mask = occupied; mask; mask &= mask - 1) {
        const int slot = std::countr_zero(mask);
        const int base = (slot / across * side + slot % across) * blockSide;
        for (int z = 0; z < blockSide; ++z) {
            auto* row = data[slot]->data() + z * blockSide;
            auto* target = live.data() + base + z * side;
            // Keep each fixed-width swap a row copy even for packed vector types.
            static_assert(std::is_trivially_copyable_v<T>);
            std::byte scratch[sizeof(T) * blockSide];
            std::memcpy(scratch, row, sizeof scratch);
            std::memcpy(row, target, sizeof scratch);
            std::memcpy(target, scratch, sizeof scratch);
        }
    }
}

void Document::Source::remember(uint64_t pixels, uint64_t paint) {
    if (!original)
        original = std::make_unique<Snapshot>();
    original->pixels.capture(live.pixels, pixels);
    original->paint.capture(live.paint, paint);
}

void Document::exchange(Edit& change) {
    // Undo restores older tile revisions. The map cache needs an independent
    // monotonic change signal even when a gesture is cancelled.
    if (!change.empty())
        ++serial;
    for (auto& [id, patch] : change) {
        auto& source = tiles[id];
        auto& live = source.live;
        // A redo after returning to the imported version needs the
        // original values again, including blocks first edited later.
        const bool redo = patch.revision > live.revision;
        if (redo)
            source.remember(patch.pixels.occupied, patch.paint.occupied);
        const bool hadPaint = !live.paint.empty();
        if (!hadPaint && patch.paint.occupied)
            live.paint.resize(side * side);
        patch.pixels.exchange(live.pixels);
        patch.paint.exchange(live.paint);
        if (!patch.hadPaint)
            EcotopeTable::Tile{}.swap(live.paint);
        patch.hadPaint = hadPaint;
        std::swap(live.used, patch.used);
        std::swap(live.revision, patch.revision);
        std::swap(live.paintRevision, patch.paintRevision);
        if (!redo) {
            if (!(patch.priorPixels | patch.priorPaint))
                source.original.reset();
            else {
                source.original->pixels.retain(patch.priorPixels);
                source.original->paint.retain(patch.priorPaint);
            }
        }
    }
}

size_t Document::editBytes(const Edit& change) {
    size_t bytes = 0;
    for (const auto& [id, patch] : change)
        bytes += patch.bytes();
    return bytes;
}

Document::History Document::history() const {
    History result{past.size(), future.size()};
    result.undoBytes = pastBytes;
    for (const auto& gesture : future)
        result.redoBytes += gesture.bytes;
    for (const auto& tile : tiles)
        if (tile.original)
            result.restoreBytes += sizeof(Snapshot) + tile.original->blockBytes();
    return result;
}

void Document::finish() {
    anchor.reset();
    finishedTiles = pending.size();
    if (pending.empty())
        return;
    const size_t bytes = editBytes(pending);
    push({std::move(pending), bytes, {}});
    pending.clear();
}

bool Document::setPalette(EcotopeTable rows,
                          tour::worldchannels::WorldPalette colors,
                          unsigned mergeKey) {
    if (drawing() || rows.rows.size() < ecotopes.rows.size() || !rows.Valid() || !colors.Valid())
        return false;
    if (rows == ecotopes && colors == palette)
        return true;
    if (!mergeKey || merging != mergeKey || past.empty() || !past.back().palette) {
        auto state = std::make_unique<PaletteEdit>(PaletteEdit{ecotopes, palette});
        push({{},
              sizeof(PaletteEdit) +
                  state->rows.rows.capacity() * sizeof(tour::worldchannels::EcotopeRow),
              std::move(state)});
        merging = mergeKey;
    }
    ecotopes = std::move(rows);
    palette = colors;
    ++serial;
    return true;
}

void Document::exchange(Gesture& gesture) {
    merging = 0;
    if (auto* values = gesture.palette.get()) {
        std::swap(ecotopes, values->rows);
        std::swap(palette, values->colors);
        ++serial;
    } else {
        exchange(gesture.edit);
    }
}

void Document::push(Gesture gesture) {
    merging = 0;
    future.clear();
    pastBytes += gesture.bytes;
    past.push_back(std::move(gesture));
    // Budget either direction of a swap equally. Even one enormous
    // gesture must be undoable in full.
    while (past.size() > 1 && (past.size() > History::maxGestures || pastBytes > History::budget)) {
        pastBytes -= past.front().bytes;
        past.pop_front();
    }
}

void Document::cancel() {
    anchor.reset();
    finishedTiles = 0;
    exchange(pending);
    pending.clear();
}

void Document::undo() {
    finish();
    if (!past.empty()) {
        exchange(past.back());
        pastBytes -= past.back().bytes;
        future.push_back(std::move(past.back()));
        past.pop_back();
    }
}

void Document::redo() {
    finish();
    if (!future.empty()) {
        exchange(future.back());
        pastBytes += future.back().bytes;
        past.push_back(std::move(future.back()));
        future.pop_back();
    }
}

void Document::stroke(glm::vec2 p, const Brush& b, const smvk::terrain::TerrainHField* surface) {
    strokePath(std::span(&p, 1), b, surface);
}

void Document::strokePath(std::span<const glm::vec2> points,
                          const Brush& b,
                          const smvk::terrain::TerrainHField* surface) {
    if (points.empty())
        return;
    if (!anchor && !program.bind(b.channels, ecotopes, b.mode == Mode::Paint))
        return;
    // Keep a distance remainder across mouse events. Idle frames must not
    // accumulate opacity and a fast mouse must not skip the tile seam.
    const float step = std::max(pitch() * .5f, b.radius * std::clamp(b.spacing, .05f, .9f));
    // Pointwise operations that allow reordering between cells can share
    // a row pass. Each cell still sees every contact, in order. Never batch
    // neighbor reads, terrain filters or thread-affine project callbacks.
    const bool batch = b.mode == Mode::Paint && !b.filterHeight && !b.filterSlope &&
                       b.tip.depth == 0 && b.radius >= 24.f * pitch() &&
                       program.evaluation == tour::brush::Evaluation::Parallel;
    Brush oriented = b;
    std::array<glm::vec2, batchSize> contacts;
    // Dense paths reuse most of the same rows. Coalesce them, but
    // limit the swept distance to four mask tiles per batch so sparse
    // drags cannot allocate a world-sized scratch rectangle.
    const size_t limit = std::min(batchSize, 1 + size_t(4.f * side * pitch() / step));
    size_t n = 0;
    auto flush = [&] {
        if (n)
            paintRun(std::span(contacts).first(n), oriented);
        n = 0;
    };
    auto emit = [&](glm::vec2 center) {
        if (!batch) {
            dab(center, oriented, surface);
            return;
        }
        contacts[n++] = center;
        if (n == limit)
            flush();
    };
    for (const auto p : points) {
        if (!anchor) {
            direction = {};
            emit(p);
            toNext = step;
            anchor = p;
            continue;
        }
        const auto d = p - *anchor;
        const float distance = glm::length(d);
        toNext = std::min(toNext, step);
        if (distance > 0) {
            direction = d;
            // Only local patterns rotate. A circular tip or world texture
            // can cross a turn in the same row pass without cutting corners.
            if (b.tip.follow && (b.tip.alpha || b.tip.stencil != tour::brush::Stencil::None)) {
                const auto next = b.tip.oriented(d.x, d.y);
                if (next.angle != oriented.tip.angle) {
                    flush();
                    oriented.tip = next;
                }
            }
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
                emit(*anchor + float(offset / distance) * d);
            if (offset <= distance + tolerance) {
                emit(p);
                toNext = step;
            } else {
                toNext = float(offset - distance);
            }
        }
        anchor = p;
    }
    flush();
}

Document::Tile& Document::editTile(int id, uint64_t revision, uint64_t pixels, uint64_t paint) {
    auto& source = tiles[id];
    auto& t = source.live;
    t.writable();
    auto& patch = pending.try_emplace(id, t, source.original.get()).first->second;
    pixels &= ~patch.pixels.occupied;
    paint &= ~patch.paint.occupied;
    if (pixels || paint) {
        source.remember(pixels, paint);
        patch.pixels.capture(t.pixels, pixels);
        patch.paint.capture(t.paint, paint);
    }
    t.revision = revision;
    return t;
}

struct Document::Row {
    int id, start;
    uint64_t pixelsChanged{}, paintChanged{};
    uint32_t used{};
    std::array<Pixel, side> pixels;
    std::array<EcotopeMix, side> paint;

    void commit(Document& doc) const {
        auto& dst = doc.editTile(id, doc.serial, pixelsChanged, paintChanged);
        if (pixelsChanged)
            std::copy_n(pixels.data(), side, dst.pixels.data() + start);
        if (paintChanged) {
            if (dst.paint.empty())
                dst.paint.resize(side * side);
            dst.paintRevision = doc.serial;
            dst.used |= used;
            std::copy_n(paint.data(), side, dst.paint.data() + start);
        }
    }
};

// A fast drag can cross many spacing intervals in a single event. Process
// each tile row in order of contact, retaining byte rounding after every
// dab. No worker modifies the document or touches the undo stack.
void Document::paintRun(std::span<const glm::vec2> centers, const Brush& b) {
    const auto& c = program.properties;
    const auto originXZ = origin();
    const float cell = pitch();
    const float radius = b.radius;
    const tour::brush::TipSampler sampler(b.tip);
    struct Footprint {
        glm::vec2 center;
        glm::ivec2 lo, hi;
    };
    std::array<Footprint, batchSize> stamps;
    const int last = blocks * side - 1;
    auto box = [&](glm::vec2 p) {
        return glm::ivec2(glm::clamp((p - originXZ) / cell, 0.f, float(last)));
    };
    glm::ivec2 lo(last), hi(0);
    size_t work = 0;
    for (size_t i = 0; i < centers.size(); ++i) {
        const auto center = centers[i];
        stamps[i] = {center, box(center - radius), box(center + radius)};
        const auto size = stamps[i].hi - stamps[i].lo + 1;
        work += size_t(size.x) * size.y;
        lo = glm::min(lo, stamps[i].lo);
        hi = glm::max(hi, stamps[i].hi);
    }
    const auto path = std::span(stamps).first(centers.size());
    const auto parts = tour::parallel::partCount(std::max<size_t>(1, work / 8192));
    const bool radialOnly = !b.tip.alpha && b.tip.stencil == tour::brush::Stencil::None &&
                            (!b.tip.texture || b.tip.textureMix == 0);
    const RowBlend blend(program.selected);
    const auto rowCount = ecotopes.rows.size();
    const bool fixedBlend = c.ecotope > 0 && c.ecotopeOp == "blend" &&
                            program.destination({}, rowCount).w == program.selected.w;
    const bool sparse = c.ecotopeOp == "underpaint" || c.ecotopeOp == "remove";
    auto mixRows = [&](const EcotopeMix& prior, float amount) {
        if (fixedBlend)
            return blend.apply(prior, amount);
        // Underpaint and removal only use rows in the selected or painted
        // mix. A project callback can also write an unrelated palette row.
        uint32_t candidates = UINT32_MAX;
        if (sparse) {
            candidates = blend.selected;
            for (unsigned k = 0; k < 4; ++k)
                if (prior.weight[k])
                    candidates |= 1u << prior.index[k];
        }
        auto goal = program.destination(prior, rowCount, candidates);
        for (auto bits = candidates; bits; bits &= bits - 1)
            goal.w[std::countr_zero(bits)] *= amount;
        goal.Add(prior, 1 - amount);
        return goal.PackRows(candidates);
    };
    const ScalarLane density(c.density, c.densityTarget, program.density);
    const ScalarLane coverage(c.coverage, c.coverageTarget, program.coverage);
    // Restrict row buffers to tiles intersecting the swept area. A long
    // diagonal would otherwise reserve both empty corners of its bounds.
    struct Range {
        int first, last;
    };
    std::vector<Range> spans(hi.y - lo.y + 1, {last, -1});
    for (const auto& stamp : path)
        for (int z = stamp.lo.y; z <= stamp.hi.y; ++z) {
            auto& span = spans[z - lo.y];
            span.first = std::min(span.first, stamp.lo.x / side);
            span.last = std::max(span.last, stamp.hi.x / side);
        }
    std::array<std::vector<Row>, tour::parallel::maxParts> output;
    tour::parallel::runParts(parts, [&](size_t part) {
        auto& rows = output[part];
        size_t count = 0;
        for (size_t i = part; i < spans.size(); i += parts)
            count += std::max(0, spans[i].last - spans[i].first + 1);
        rows.reserve(count);
        // Interleave rows to balance the dense middle of the stroke.
        for (int z = lo.y + int(part); z <= hi.y; z += int(parts)) {
            const auto [first, lastTile] = spans[z - lo.y];
            for (int x0 = first * side; x0 <= lastTile * side; x0 += side) {
                const int id = tile(x0, z);
                const auto& live = tiles[id].live;
                const int start = index(x0, z);
                auto& row = rows.emplace_back();
                row.id = id;
                row.start = start;
                std::copy_n(live.plane().data() + start, side, row.pixels.data());
                if (c.ecotope > 0 && !live.paint.empty())
                    std::copy_n(live.paint.data() + start, side, row.paint.data());
                const int firstBlock = block(start);
                for (const auto& stamp : path) {
                    if (z < stamp.lo.y || z > stamp.hi.y)
                        continue;
                    const int end = std::min(stamp.hi.x, x0 + side - 1);
                    for (int x = std::max(x0, stamp.lo.x); x <= end; ++x) {
                        auto& pixel = row.pixels[x - x0];
                        if (pixel.a < 128 && c.coverage == 0)
                            continue;
                        const auto p = originXZ + (glm::vec2(x, z) + .5f) * cell;
                        const auto offset = p - stamp.center;
                        const float distance = glm::length(offset) / radius;
                        if (distance >= 1.f)
                            continue;
                        const float radial = radialDistance(distance, b.hardness);
                        const float amount =
                            radialOnly ? glm::clamp(b.flow * sampler.falloff(radial), 0.f, 1.f)
                                       : tipAmount(b, sampler, distance, offset / radius, p, 1.f);
                        if (amount <= 0)
                            continue;
                        const auto old = pixel;
                        if (old.a >= 128) {
                            const float a = c.ecotope * amount;
                            if (a > 0) {
                                auto& prior = row.paint[x - x0];
                                const auto result = mixRows(prior, a);
                                if (result != prior) {
                                    prior = result;
                                    row.paintChanged |= uint64_t{1}
                                                        << (firstBlock + (x - x0) / blockSide);
                                    for (unsigned k = 0; k < 4; ++k)
                                        if (result.weight[k])
                                            row.used |= 1u << result.index[k];
                                }
                                // A palette dab leaves normalized source bytes
                                // unchanged. Legacy overlapping weights still
                                // need the same normalization as a single dab.
                                if (int(old.r) + old.b > 255) {
                                    const auto base = weights(old);
                                    setFoundation(pixel, glm::mix(base, base, a));
                                }
                            }
                            if (c.density > 0)
                                pixel.g = density.apply(old.g, c.density * amount);
                        }
                        if (c.coverage > 0)
                            pixel.a = coverage.apply(old.a, c.coverage * amount);
                        if (pixel != old)
                            row.pixelsChanged |= uint64_t{1} << (firstBlock + (x - x0) / blockSide);
                    }
                }
                if (!row.pixelsChanged && !row.paintChanged)
                    rows.pop_back();
            }
        }
    });
    serial += centers.size();
    for (const auto& rows : output)
        for (const auto& row : rows)
            row.commit(*this);
}

namespace {
struct TerrainFilter {
    const Document& doc;
    const Brush& brush;
    const smvk::terrain::TerrainHField* surface;
    const float h =
        surface ? surface->meta.hTileSize / surface->meta.hRes : doc.meta.hTileSize / hSide;
    const float rise = 2 * h * std::tan(glm::radians(std::min(brush.slope, 89.99f)));

    float height(glm::vec2 p) const {
        return surface ? smvk::terrain::SampleHeight(*surface, p.x, p.y) : doc.elevation(p);
    }
    float riseSquared(glm::vec2 p) const {
        const float dx = height(p + glm::vec2(h, 0)) - height(p - glm::vec2(h, 0));
        const float dz = height(p + glm::vec2(0, h)) - height(p - glm::vec2(0, h));
        return dx * dx + dz * dz;
    }
    bool rejectsHeight(float y) const {
        return brush.filterHeight && (y < brush.low || y > brush.high);
    }
    bool limitsSlope() const {
        return brush.filterSlope && brush.slope < 90;
    }
    bool rejectsSlope(float squared) const {
        return limitsSlope() && squared > rise * rise;
    }
};
} // namespace

std::optional<FilterSample> Document::filterAt(glm::vec2 p,
                                               const Brush& b,
                                               const smvk::terrain::TerrainHField* surface) const {
    const auto first = origin(), last = first + meta.worldSize;
    if (!blocks || !(p.x >= first.x && p.y >= first.y && p.x <= last.x && p.y <= last.y))
        return {};
    const auto q = glm::ivec2(glm::clamp((p - first) / pitch(), 0.f, float(blocks * side - 1)));
    const auto cell = first + (glm::vec2(q) + 0.5f) * pitch();
    const TerrainFilter filter{*this, b, surface};
    const float height = filter.height(cell);
    const float squared = filter.riseSquared(cell);
    const float degrees = glm::degrees(std::atan2(std::sqrt(squared), 2 * filter.h));
    return FilterSample{
        cell, height, degrees, filter.rejectsHeight(height), filter.rejectsSlope(squared)};
}

void FilterSample::label(char* text, size_t size) const {
    const char* status = heightBlocked
                             ? (slopeBlocked ? "Blocked by height and slope" : "Blocked by height")
                         : slopeBlocked ? "Blocked by slope"
                                        : "Terrain filters pass";
    std::snprintf(text, size, "Cell  %.2f m  %.2f deg   %s", height, degrees, status);
}

void Document::dab(glm::vec2 center, const Brush& b, const smvk::terrain::TerrainHField* surface) {
    // One snapshot per gesture, but a fresh version for every dab. A fast
    // drag may touch the same tile in many successive rendered frames.
    const uint64_t revision = ++serial;
    auto put = [&](size_t, int x, int z, Pixel value, EcotopeMix paint) {
        const int id = tile(x, z), i = index(x, z);
        const auto& live = tiles[id].live;
        const auto bit = uint64_t{1} << block(i);
        const bool changePaint = live.mix(i) != paint;
        auto& dst =
            editTile(id, revision, live.plane()[i] != value ? bit : 0, changePaint ? bit : 0);
        dst.pixels[i] = value;
        if (changePaint) {
            dst.paintRevision = revision;
            if (dst.paint.empty())
                dst.paint.resize(side * side);
            dst.paint[i] = paint;
            for (unsigned k = 0; k < 4; ++k)
                if (paint.weight[k])
                    dst.used |= 1u << paint.index[k];
        }
    };
    visitDab<false>(center, b, surface, program, put, [&](const Row& row) { row.commit(*this); });
}

void DabPreview::label(char* text, size_t size) const {
    if (state != State::Ready) {
        const auto* message = state == State::TooLarge
                                  ? "Dab preview limited to 128 cells in radius"
                              : state == State::Unsupported ? "Operation has no preview"
                                                            : "Check brush weights and rows";
        std::snprintf(text, size, "%s", message);
    } else if (holes || filled) {
        std::snprintf(text,
                      size,
                      "Dab   %u cells   Tiles %u   Holes cut %u   Filled %u",
                      changed,
                      tiles,
                      holes,
                      filled);
    } else {
        std::snprintf(text,
                      size,
                      "Dab   %u cells   Ecotope %u   Density %u   Coverage %u",
                      changed,
                      ecotope,
                      density,
                      coverage);
    }
}

DabPreview Document::footprint(glm::vec2 center,
                               const Brush& b,
                               const smvk::terrain::TerrainHField* surface) const {
    DabPreview result;
    const auto first = origin(), last = first + meta.worldSize;
    if (!blocks || drawing() || !std::isfinite(b.radius) ||
        !(center.x >= first.x && center.y >= first.y && center.x <= last.x && center.y <= last.y))
        return result;
    result.radius = std::max(pitch(), b.radius);
    // Keep an interactive query bounded to a 257 x 257 scan. Larger
    // editing brushes still work and never report partial counts.
    if (result.radius > 128 * pitch()) {
        result.state = DabPreview::State::TooLarge;
        return result;
    }
    editor::brush::MaskProgram bound;
    if (!bound.bind(b.channels, ecotopes, b.mode == Mode::Paint))
        return result;
    if (b.mode == Mode::Paint && bound.evaluation == tour::brush::Evaluation::EditOnly) {
        result.state = DabPreview::State::Unsupported;
        return result;
    }
    result.state = DabPreview::State::Ready;
    result.pixel = sample(center);
    result.mix = painted(center);
    const auto at =
        glm::ivec2(glm::clamp((center - first) / pitch(), 0.f, float(blocks * side - 1)));
    // Reduce counters directly on the worker that visited each sample.
    // Preview has no writes to replay, so never materialize a change list.
    using TileSet = std::bitset<maxMaskTilesPerAxis * maxMaskTilesPerAxis>;
    struct alignas(64) Partial {
        TileSet touched;
        unsigned changed{}, ecotope{}, density{}, coverage{}, holes{}, filled{};
    };
    std::array<Partial, tour::parallel::maxParts> partials{};
    visitDab<true>(center,
                   b,
                   surface,
                   bound,
                   [&](size_t part, int x, int z, Pixel value, const EcotopeMix& paint) {
                       auto& counts = partials[part];
                       const auto id = tile(x, z);
                       const auto& live = tiles[id].live;
                       const auto i = index(x, z);
                       const auto prior = live.plane()[i];
                       counts.touched.set(id);
                       ++counts.changed;
                       counts.ecotope +=
                           prior.r != value.r || prior.b != value.b || live.mix(i) != paint;
                       counts.density += prior.g != value.g;
                       counts.coverage += prior.a != value.a;
                       counts.holes += prior.a >= 128 && value.a < 128;
                       counts.filled += prior.a < 128 && value.a >= 128;
                       // The row ranges are disjoint. Only one worker owns the centre.
                       if (x == at.x && z == at.y) {
                           result.pixel = ecotopes.Resolve(value, paint);
                           result.mix = paint;
                       }
                   });
    TileSet touched;
    for (const auto& counts : partials) {
        if (!counts.changed)
            continue;
        touched |= counts.touched;
        result.changed += counts.changed;
        result.ecotope += counts.ecotope;
        result.density += counts.density;
        result.coverage += counts.coverage;
        result.holes += counts.holes;
        result.filled += counts.filled;
    }
    result.tiles = unsigned(touched.count());
    return result;
}

// Only the paint consumer needs ordered writes, history and a revision.
template <bool Preview, class Put, class Commit>
void Document::visitDab(glm::vec2 center,
                        const Brush& b,
                        const smvk::terrain::TerrainHField* surface,
                        const editor::brush::MaskProgram& bound,
                        Put put,
                        Commit commit) const {
    const tour::brush::TipSampler sampler(b.tip);
    const auto& c = bound.properties;
    const float radius = std::max(pitch(), b.radius);
    const int last = blocks * side - 1;
    const auto box = [&](glm::vec2 p) {
        return glm::ivec2(glm::clamp((p - origin()) / pitch(), 0.f, float(last)));
    };
    const auto lo = box(center - radius), hi = box(center + radius);
    const TerrainFilter filter{*this, b, surface};
    const float datum = b.tip.depth > 0 ? filter.height(center) : 0;
    // Paged heights can mutate their resident cache. A mask-only dab
    // needs no height access unless it has an elevation, depth or slope limit.
    const bool samplesHeight = b.filterHeight || b.tip.depth > 0 || filter.limitsSlope();
    const bool independent =
        (!samplesHeight || !surface || !surface->pages) &&
        (b.mode != Mode::Paint || bound.evaluation == tour::brush::Evaluation::Parallel);
    const int width = hi.x - lo.x + 1, rows = hi.y - lo.y + 1;
    const int grain = c.ecotope > 0 ? 4096 : 8192;
    const auto parts =
        independent ? tour::parallel::partCount(std::max(1, width * rows / grain)) : 1;
    std::array<std::vector<Row>, tour::parallel::maxParts> changes;
    const bool buffered = !Preview && (parts > 1 || b.mode == Mode::Smooth);
    tour::parallel::runParts(parts, [&](size_t part) {
        const int first = lo.y + int(rows * part / parts);
        const int end = lo.y + int(rows * (part + 1) / parts);
        auto& output = changes[part];
        if (buffered)
            output.reserve(size_t(end - first) * (hi.x / side - lo.x / side + 1));
        for (int z = first; z < end; ++z)
            for (int x = lo.x; x <= hi.x; ++x) {
                const auto& live = tiles[tile(x, z)].live;
                const auto pixel = live.plane()[index(x, z)];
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
                    const float y = filter.height(p);
                    if (filter.rejectsHeight(y))
                        continue;
                    mask = sampler.depthMask(y - datum);
                }
                const float amount =
                    tipAmount(b, sampler, distance, (p - center) / radius, p, mask);
                if (amount <= 0)
                    continue;
                if (filter.limitsSlope() && filter.rejectsSlope(filter.riseSquared(p)))
                    continue;
                glm::vec4 target = weights(pixel);
                if (b.mode == Mode::Paint) {
                    if (c.density > 0)
                        target.g = scalarTarget(bound.density, target.g, c.densityTarget);
                    if (c.coverage > 0)
                        target.a = scalarTarget(bound.coverage, target.a, c.coverageTarget);
                }
                EcotopeTable::Weights goal;
                auto basePixel = pixel;
                auto basePaint = paint;
                if (b.mode == Mode::Restore) {
                    const auto& original = tiles[tile(x, z)].original;
                    if (!original)
                        continue;
                    const int i = index(x, z);
                    basePixel = original->pixels.at(i, pixel);
                    basePaint = original->paint.at(i, paint);
                    if (basePixel == pixel && basePaint == paint)
                        continue;
                    target = weights(basePixel);
                    goal.Add(basePaint, 1.f);
                } else if (b.mode == Mode::Smooth) {
                    target = {};
                    int n = 0;
                    float coverage = 0;
                    for (int j = -1; j <= 1; ++j)
                        for (int i = -1; i <= 1; ++i) {
                            const int u = std::clamp(x + i, 0, last),
                                      v = std::clamp(z + j, 0, last);
                            const auto& neighbor = tiles[tile(u, v)].live;
                            const auto t = neighbor.plane()[index(u, v)];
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
                    goal = bound.destination(paint, ecotopes.rows.size());
                }
                const auto strength =
                    glm::vec4(c.ecotope, c.density, c.ecotope, c.coverage) * amount;
                auto mix = glm::mix(weights(pixel), target, strength);
                Pixel out = pixel;
                if (pixel.a >= 128) {
                    if (strength.r > 0) {
                        if (b.mode == Mode::Restore && strength.r == 1.f) {
                            // Source runs need not be sorted by weight. A full
                            // restore keeps the exact slot IDs and base bytes.
                            result = basePaint;
                            out.r = basePixel.r;
                            out.b = basePixel.b;
                        } else {
                            for (auto& weight : goal.w)
                                weight *= strength.r;
                            goal.Add(paint, 1 - strength.r);
                            result = goal.Pack();
                            setFoundation(out, mix);
                        }
                    }
                    if (strength.g > 0)
                        out.g = channelByte(mix.g);
                }
                if (strength.a > 0)
                    out.a = channelByte(mix.a);
                if (out == pixel && paint == result)
                    continue;
                if (!buffered) {
                    put(part, x, z, out, result);
                    continue;
                }
                // A worker owns the entire tile row. Copy a plane only on its
                // first change so holes and filtered cells survive the commit.
                const int id = tile(x, z), i = index(x, z), offset = x % side;
                const int start = i - offset;
                if (output.empty() || output.back().id != id || output.back().start != start) {
                    auto& row = output.emplace_back();
                    row.id = id;
                    row.start = start;
                }
                auto& row = output.back();
                const auto bit = uint64_t{1} << block(i);
                if (out != pixel) {
                    if (!row.pixelsChanged)
                        std::copy_n(live.plane().data() + start, side, row.pixels.data());
                    row.pixels[offset] = out;
                    row.pixelsChanged |= bit;
                }
                if (paint != result) {
                    if (!row.paintChanged && !live.paint.empty())
                        std::copy_n(live.paint.data() + start, side, row.paint.data());
                    row.paint[offset] = result;
                    row.paintChanged |= bit;
                    for (unsigned k = 0; k < 4; ++k)
                        if (result.weight[k])
                            row.used |= 1u << result.index[k];
                }
            }
    });
    // Preserve row order, including for smooth across tile seams. Undo
    // snapshots and changes to the live document belong to the caller.
    if constexpr (!Preview) {
        for (size_t i = 0; i < parts; ++i)
            for (const auto& row : changes[i])
                commit(row);
    }
}
} // namespace editor::ecotope
