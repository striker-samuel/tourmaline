// SPDX-License-Identifier: MIT
#pragma once
#include <Engine/GI/ddgi_page.h>
#include <array>
#include <bit>
#include <cmath>

namespace tour::gi::far_ddgi {

// Low-frequency copy of the outermost pages. Only the cooker projects
// directional bins. The client validates the original page fingerprints,
// builds an address table and copies whole records. A missing page stays
// missing. This is never a substitute for an unbaked cell.
using Header = smvk::ddgi::BakePageHeader;
constexpr uint32_t Level = 3, AxisCount = 6, MaxPages = 464;
constexpr uint32_t Probes = kDdgiPageDim * kDdgiPageDim * kDdgiPageDim;
struct Probe {
    float offset[3];
    uint32_t valid;
    uint32_t visibility[AxisCount];
    uint32_t irradiance[SolarKeyCount][AxisCount];
};
static_assert(sizeof(Probe) == 280 && offsetof(Probe, irradiance) == 40);
constexpr size_t RecordBytes = sizeof(Header) + Probes * sizeof(Probe);
constexpr uint32_t Magic = 0x31464744; // DGF1
struct Index {
    int32_t x, y, z;
    uint32_t word;
};
static_assert(sizeof(Index) == 16 && RecordBytes * MaxPages + 2048 * sizeof(Index) < (64u << 20));

// The four equal-weight octahedral taps at each cardinal axis. Mirrored
// seams on the equator and the four -Z corners match DdgiOctTap.
constexpr std::array<unsigned, 4> Axis(unsigned axis, unsigned n) {
    unsigned a = n / 2 - 1, b = n / 2;
    if (axis < 2) {
        const auto x = (axis & 1) ? n - 1 : 0;
        return {a * n + x, b * n + x, a * n + x, b * n + x};
    }
    if (axis < 4) {
        const auto y = (axis & 1) ? n * (n - 1) : 0;
        return {y + a, y + b, y + a, y + b};
    }
    if (axis == 4)
        return {0, n - 1, n * (n - 1), n * n - 1};
    return {a * n + a, a * n + b, b * n + a, b * n + b};
}

// RGB9E5 with a four-stop scale for physical sunlight. Decode with
// mantissa * exp2(exponent - 20). Clamp both tails before conversion.
inline uint32_t PackLight(float r, float g, float b) {
    const auto maximum = std::max({r, g, b});
    if (!(maximum > 0) || !std::isfinite(maximum))
        return 0;
    const auto exponent = std::clamp(std::ilogb(maximum) + 12, 0, 31);
    const auto factor = std::ldexp(1.f, 20 - exponent);
    auto quant = [factor](float x) {
        return uint32_t(std::clamp(std::max(0.f, x) * factor + .5f, 0.f, 511.f));
    };
    return quant(r) | (quant(g) << 9) | (quant(b) << 18) | (uint32_t(exponent) << 27);
}

template <class T> inline T Read(const uint8_t* src) {
    T value;
    std::memcpy(&value, src, sizeof(value));
    return value;
}

// Records are aligned only to a byte in the source pak.
inline bool Append(std::vector<uint8_t>& out,
                   const Header& h,
                   const uint8_t* irr,
                   const uint8_t* dist) {
    if (!DdgiPageLayoutMatches(h) || DdgiPageCascade(h) != Level || !irr || !dist ||
        out.size() >= sizeof(Magic) + MaxPages * RecordBytes)
        return false;
    if (out.empty()) {
        out.resize(sizeof(Magic));
        std::memcpy(out.data(), &Magic, sizeof(Magic));
    }
    const size_t start = out.size();
    out.resize(start + RecordBytes);
    std::memcpy(out.data() + start, &h, sizeof(h));
    auto* dst = out.data() + start + sizeof(h);
    for (uint32_t i = 0; i < Probes; ++i) {
        Probe p{};
        std::memcpy(p.offset,
                    irr + (i * smvk::ddgi::kIrrStride + smvk::ddgi::kIrrBins) *
                              sizeof(smvk::ddgi::Irradiance),
                    sizeof(p.offset));
        for (unsigned a = 0; a < AxisCount; ++a) {
            float mean = 0, second = 0;
            for (auto tap : Axis(a, smvk::ddgi::kDistanceResolution)) {
                auto sample = Read<smvk::ddgi::DistanceMoments>(
                    dist +
                    (i * smvk::ddgi::kDistanceBins + tap) * sizeof(smvk::ddgi::DistanceMoments));
                mean += .25f * sample.mean;
                second += .25f * sample.second;
            }
            const float range = 4.f * h.spacing;
            auto quant = [](float x) {
                return uint32_t(std::min(1.f, std::max(0.f, x)) * 65535.f + .5f);
            };
            p.visibility[a] = quant(mean / range) | (quant(second / (range * range)) << 16);
            for (unsigned k = 0; k < (h.Solar() ? SolarKeyCount : 1u); ++k) {
                float rgb[3]{};
                for (auto tap : Axis(a, smvk::ddgi::kIrrResolution)) {
                    const auto idx = (k * Probes + i) * smvk::ddgi::kIrrStride + tap;
                    auto s =
                        Read<smvk::ddgi::Irradiance>(irr + idx * sizeof(smvk::ddgi::Irradiance));
                    if (s.valid > 0) {
                        p.valid |= 1u << a;
                        for (unsigned c = 0; c < 3; ++c)
                            rgb[c] += .25f * s.rgb[c];
                    }
                }
                p.irradiance[k][a] = PackLight(rgb[0], rgb[1], rgb[2]);
            }
        }
        std::memcpy(dst + i * sizeof(Probe), &p, sizeof(p));
    }
    return true;
}

inline uint32_t Hash(int32_t x, int32_t y, int32_t z) {
    return uint32_t(x) * 73856093u ^ uint32_t(y) * 19349663u ^ uint32_t(z) * 83492791u;
}

// Offsets are rebuilt locally. Untrusted file data never supplies an
// address or probe stride. Probe 0 starts after its original bake header.
template <class Validated>
inline std::vector<Index> BuildIndex(std::span<const uint8_t> bytes, Validated validated) {
    if (bytes.size() <= sizeof(Magic) || Read<uint32_t>(bytes.data()) != Magic ||
        (bytes.size() - sizeof(Magic)) % RecordBytes)
        return {};
    const size_t pages = (bytes.size() - sizeof(Magic)) / RecordBytes;
    if (pages > MaxPages)
        return {};
    std::vector<Index> index(std::bit_ceil(4 * pages));
    const auto mask = index.size() - 1;
    size_t accepted = 0;
    for (size_t i = 0; i < pages; ++i) {
        const size_t offset = sizeof(Magic) + i * RecordBytes;
        auto h = Read<Header>(bytes.data() + offset);
        if (h.magic != Header::kMagic || !DdgiPageLayoutMatches(h) || DdgiPageCascade(h) != Level)
            return {};
        if (!validated(h))
            continue;
        size_t slot = Hash(h.keyX, h.keyY, h.keyZ) & mask;
        while (index[slot].word) {
            auto& prev = index[slot];
            if (prev.x == h.keyX && prev.y == h.keyY && prev.z == h.keyZ)
                return {};
            slot = (slot + 1) & mask;
        }
        index[slot] = {h.keyX,
                       h.keyY,
                       h.keyZ,
                       uint32_t((index.size() * sizeof(Index) + offset + sizeof(h)) / 4)};
        ++accepted;
    }
    if (!accepted)
        index.clear();
    return index;
}
} // namespace tour::gi::far_ddgi
