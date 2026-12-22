// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>

namespace tour::worldchannels {

// Indices are local to this terrain. Asset identity is the typed logical URI,
// including the primitive suffix for a mesh. Never serialize pool handles.
struct EcotopeCollections {
    static constexpr auto Blob = "terrain/collections";
    enum class Kind : uint32_t { Mesh, Material, Texture, Lod };
    struct Asset {
        Kind kind;
        std::string uri;
        uint64_t registryId = 0; // Filled from the project identity table when mounted.
    };
    struct Rule {
        std::string name;
        uint32_t rows;
    };
    // A block has 32 x 32 stand samples. Eight 3-bit relative weights
    // and a crown tint byte fit in one word. An empty grid or a zero
    // sample keeps the layer's default distribution.
    static constexpr uint32_t StandSide = 32;
    static constexpr uint32_t StandCount = StandSide * StandSide;
    struct Tile {
        uint32_t rows = 0;
        std::vector<uint32_t> rules, assets;
        std::vector<uint32_t> stands;
    };
    std::vector<Rule> rules;
    std::vector<Asset> assets;
    std::vector<Tile> tiles;
    // Ordered mesh palette for the masked heightfield scatter layer.
    static constexpr uint32_t MaxCanopy = 8;
    std::vector<uint32_t> canopy;
    // Optional draw-only tiers. Never extend the placement/physics palette.
    std::vector<uint32_t> canopyReduced, canopyOctahedral;

    bool ValidStand(uint32_t word) const {
        const auto weights = word & 0x00ffffffu;
        return !word ||
               (weights && canopy.size() <= MaxCanopy && !(weights >> (3 * canopy.size())));
    }

    std::vector<uint8_t> Encode() const {
        std::vector<uint8_t> data;
        auto put = [&](uint32_t n) {
            for (int i = 0; i < 4; ++i)
                data.push_back(uint8_t(n >> (8 * i)));
        };
        auto text = [&](const std::string& s) {
            put(uint32_t(s.size()));
            data.insert(data.end(), s.begin(), s.end());
        };
        put(0x32434345); // ECC2
        put(uint32_t(rules.size()));
        for (const auto& r : rules) {
            text(r.name);
            put(r.rows);
        }
        put(uint32_t(assets.size()));
        for (const auto& a : assets) {
            put(uint32_t(a.kind));
            text(a.uri);
        }
        put(uint32_t(canopy.size()));
        for (auto id : canopy)
            put(id);
        put(uint32_t(tiles.size()));
        for (const auto& t : tiles) {
            put(t.rows);
            for (auto list : {&t.rules, &t.assets}) {
                put(uint32_t(list->size()));
                for (auto id : *list)
                    put(id);
            }
        }
        if (!canopyReduced.empty() || !canopyOctahedral.empty()) {
            if (canopy.empty() || canopy.size() != canopyReduced.size() ||
                canopy.size() != canopyOctahedral.size())
                throw std::runtime_error("Incomplete canopy LOD palette");
            put(0x31444c43); // CLD1, same species order as the base palette
            for (auto list : {&canopyReduced, &canopyOctahedral})
                for (auto id : *list)
                    put(id);
        }
        // Store only painted blocks. A separate section lets any world
        // author a stand mix, including a canopy without LOD tiers.
        const auto painted = std::count_if(
            tiles.begin(), tiles.end(), [](const Tile& t) { return !t.stands.empty(); });
        if (painted) {
            if (canopy.empty())
                throw std::runtime_error("Canopy mix needs a mesh palette");
            put(0x31584d43); // CMX1
            put(uint32_t(painted));
            for (size_t i = 0; i < tiles.size(); ++i) {
                const auto& grid = tiles[i].stands;
                if (grid.empty())
                    continue;
                if (grid.size() != StandCount)
                    throw std::runtime_error("Invalid canopy mix dimensions");
                put(uint32_t(i));
                for (auto word : grid) {
                    if (!ValidStand(word))
                        throw std::runtime_error("Canopy mix refers to an absent prototype");
                    put(word);
                }
            }
        }
        return data;
    }

