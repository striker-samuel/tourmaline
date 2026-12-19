// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#include "editor_ecotope.h"
#include "../../tools/pak_cooker/terrain_channels.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <fstream>
#include <memory>
#include <stb_image.h>
#include <stb_image_write.h>
#include <stdexcept>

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
} // namespace

void LoadTerrainSource(const fs::path& directory,
                       smvk::terrain::TerrainHField& field,
                       std::vector<std::vector<uint8_t>>& masks) {
    namespace t = smvk::terrain;
    const auto text = readFile(directory / "terrain.meta");
    std::string err;
    auto& m = field.meta;
    if (!t::ParseTerrainMetaText({reinterpret_cast<const char*>(text.data()), text.size()}, m, err))
        throw std::runtime_error(err);
    const auto n = t::TilesPerAxis(m), blocks = t::BlocksPerAxis(m);
    if (blocks > 48 || n > 8 || !std::isfinite(m.baseY + m.range))
        throw std::runtime_error("Editor limit is 48 x 48 masks and 8 x 8 height tiles");
    const auto read = [&](std::string name, int size, bool height) {
        auto pixels = decode(directory / (name + ".png"), size);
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
        masks[i] = read(t::STileName(i % blocks, i / blocks), side, false);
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
    for (int i = 0; i < blocks * blocks; ++i)
        tiles[i].live.pixels = decode(mask(i), side, &tiles[i].fingerprint);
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
    for (int i = 0; i < int(tiles.size()); ++i) {
        const auto& t = tiles[i];
        if (t.saved != t.live.revision) {
            if (fingerprint(readFile(mask(i))) != t.fingerprint)
                throw std::runtime_error("Modified outside the editor: " +
                                         mask(i).filename().string());
            dirty.push_back(i);
        }
    }
    if (profileChanged()) {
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
    for (int i : dirty) {
        auto& t = tiles[i];
        const auto path = mask(i);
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
    return tiles[tile(x, z)].live.pixels[index(x, z)];
}

Pixel Document::sample(glm::vec2 p) const {
    const auto q = (p - origin()) / pitch();
    return texel(int(q.x), int(q.y));
}

size_t Document::publish(std::vector<std::vector<uint8_t>>& masks,
                         const tour::worldchannels::ResolutionProfile& profile,
                         std::vector<uint64_t>& revisions,
                         std::vector<uint32_t>& changed) const {
    changed.clear();
    if (tiles.size() != masks.size() || !profile.Valid())
        return 0;
    // A freshly opened scene already contains the last saved masks. A
    // shared document can have older edits undone since the last save.
    if (revisions.size() != tiles.size()) {
        revisions.resize(tiles.size());
        for (size_t i = 0; i < tiles.size(); ++i)
            revisions[i] = tiles[i].saved;
    }
    for (size_t i = 0; i < tiles.size(); ++i) {
        const auto& tile = tiles[i].live;
        if (revisions[i] == tile.revision && !masks[i].empty())
            continue;
        const auto* rgba = reinterpret_cast<const uint8_t*>(tile.pixels.data());
        masks[i] =
            terraincook::CookMasks({rgba, tile.pixels.size() * sizeof(Pixel)}, side, profile);
        revisions[i] = tile.revision;
        changed.push_back(uint32_t(i));
    }
    return changed.size();
}

size_t Document::dirtyCount() const {
    return std::count_if(
        tiles.begin(), tiles.end(), [](const Source& t) { return t.live.revision != t.saved; });
}

void Document::exchange(Edit& change) {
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
        count += edit.size();
    while (past.size() > 1 && (past.size() > 128 || count > 512)) {
        count -= past.front().size();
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

void Document::stroke(glm::vec2 p, const Brush& b) {
    // Keep a distance remainder across mouse events. Idle frames must not
    // accumulate opacity and a fast mouse must not skip the tile seam.
    const float step = std::max(pitch() * .5f, b.radius * std::clamp(b.spacing, .05f, .9f));
    if (!anchor) {
        dab(p, b);
        toNext = step;
    } else {
        const auto d = p - *anchor;
        const float distance = glm::length(d);
        toNext = std::min(toNext, step);
        if (distance > 0) {
            for (; toNext <= distance; toNext += step)
                dab(*anchor + (toNext / distance) * d, b);
            toNext -= distance;
        }
    }
    anchor = p;
}

void Document::dab(glm::vec2 center, const Brush& b) {
    const auto& c = b.channels;
    if (!c.valid())
        return;
    const float radius = std::max(pitch(), b.radius);
    const int last = blocks * side - 1;
    const auto box = [&](glm::vec2 p) {
        return glm::ivec2(glm::clamp((p - origin()) / pitch(), 0.f, float(last)));
    };
    const auto lo = box(center - radius), hi = box(center + radius);
    const float h = meta.hTileSize / hSide;
    const float rise = 2 * h * std::tan(glm::radians(std::min(b.slope, 89.99f)));
    struct Change {
        int x, z;
        Pixel value;
    };
    std::vector<Change> smooth;
    // One snapshot per gesture, but a fresh version for every dab. A fast
    // drag may touch the same tile in many successive rendered frames.
    const uint64_t revision = ++serial;
    auto put = [&](int x, int z, Pixel value) {
        const int id = tile(x, z);
        auto& t = tiles[id];
        if (t.live.revision != revision) {
            if (!pending.contains(id)) {
                pending.emplace(id, t.live);
                if (t.original.empty())
                    t.original = t.live.pixels;
            }
            t.live.revision = revision;
        }
        t.live.pixels[index(x, z)] = value;
    };
    for (int z = lo.y; z <= hi.y; ++z)
        for (int x = lo.x; x <= hi.x; ++x) {
            auto pixel = texel(x, z);
            if (pixel.a < 128 && c.coverage == 0)
                continue;
            const auto p = origin() + (glm::vec2(x, z) + 0.5f) * pitch();
            const float distance = glm::distance(p, center) / radius;
            if (distance >= 1.f)
                continue;
            if (b.filterHeight) {
                const float y = elevation(p);
                if (y < b.low || y > b.high)
                    continue;
            }
            if (b.filterSlope && b.slope < 90) {
                const float dx = elevation(p + glm::vec2(h, 0)) - elevation(p - glm::vec2(h, 0));
                const float dz = elevation(p + glm::vec2(0, h)) - elevation(p - glm::vec2(0, h));
                if (dx * dx + dz * dz > rise * rise)
                    continue;
            }
            glm::vec4 target(c.heath, c.densityTarget, c.wetland, c.coverageTarget);
            if (b.mode == Mode::Restore) {
                const auto& original = tiles[tile(x, z)].original;
                if (original.empty())
                    continue;
                target = weights(original[index(x, z)]);
            } else if (b.mode == Mode::Smooth) {
                target = {};
                int n = 0;
                float coverage = 0;
                for (int j = -1; j <= 1; ++j)
                    for (int i = -1; i <= 1; ++i) {
                        auto t = texel(x + i, z + j);
                        coverage += t.a / 255.f;
                        if (t.a >= 128) {
                            target += weights(t);
                            ++n;
                        }
                    }
                target = n ? target / float(n) : weights(pixel);
                target.a = coverage / 9.f;
            }
            const float falloff =
                b.hardness >= 1 ? 1.f : 1.f - glm::smoothstep(b.hardness, 1.f, distance);
            const float amount = glm::clamp(b.flow * falloff, 0.f, 1.f);
            const auto strength = glm::vec4(c.ecotope, c.density, c.ecotope, c.coverage) * amount;
            auto mix = glm::mix(weights(pixel), target, strength);
            Pixel out = pixel;
            auto byte = [](float v) { return uint8_t(std::lround(255 * glm::clamp(v, 0.f, 1.f))); };
            if (pixel.a >= 128) {
                if (strength.r > 0) {
                    const float sum = std::max(1.f, mix.r + mix.b);
                    out.r = byte(mix.r / sum);
                    out.b = std::min(uint8_t(255 - out.r), byte(mix.b / sum));
                }
                if (strength.g > 0)
                    out.g = byte(mix.g);
            }
            if (strength.a > 0)
                out.a = byte(mix.a);
            if (out != pixel) {
                if (b.mode == Mode::Smooth)
                    smooth.push_back({x, z, out});
                else
                    put(x, z, out);
            }
        }
    // Read every neighbourhood before writing, including adjacent tiles.
    for (const auto& c : smooth)
        put(c.x, c.z, c.value);
}
} // namespace editor::ecotope
