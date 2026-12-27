// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <glm/glm.hpp>
#include <memory>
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
    static constexpr size_t MaxNameBytes = 255;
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
    using RunIndex = std::vector<std::span<const uint8_t>>;
    std::vector<EcotopeRow> rows;
    // Unpainted source components can contribute to placement dependencies.
    // These are row IDs, never indices into the packed material palette.
    static constexpr uint8_t Unbound = 255;
    std::array<uint8_t, 3> foundation{Unbound, Unbound, Unbound}; // base, red, blue
    bool operator==(const EcotopeTable&) const = default;

    // Accumulate in index space, never interpolate the numeric indices.
    struct Weights {
        std::array<float, Capacity> w{};
        void Add(const EcotopeMix& m, float factor) {
            for (unsigned i = 0; i < 4; ++i)
                w[m.index[i]] += m.weight[i] * factor;
        }
        EcotopeMix Pack() const {
            return PackRows(UINT32_MAX);
        }

        // Sparse blends can supply a superset of the participating rows.
        // Visit in ordinal order to preserve stable ties and float rounding.
        EcotopeMix PackRows(uint32_t candidates) const {
            static_assert(Capacity == 32);
            EcotopeMix result;
            std::array<float, 4> best{};
            float sum = 0;
            for (; candidates; candidates &= candidates - 1) {
                const auto i = std::countr_zero(candidates);
                if (w[i] <= 0)
                    continue;
                sum += w[i];
                float v = w[i];
                uint8_t id = uint8_t(i);
                for (unsigned j = 0; j < 4 && v > 0; ++j)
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
            for (unsigned i = 0; i < 4 && best[i] > 0; ++i) {
                cumulative += best[i];
                const float value = std::min(255.f, sum) * (cumulative / top);
                // Nonnegative UNORM. Widen before adding the half unit so
                // the float immediately below a tie still rounds down.
                const unsigned next = unsigned(double(value) + .5);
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
        if (rows.size() > Capacity)
            return false;
        for (auto id : foundation)
            if (id != Unbound && id >= rows.size())
                return false;
        for (const auto& r : rows)
            if (!r.Name()[0] || r.heath + r.wetland > 255)
                return false;
        return true;
    }

    // ECO2: source bindings, table, then runs of identical index/weight tuples, in tile order.
    // A tile with no paint is a single zero count, with no allocation on load.
    template <class GetTile>
    std::vector<uint8_t> Encode(unsigned blocks,
                                unsigned side,
                                GetTile get,
                                std::span<const uint8_t> previous = {},
                                std::span<const uint8_t> dirty = {}) const {
        if (!Valid())
            throw std::runtime_error("Invalid ecotope palette");
        // Preserve the validated run bytes of unchanged tiles. A reduced
        // palette needs a full recheck of all indices before writing.
        RunIndex reuse;
        if (!previous.empty()) {
            if (dirty.size() != size_t(blocks) * blocks)
                throw std::runtime_error("Invalid ecotope edit grid");
            const auto prior = Decode(previous, blocks, side, &reuse);
            if (prior.rows.size() > rows.size())
                reuse.clear();
        }
        std::vector<uint8_t> out{'E', 'C', 'O', '2'};
        if (!previous.empty())
            out.reserve(previous.size() + 65536);
        auto u32 = [&](uint32_t v) {
            for (int i = 0; i < 4; ++i)
                out.push_back(uint8_t(v >> (8 * i)));
        };
        u32(blocks);
        u32(side);
        out.push_back(uint8_t(rows.size()));
        out.insert(out.end(), foundation.begin(), foundation.end());
        for (const auto& row : rows) {
            const std::string_view name(row.Name());
            out.push_back(uint8_t(name.size()));
            out.insert(out.end(), name.begin(), name.end());
            out.push_back(row.heath);
            out.push_back(row.wetland);
        }
        for (unsigned i = 0; i < blocks * blocks; ++i) {
            if (!reuse.empty() && !dirty[i]) {
                const auto runs = reuse[i];
                u32(runs.empty() ? 0u : side * side);
                if (!runs.empty())
                    out.insert(out.end(), runs.begin(), runs.end());
                continue;
            }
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
                if (m.Total() > 255 || std::any_of(m.index.begin(), m.index.end(), [&](auto id) {
                        return id >= rows.size();
                    }))
                    throw std::runtime_error("Invalid ecotope paint");
                for (b = a + 1; b < t.size() && t[b] == m; ++b) {
                }
                u32(uint32_t(b - a));
                out.insert(out.end(), m.index.begin(), m.index.end());
                out.insert(out.end(), m.weight.begin(), m.weight.end());
            }
        }
        return out;
    }

    // Metadata-only callers do not need to visit the tile stream.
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
        check(u32() == 0x324f4345u && u32() == blocks && u32() == side);
        const auto count = byte();
        check(count <= Capacity);
        EcotopeTable table;
        for (auto& id : table.foundation)
            id = byte();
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
        check(blocks <= 65535 && side <= 65535 && size_t(blocks) * blocks <= src.size() / 4);
        if constexpr (std::is_same_v<PutTile, RunIndex*>) {
            check(put != nullptr);
            put->assign(size_t(blocks) * blocks, {});
        }
        for (unsigned i = 0; i < blocks * blocks; ++i) {
            const unsigned n = u32();
            if (!n)
                continue;
            check(n == size_t(side) * side);
            constexpr bool indexed = std::is_same_v<PutTile, RunIndex*>;
            Tile t;
            if constexpr (!indexed)
                t.reserve(n);
            const auto start = src;
            unsigned remaining = n;
            while (remaining) {
                unsigned length = u32();
                check(length && length <= remaining);
                remaining -= length;
                EcotopeMix m;
                for (auto& id : m.index) {
                    id = byte();
                    check(id < count);
                }
                for (auto& w : m.weight)
                    w = byte();
                check(m.Total() <= 255);
                if constexpr (!indexed)
                    t.insert(t.end(), length, m);
            }
            if constexpr (indexed)
                (*put)[i] = start.first(start.size() - src.size());
            else if constexpr (!std::is_same_v<PutTile, std::nullptr_t>)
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

// Keep the original categorical paint alongside filtered material masks. Hold
// the pak alive or own one compressed copy for readers without a lifetime pin.
class EcotopePaint {
  public:
    EcotopeTable Load(std::span<const uint8_t> bytes,
                      unsigned blocks,
                      unsigned side,
                      std::shared_ptr<const void> pin = {}) {
        if (!pin) {
            auto copy = std::make_shared<std::vector<uint8_t>>(bytes.begin(), bytes.end());
            bytes = *copy;
            pin = std::move(copy);
        }
        EcotopeTable::RunIndex index;
        auto table = EcotopeTable::Decode(bytes, blocks, side, &index);
        storage_ = std::move(pin);
        tiles_ = std::move(index);
        blocks_ = blocks;
        side_ = side;
        return table;
    }

    // One nearest source texel. Do not interpolate ordinal IDs or infer them
    // from a blend which may belong to several different authored rows.
    EcotopeMix Sample(float u, float v) const {
        if (tiles_.empty() || !side_ || !(u >= 0 && u <= 1 && v >= 0 && v <= 1))
            return {};
        const unsigned width = blocks_ * side_;
        const auto x = std::min(unsigned(u * width), width - 1);
        const auto y = std::min(unsigned(v * width), width - 1);
        auto runs = tiles_[size_t(y / side_) * blocks_ + x / side_];
        auto pos = (y % side_) * side_ + x % side_;
        while (runs.size() >= 12) {
            const unsigned length = unsigned(runs[0]) | (unsigned(runs[1]) << 8) |
                                    (unsigned(runs[2]) << 16) | (unsigned(runs[3]) << 24);
            if (pos < length) {
                EcotopeMix mix;
                std::copy_n(runs.begin() + 4, 4, mix.index.begin());
                std::copy_n(runs.begin() + 8, 4, mix.weight.begin());
                return mix;
            }
            pos -= length;
            runs = runs.subspan(12);
        }
        return {};
    }

  private:
    std::shared_ptr<const void> storage_;
    EcotopeTable::RunIndex tiles_;
    unsigned blocks_ = 0, side_ = 0;
};
} // namespace tour::worldchannels
