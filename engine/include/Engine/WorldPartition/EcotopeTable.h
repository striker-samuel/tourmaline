// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <glm/glm.hpp>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace tour::worldchannels {
// Palette indices are stable append-only ordinals, independent of display names.
// Surface weights address the three existing ground/grass/water/simulation keys.
struct EcotopeRow {
    static constexpr size_t MaxNameBytes = 255; // ECO1 stores a one-byte length.
    uint8_t heath = 0, wetland = 0;

    EcotopeRow() = default;
    EcotopeRow(std::string_view name, uint8_t h, uint8_t w) : heath(h), wetland(w) {
        if (!SetName(name))
            throw std::runtime_error("Invalid ecotope name");
    }
    const char* Name() const {
        return name_;
    }
    bool SetName(std::string_view name) {
        if (name.empty() || name.size() > MaxNameBytes ||
            name.find_first_of("\0\r\n", 0, 3) != std::string_view::npos)
            return false;
        std::char_traits<char>::move(name_, name.data(), name.size());
        std::fill(name_ + name.size(), name_ + sizeof(name_), '\0');
        return true;
    }
    bool operator==(const EcotopeRow&) const = default;

  private:
    char name_[MaxNameBytes + 1]{}; // The terminator is never serialized.
};

struct EcotopeMix {
    // At most four painted contributors. Unspent weight is the source mask.
    std::array<uint8_t, 4> index{}, weight{};
    bool operator==(const EcotopeMix&) const = default;
    unsigned Total() const {
        return unsigned(weight[0]) + weight[1] + weight[2] + weight[3];
    }
};

struct EcotopeTable {
    static constexpr unsigned Capacity = 32;
    static constexpr const char* File = "ecotopes.bin";
    static constexpr const char* Blob = "terrain/ecotopes";
    using Tile = std::vector<EcotopeMix>;
    std::vector<EcotopeRow> rows{{"Meadow", 0, 0}, {"Heath", 255, 0}, {"Wetland", 0, 255}};
    bool operator==(const EcotopeTable&) const = default;

    // Accumulate in index space, never interpolate the numeric indices.
    struct Weights {
        std::array<float, Capacity> w{};
        void Add(const EcotopeMix& m, float factor) {
            for (unsigned i = 0; i < 4; ++i)
                w[m.index[i]] += m.weight[i] * factor;
        }
        EcotopeMix Pack() const {
            EcotopeMix result;
            std::array<float, 4> best{};
            float sum = 0;
            for (unsigned i = 0; i < Capacity; ++i) {
                if (w[i] <= 0)
                    continue;
                sum += w[i];
                float v = w[i];
                uint8_t id = uint8_t(i);
                for (unsigned j = 0; j < 4; ++j)
                    if (v > best[j]) {
                        std::swap(best[j], v);
                        std::swap(result.index[j], id);
                    }
            }
            const float top = best[0] + best[1] + best[2] + best[3];
            if (top <= 0)
                return {};
            // Round cumulative weights to retain exactly 255 for full coverage.
            float cumulative = 0;
            unsigned previous = 0;
            for (unsigned i = 0; i < 4; ++i) {
                cumulative += best[i];
                const unsigned next =
                    unsigned(std::lround(std::min(255.f, sum) * (cumulative / top)));
                result.weight[i] = uint8_t(next - previous);
                previous = next;
            }
            return result;
        }
    };

    glm::u8vec4 Resolve(glm::u8vec4 base, const EcotopeMix& m) const {
        const auto remaining = 255u - m.Total();
        unsigned h = remaining * base.r, w = remaining * base.b;
        if (remaining == 255)
            return base;
        for (unsigned i = 0; i < 4; ++i) {
            const auto& row = rows[m.index[i]];
            h += row.heath * m.weight[i];
            w += row.wetland * m.weight[i];
        }
        base.r = uint8_t((h + 127) / 255);
        base.b = uint8_t(std::min(255u - base.r, (w + 127) / 255));
        return base;
    }

    void Apply(std::span<uint8_t> rgba, const Tile& tile) const {
        if (tile.empty())
            return;
        if (rgba.size() != tile.size() * 4)
            throw std::runtime_error("Ecotope tile size mismatch");
        for (size_t i = 0; i < tile.size(); ++i) {
            auto* p = rgba.data() + 4 * i;
            auto v = Resolve({p[0], p[1], p[2], p[3]}, tile[i]);
            p[0] = v.r;
            p[2] = v.b;
        }
    }

    bool Valid() const {
        if (rows.size() < 3 || rows.size() > Capacity)
            return false;
        for (const auto& r : rows)
            if (!r.Name()[0] || r.heath + r.wetland > 255)
                return false;
        return true;
    }

