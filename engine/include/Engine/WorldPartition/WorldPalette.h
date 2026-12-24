// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>
#include <string>
#include <string_view>

namespace tour::worldchannels {
enum class PaletteBank : uint32_t { Water, Shallows, Ground, Grass, Simulation };
// Shared mask components only. Biome names belong to EcotopeTable rows.
enum class PaletteKey : uint32_t { Base, Red, Blue };

// The RGB banks store sRGB bytes with a linear scalar in A. Simulation
// stores four independent linear UNORM8 fields. No extra per-texel lanes.
// The first three uint4 rows are keyed by mask component. The last contains
// three simulation words and a mask of the banks the world overrides.
struct WorldPalette {
    static constexpr std::array<std::string_view, 5> banks{"water",
                                                           "shallows",
                                                           "ground",
                                                           "grass",
                                                           "simulation"};
    static constexpr std::array<std::string_view, 3> keys{"base", "red", "blue"};
    // Import aliases only. Never expose the old sample's biome names as IDs.
    static constexpr unsigned Channel(std::string_view token) {
        constexpr std::array<std::string_view, 3> legacy{"meadow", "heath", "wetland"};
        for (unsigned i = 0; i < keys.size(); ++i)
            if (token == keys[i] || token == legacy[i])
                return i;
        return unsigned(keys.size());
    }
    // Extinction and ripple multipliers, dry roughness, blade height (m).
    static constexpr std::array<float, 5> range{4.f, 2.f, 1.f, 2.f, 1.f};
    std::array<uint32_t, 16> words{0x405f561eu,
                                   0x80698184u,
                                   0xe656967au,
                                   0x2e46b884u,
                                   0x405f561eu,
                                   0x80698184u,
                                   0xe65e96bfu,
                                   0x1f4898d8u,
                                   0x405f561eu,
                                   0x80698184u,
                                   0xb3506e48u,
                                   0x49619b41u,
                                   0x80ccbf80u,
                                   0x80e65940u,
                                   0x806699ffu,
                                   0u};
    bool operator==(const WorldPalette&) const = default;
    bool Active() const {
        return words[15] != 0;
    }
    void Reset(PaletteBank bank) {
        const WorldPalette defaults;
        for (unsigned k = 0; k < keys.size(); ++k) {
            const auto slot = Index(bank, PaletteKey(k));
            words[slot] = defaults.words[slot];
        }
        Enable(bank, false);
    }
    bool Valid() const {
        return (words[15] >> banks.size()) == 0;
    }
    bool Enabled(PaletteBank bank) const {
        return (words[15] & (1u << unsigned(bank))) != 0;
    }
    void Enable(PaletteBank bank, bool on = true) {
        const auto bit = 1u << unsigned(bank);
        words[15] = on ? words[15] | bit : words[15] & ~bit;
    }
    static constexpr unsigned Index(PaletteBank bank, PaletteKey key) {
        return bank == PaletteBank::Simulation ? 12 + unsigned(key)
                                               : 4 * unsigned(key) + unsigned(bank);
    }
    bool Varies(PaletteBank bank) const {
        return Enabled(bank) &&
               (words[Index(bank, PaletteKey::Base)] != words[Index(bank, PaletteKey::Red)] ||
                words[Index(bank, PaletteKey::Base)] != words[Index(bank, PaletteKey::Blue)]);
    }
    // Values here are display RGB in [0,1] and a scalar in authored units.
    // The simulation bank uses [moisture, fertility, traction, warmth].
    glm::vec4 Get(PaletteBank bank, PaletteKey key) const {
        const uint32_t w = words[Index(bank, key)];
        return glm::vec4(w & 255u,
                         (w >> 8) & 255u,
                         (w >> 16) & 255u,
                         float(w >> 24) * range[unsigned(bank)]) /
               255.f;
    }
    static bool Pack(PaletteBank bank, glm::vec4 v, uint32_t& packed) {
        v.w /= range[unsigned(bank)];
        uint32_t word = 0;
        for (int i = 0; i < 4; ++i) {
            if (!(v[i] >= 0.f && v[i] <= 1.f))
                return false;
            word |= uint32_t(v[i] * 255.f + .5f) << (8 * i);
        }
        packed = word;
        return true;
    }
    bool Set(PaletteBank bank, PaletteKey key, glm::vec4 v) {
        if (!Pack(bank, v, words[Index(bank, key)]))
            return false;
        Enable(bank);
        return true;
    }
    static glm::vec3 Weights(float heath, float wetland) {
        const float total = std::max(1.f, heath + wetland);
        return {std::max(0.f, 1.f - heath - wetland), heath / total, wetland / total};
    }
    // Blend in linear space exactly as the shader does. Table lookup avoids
    // repeating the sRGB transfer function for every simulation sample.
    glm::vec4 Blend(PaletteBank bank, glm::vec3 weights) const {
        static const auto linear = [] {
            std::array<float, 256> table{};
            for (unsigned i = 0; i < 256; ++i) {
                const float v = i / 255.f;
                table[i] = v <= .04045f ? v / 12.92f : std::pow((v + .055f) / 1.055f, 2.4f);
            }
            return table;
        }();
        glm::vec4 result(0);
        for (unsigned k = 0; k < 3; ++k) {
            if (weights[k] == 0.f)
                continue;
            const auto key = PaletteKey(k);
            auto v = Get(bank, key);
            if (bank != PaletteBank::Simulation) {
                const auto w = words[Index(bank, key)];
                for (int c = 0; c < 3; ++c)
                    v[c] = linear[(w >> (8 * c)) & 255u];
            }
            result += weights[k] * v;
        }
        return result;
    }
};
static_assert(sizeof(WorldPalette) == 64);

// Parse one terrain.meta row. An omitted bank keeps the legacy shader
// values. A partial bank inherits defaults for its other keys.
inline bool ParsePaletteValue(PaletteBank bank, std::string_view value, glm::vec4& v) {
    v = glm::vec4(0);
    int first = 0;
    if (bank != PaletteBank::Simulation) {
        if (value.size() < 8 || value[6] != ',')
            return false;
        uint32_t rgb = 0;
        const auto hex = std::from_chars(value.data(), value.data() + 6, rgb, 16);
        if (hex.ec != std::errc{} || hex.ptr != value.data() + 6)
            return false;
        v = glm::vec4(rgb >> 16, (rgb >> 8) & 255u, rgb & 255u, 0) / 255.f;
        value.remove_prefix(7);
        first = 3;
    }
    for (int i = first; i < 4; ++i) {
        auto field = std::from_chars(value.data(), value.data() + value.size(), v[i]);
        if (field.ec != std::errc{})
            return false;
        value.remove_prefix(size_t(field.ptr - value.data()));
        if (i < 3) {
            if (!value.starts_with(','))
                return false;
            value.remove_prefix(1);
        }
    }
    return value.empty();
}

inline bool ParsePaletteRow(WorldPalette& out,
                            uint32_t& seen,
                            std::string_view name,
                            std::string_view value) {
    using P = WorldPalette;
    const auto dot = name.find('.');
    if (dot == std::string_view::npos)
        return false;
    const auto b = std::find(P::banks.begin(), P::banks.end(), name.substr(0, dot));
    const auto k = P::Channel(name.substr(dot + 1));
    if (b == P::banks.end() || k == P::keys.size())
        return false;
    const auto bank = PaletteBank(b - P::banks.begin());
    const auto key = PaletteKey(k);
    const auto bit = 1u << P::Index(bank, key);
    if (seen & bit)
        return false;
    glm::vec4 v;
    if (!ParsePaletteValue(bank, value, v) || !out.Set(bank, key, v))
        return false;
    seen |= bit;
    return true;
}
inline std::string PaletteText(const WorldPalette& p, std::string_view eol = "\n") {
    std::string text;
    constexpr char digits[] = "0123456789ABCDEF";
    for (unsigned b = 0; b < p.banks.size(); ++b) {
        const auto bank = PaletteBank(b);
        if (!p.Enabled(bank))
            continue;
        for (unsigned k = 0; k < p.keys.size(); ++k) {
            const auto key = PaletteKey(k);
            text += "palette.";
            text += p.banks[b];
            text += '.';
            text += p.keys[k];
            text += '=';
            auto v = p.Get(bank, key);
            if (bank != PaletteBank::Simulation) {
                uint32_t word = p.words[p.Index(bank, key)];
                for (int c = 0; c < 3; ++c, word >>= 8) {
                    text += digits[(word >> 4) & 15];
                    text += digits[word & 15];
                }
                text += ',';
            }
            for (int i = bank == PaletteBank::Simulation ? 0 : 3; i < 4; ++i) {
                char number[48];
                const auto n = std::to_chars(number, number + sizeof(number), v[i]);
                text.append(number, n.ptr);
                if (i != 3)
                    text += ',';
            }
            text += eol;
        }
    }
    return text;
}
} // namespace tour::worldchannels