    static EcotopeCollections Decode(std::span<const uint8_t> data, size_t tileCount) {
        auto check = [](bool valid) {
            if (!valid)
                throw std::runtime_error("Malformed terrain/collections");
        };
        auto get = [&]() {
            check(data.size() >= 4);
            uint32_t n = 0;
            for (int i = 0; i < 4; ++i)
                n |= uint32_t(data[i]) << (8 * i);
            data = data.subspan(4);
            return n;
        };
        auto text = [&]() {
            const auto n = get();
            check(n && n <= data.size());
            std::string s(reinterpret_cast<const char*>(data.data()), n);
            check(s.find('\0') == std::string::npos);
            data = data.subspan(n);
            return s;
        };
        EcotopeCollections c;
        check(get() == 0x32434345);
        for (auto n = get(); n; --n) {
            c.rules.push_back({text(), get()});
            check(c.rules.back().rows != 0);
        }
        for (auto n = get(); n; --n) {
            auto k = get();
            check(k <= uint32_t(Kind::Lod));
            c.assets.push_back({Kind(k), text()});
        }
        const auto count = get();
        check(count <= MaxCanopy);
        for (unsigned i = 0; i < count; ++i) {
            const auto id = get();
            check(id < c.assets.size() && c.assets[id].kind == Kind::Mesh &&
                  std::find(c.canopy.begin(), c.canopy.end(), id) == c.canopy.end());
            c.canopy.push_back(id);
        }
        check(get() == tileCount && tileCount <= data.size() / 12);
        c.tiles.resize(tileCount);
        for (auto& t : c.tiles) {
            t.rows = get();
            auto list = [&](auto& ids, size_t size) {
                for (auto n = get(); n; --n) {
                    const auto id = get();
                    check(id < size && (ids.empty() || ids.back() < id));
                    ids.push_back(id);
                }
            };
            list(t.rules, c.rules.size());
            list(t.assets, c.assets.size());
            for (auto r : t.rules)
                check((t.rows & c.rules[r].rows) != 0);
            check(t.rules.empty() == t.assets.empty());
        }
        if (data.empty())
            return c;
        uint32_t section = get();
        if (section == 0x31444c43) {
            check(count != 0);
            for (auto list : {&c.canopyReduced, &c.canopyOctahedral}) {
                for (uint32_t i = 0; i < count; ++i) {
                    const auto id = get();
                    check(id < c.assets.size() && c.assets[id].kind == Kind::Mesh);
                    list->push_back(id);
                }
            }
            if (data.empty())
                return c;
            section = get();
        }
        check(count && section == 0x31584d43);
        const auto num = get();
        check(num && num <= c.tiles.size() && data.size() == size_t(num) * (StandCount + 1) * 4);
        for (uint32_t j = 0; j < num; ++j) {
            const auto i = get();
            check(i < c.tiles.size() && c.tiles[i].stands.empty());
            auto& grid = c.tiles[i].stands;
            grid.resize(StandCount);
            for (auto& word : grid) {
                word = get();
                check(c.ValidStand(word));
            }
        }
        check(data.empty());
        return c;
    }
};

// One set per world. Coordinates and lead are in terrain-block units.
// Snap to eighths of a block so a stationary view never scans the tile grid.
// Add before releasing to keep assets shared across a handoff continuously live.
struct EcotopeResidency {
    std::vector<uint32_t> tiles, refs, active;
    uint64_t entered = 0, exited = 0, acquired = 0, released = 0;

    bool Update(const EcotopeCollections& c,
                int side,
                double x,
                double z,
                double leadX = 0,
                double leadZ = 0) {
        if (side <= 0 || size_t(side) * side != c.tiles.size() || !std::isfinite(x) ||
            !std::isfinite(z))
            return false;
        auto snap = [side](double v) {
            return std::round(std::clamp(v, -4.0, side + 4.0) * 8) * 0.125;
        };
        x = snap(x);
        z = snap(z);
        auto lead = [](double v) { return std::isfinite(v) ? std::clamp(v, -1.0, 1.0) : 0.0; };
        const double fx = snap(x + lead(leadX)), fz = snap(z + lead(leadZ));
        if (x == lastX && z == lastZ && fx == lastFX && fz == lastFZ)
            return false;
        lastX = x;
        lastZ = z;
        lastFX = fx;
        lastFZ = fz;
        refs.resize(c.assets.size());
        next.clear();
        // One block of advance demand plus half a block of exit hysteresis.
        for (int j = std::max(0, int(std::floor(z)) - 3); j <= std::min(side - 1, int(z) + 3); ++j)
            for (int i = std::max(0, int(std::floor(x)) - 3); i <= std::min(side - 1, int(x) + 3);
                 ++i) {
                const auto id = uint32_t(j * side + i);
                if (c.tiles[id].assets.empty())
                    continue;
                auto dist = [&](double u, double v) {
                    return std::max(std::abs(i + .5 - u), std::abs(j + .5 - v));
                };
                const bool held = std::binary_search(tiles.begin(), tiles.end(), id);
                if (dist(x, z) > (held ? 2.0 : 1.5) && dist(fx, fz) > 1.5)
                    continue;
                next.push_back(id);
                if (!held) {
                    ++entered;
                    for (auto a : c.tiles[id].assets)
                        if (!refs[a]++) {
                            active.push_back(a);
                            ++acquired;
                        }
                }
            }
        if (next == tiles)
            return false;
        for (auto id : tiles)
            if (!std::binary_search(next.begin(), next.end(), id)) {
                ++exited;
                for (auto a : c.tiles[id].assets)
                    if (!--refs[a])
                        ++released;
            }
        std::erase_if(active, [&](auto id) { return !refs[id]; });
        tiles.swap(next);
        return true;
    }

  private:
    double lastX = -10, lastZ = -10, lastFX = -10, lastFZ = -10;
    std::vector<uint32_t> next;
};
} // namespace tour::worldchannels