    // ECO1: table, then runs of identical index/weight tuples, in tile order.
    // A tile with no paint is a single zero count, with no allocation on load.
    template <class GetTile>
    std::vector<uint8_t> Encode(unsigned blocks, unsigned side, GetTile get) const {
        if (!Valid())
            throw std::runtime_error("Invalid ecotope palette");
        std::vector<uint8_t> out{'E', 'C', 'O', '1'};
        auto u32 = [&](uint32_t v) {
            for (int i = 0; i < 4; ++i)
                out.push_back(uint8_t(v >> (8 * i)));
        };
        u32(blocks);
        u32(side);
        out.push_back(uint8_t(rows.size()));
        for (const auto& row : rows) {
            const std::string_view name(row.Name());
            out.push_back(uint8_t(name.size()));
            out.insert(out.end(), name.begin(), name.end());
            out.push_back(row.heath);
            out.push_back(row.wetland);
        }
        for (unsigned i = 0; i < blocks * blocks; ++i) {
            const Tile& t = get(i);
            if (t.empty() ||
                std::none_of(t.begin(), t.end(), [](auto& m) { return m.Total() != 0; })) {
                u32(0);
                continue;
            }
            if (t.size() != size_t(side) * side)
                throw std::runtime_error("Invalid ecotope tile");
            u32(uint32_t(t.size()));
            for (size_t a = 0, b; a < t.size(); a = b) {
                const auto& m = t[a];
                for (b = a + 1; b < t.size() && t[b] == m; ++b) {
                }
                u32(uint32_t(b - a));
                out.insert(out.end(), m.index.begin(), m.index.end());
                out.insert(out.end(), m.weight.begin(), m.weight.end());
            }
        }
        return out;
    }

    // Runtime masks are already resolved. Read only the ECO1 header and rows.
    static EcotopeTable DecodeRows(std::span<const uint8_t> src, unsigned blocks, unsigned side) {
        return Decode(src, blocks, side, nullptr);
    }

    template <class PutTile>
    static EcotopeTable Decode(std::span<const uint8_t> src,
                               unsigned blocks,
                               unsigned side,
                               PutTile put) {
        auto check = [](bool pass) {
            if (!pass)
                throw std::runtime_error("Invalid ecotopes.bin table, dimensions or paint data");
        };
        auto byte = [&]() {
            check(!src.empty());
            auto b = src.front();
            src = src.subspan(1);
            return b;
        };
        auto u32 = [&]() {
            uint32_t v = 0;
            for (int i = 0; i < 4; ++i)
                v |= uint32_t(byte()) << (8 * i);
            return v;
        };
        check(u32() == 0x314f4345u && u32() == blocks && u32() == side);
        const auto count = byte();
        check(count <= Capacity);
        EcotopeTable table;
        table.rows.clear();
        for (unsigned i = 0; i < count; ++i) {
            const unsigned length = byte();
            check(src.size() >= length);
            std::string_view name(reinterpret_cast<const char*>(src.data()), length);
            src = src.subspan(length);
            table.rows.push_back({name, byte(), byte()});
        }
        check(table.Valid());
        if constexpr (std::is_same_v<PutTile, std::nullptr_t>)
            return table;
        for (unsigned i = 0; i < blocks * blocks; ++i) {
            const unsigned n = u32();
            if (!n)
                continue;
            check(n == size_t(side) * side);
            Tile t;
            t.reserve(n);
            while (t.size() < n) {
                unsigned length = u32();
                check(length && length <= n - t.size());
                EcotopeMix m;
                for (auto& id : m.index) {
                    id = byte();
                    check(id < count);
                }
                for (auto& w : m.weight)
                    w = byte();
                check(m.Total() <= 255);
                t.insert(t.end(), length, m);
            }
            if constexpr (!std::is_same_v<PutTile, std::nullptr_t>)
                put(i, std::move(t));
        }
        check(src.empty());
        return table;
    }

    static std::vector<uint8_t> Read(const std::filesystem::path& directory) {
        const auto path = directory / File;
        if (!std::filesystem::exists(path))
            return {};
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        auto n = in.tellg();
        if (n <= 0 || n > int64_t(2) * 1024 * 1024 * 1024)
            throw std::runtime_error("Invalid ecotopes.bin size");
        std::vector<uint8_t> data(static_cast<size_t>(n));
        if (!in.seekg(0).read(reinterpret_cast<char*>(data.data()), std::streamsize(n)))
            throw std::runtime_error("Cannot read ecotopes.bin");
        return data;
    }
};
} // namespace tour::worldchannels
