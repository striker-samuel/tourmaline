// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <vector>

namespace tour::terrain_surfaces {

// A complete optional material set. Each RGBA8 image contains its entire mip
// chain, largest first. The overview covers the terrain. Layers repeat in
// metres in the same order as the three palette weights, then cliff rock.
inline constexpr char File[] = "surfaces.bin";
inline constexpr char Blob[] = "terrain/surfaces";
inline constexpr std::array<uint8_t, 4> Magic{'T', 'S', 'F', '1'};
// Alpine sets append the powder material pair and an RGBA cutout tuft atlas.
inline constexpr std::array<uint8_t, 4> AlpineMagic{'T', 'S', 'F', '2'};
// Woodland includes the alpine layers and a 4x4 atlas of 512px plants.
// Quadrants are pasture, forest, verge, wetland. No additional sampler.
inline constexpr std::array<uint8_t, 4> WoodlandMagic{'T', 'S', 'F', '3'};
// Riparian sets append a gravel material pair and a single R16_UNorm
// ribbon height image, using the same datum and range as the terrain.
inline constexpr std::array<uint8_t, 4> RiparianMagic{'T', 'S', 'F', '4'};
// Road sets append one packed soil material and a variable-height RG8
// atlas. Its first three page rows index the 625 x 625 world pages.
// A zero entry means untouched ground. See tools/island_roads.py.
inline constexpr std::array<uint8_t, 4> RoadMagic{'T', 'S', 'F', '5'};
inline constexpr unsigned RoadWidth = 2048, RoadPage = 64, RoadColumns = RoadWidth / RoadPage;
inline constexpr unsigned RoadGrid = 625, RoadTableRows = 3, RoadMaxRows = 128;
static_assert(RoadGrid * RoadGrid <= RoadWidth * RoadTableRows * RoadPage);
inline constexpr unsigned RiverAtlas = 2048;
inline constexpr unsigned WoodlandAtlas = 2048;
inline constexpr unsigned Overview = 2048;
inline constexpr unsigned Tile = 1024;
inline constexpr unsigned Layers = 4;
// The finest island cells are 7.8125 m across. Budget for a full
// circle at the 384 m slider limit, including dense near batches.
inline constexpr unsigned GrassCapacity = 12288; // terrain_push.hlsli
constexpr float GroundCardRadius(float scatterRadius) {
    return scatterRadius * .75f;
}

constexpr float ScatterDemand(float pitch, float distance2, bool rigid = false) {
    // At 7.8125 m pitch the last extra vegetation batch now dissolves at
    // 134 m. GrassRoot evaluates the same curve per root. Rigid sites
    // (shore gravel, rocks) keep their own lower density.
    float density = rigid ? 28.f / (1.f + distance2 / 55.f) : 40.f / (1.f + distance2 / 480.f);
    return std::clamp(pitch * pitch * density / 64.f, 1.f, 64.f);
}

// A 16x16 scatter grid leaves the upper bits of GrassBatch.cell free.
// Fade the fractional last batch before the CPU retires it. Keep the
// nearest complete layer intact even at the edge of the scatter radius.
constexpr uint32_t ScatterCell(uint32_t x, uint32_t z, unsigned batch, float demand) {
    const float growth = !batch ? 1.f : std::clamp(demand - float(batch), 0.f, 1.f);
    return x | (z << 4u) | (uint32_t(growth * 65535.f + .5f) << 8u);
}

// Reserve the upper half of the first-site word for rigid growth. Zero
// lets the task/vertex shader skip the new vegetation-only batches early.
constexpr uint32_t ScatterFirst(unsigned batch, float rigidDemand) {
    return (batch * 64u) | ((ScatterCell(0, 0, batch, rigidDemand) >> 8u) << 16u);
}

// One conservative rectangle per grass-atlas cell. Quantise the three
// margins down in units of 1/256 of the original quad. Leave the root
// fixed so lowering a card into the soil still hides its bottom edge.
// Zero means the original quad, including for a missing or empty mask.
using PlantMargins = std::array<uint32_t, 16>;
inline PlantMargins FitPlantCards(std::span<const uint8_t> rgba, unsigned grid) {
    PlantMargins result{};
    constexpr unsigned size = 512;
    const unsigned stride = size * grid;
    if ((grid != 2 && grid != 4) || rgba.size() < size_t(stride) * stride * 4)
        return result;
    for (unsigned i = 0; i < grid * grid; ++i) {
        const size_t origin = (i / grid * stride + i % grid) * size;
        unsigned left = size, right = size, top = size;
        for (unsigned y = 0; y < size; ++y) {
            const auto* row = rgba.data() + 4 * (origin + stride * y);
            unsigned x = 0;
            while (x < size && row[4 * x + 3] < 32)
                ++x;
            if (x == size)
                continue;
            left = std::min(left, x);
            top = std::min(top, y);
            x = size - 1;
            while (row[4 * x + 3] < 32)
                --x;
            right = std::min(right, size - 1 - x);
        }
        if (top == size)
            continue;
        // Six source texels for the sampler footprint and mip filtering.
        auto inset = [](unsigned n) { return n > 6 ? (n - 6) / 2 : 0u; };
        left = inset(left);
        right = inset(right);
        top = inset(top);
        // Keep the new width/height ratio between 5/8 and 1 times
        // the source ratio. Avoid turning isolated stalks into needles
        // or turning a short, wide frond into a horizontal sliver.
        top = std::min({top, left + right, 128u});
        const unsigned maxSides = 256 - ((256 - top) * 5 + 7) / 8;
        if (left + right > maxSides) {
            left = left * maxSides / (left + right);
            right = maxSides - left;
        }
        result[i] = left | (right << 8) | (top << 16);
    }
    return result;
}
static_assert(Tile == 2 * 512 && WoodlandAtlas == 4 * 512);

constexpr size_t ImageBytes(unsigned size) {
    size_t bytes = 0;
    for (; size; size >>= 1)
        bytes += size_t(size) * size * 4;
    return bytes;
}
// Keep the already-filtered alpha bytes from a contiguous RGBA mip tail.
// UVs and per-sprite gains must agree with the colour chain at each LOD.
inline std::vector<uint8_t> PlantAlpha(std::span<const uint8_t> rgba,
                                       unsigned atlas,
                                       unsigned side) {
    if (!side || side > atlas || (side & (side - 1)) || (atlas & (atlas - 1)) ||
        atlas > WoodlandAtlas || rgba.size() != ImageBytes(atlas))
        return {};
    auto tail = rgba.last(ImageBytes(side));
    std::vector<uint8_t> alpha(tail.size() / 4);
    for (size_t i = 0; i < alpha.size(); ++i)
        alpha[i] = tail[i * 4 + 3];
    return alpha;
}

inline constexpr size_t Bytes = Magic.size() + ImageBytes(Overview) + Layers * 2 * ImageBytes(Tile);
inline constexpr size_t AlpineBytes = Bytes + 3 * ImageBytes(Tile);
inline constexpr size_t WoodlandBytes = Bytes + 2 * ImageBytes(Tile) + ImageBytes(WoodlandAtlas);
inline constexpr size_t RiparianBytes =
    WoodlandBytes + 2 * ImageBytes(Tile) + 2 * RiverAtlas * RiverAtlas;
inline constexpr size_t RoadOffset = RiparianBytes + ImageBytes(Tile);
inline constexpr size_t RoadRowBytes = 2 * RoadWidth * RoadPage;
constexpr unsigned RoadHeight(size_t bytes, size_t offset = RoadOffset) {
    if (bytes < offset + (RoadTableRows + 1) * RoadRowBytes ||
        bytes > offset + RoadMaxRows * RoadRowBytes || (bytes - offset) % RoadRowBytes)
        return 0;
    return unsigned((bytes - offset) / RoadRowBytes) * RoadPage;
}
// TSF6 extends the road set with one little-endian word after the magic.
// Each pair of bits selects 1024, 2048 or 4096 for one material pair
// (pasture, sand, woodland, cliff, snow). Overview, plants, road and
// gravel keep their own dimensions. Colour and relief always match.
inline constexpr std::array<uint8_t, 4> DetailMagic{'T', 'S', 'F', '6'};
// TSF7 adds a 2x2 sheet of folded cutouts immediately before the road table.
inline constexpr std::array<uint8_t, 4> GroundCardMagic{'T', 'S', 'F', '7'};
inline constexpr unsigned GroundCardEdge = 512;
inline constexpr unsigned DetailLayers = Layers + 1;
inline constexpr size_t DetailHeader = 8;
struct SurfaceLayout {
    size_t header = Magic.size();
    size_t roadOffset = RoadOffset;
    unsigned roadHeight = 0;
    uint32_t sizes = 0;
    bool groundCards = false;

    constexpr unsigned Edge(unsigned layer) const {
        return Tile << ((sizes >> (layer * 2)) & 3u);
    }
};

// Check the complete mip-chain lengths before allocating or walking any
// layer. The same layout drives editor import, package validation and GPU
// upload. A dense set must not be mistaken for a taller road atlas.
inline bool Describe(std::span<const uint8_t> header, size_t bytes, SurfaceLayout& out) {
    out = {};
    if (header.size() < Magic.size() || bytes < Magic.size())
        return false;
    const auto is = [&](const auto& magic) {
        return std::equal(magic.begin(), magic.end(), header.begin());
    };
    out.groundCards = is(GroundCardMagic);
    if (out.groundCards || is(DetailMagic)) {
        if (out.groundCards)
            out.roadOffset += ImageBytes(GroundCardEdge);
        if (header.size() < DetailHeader)
            return false;
        out.header = DetailHeader;
        out.sizes = uint32_t(header[4]) | (uint32_t(header[5]) << 8);
        if ((out.sizes >> (2 * DetailLayers)) || header[6] || header[7])
            return false;
        out.roadOffset += DetailHeader - Magic.size();
        for (unsigned i = 0; i < DetailLayers; ++i) {
            const unsigned size = out.Edge(i);
            if (size > 4096)
                return false;
            out.roadOffset += 2 * (ImageBytes(size) - ImageBytes(Tile));
        }
    } else if (!is(RoadMagic)) {
        return (bytes == Bytes && is(Magic)) || (bytes == AlpineBytes && is(AlpineMagic)) ||
               (bytes == WoodlandBytes && is(WoodlandMagic)) ||
               (bytes == RiparianBytes && is(RiparianMagic));
    }
    out.roadHeight = RoadHeight(bytes, out.roadOffset);
    return out.roadHeight != 0;
}

inline bool Valid(std::span<const uint8_t> data, SurfaceLayout& layout) {
    if (!Describe(data, data.size(), layout))
        return false;
    if (const unsigned rows = layout.roadHeight / RoadPage) {
        const auto* table = data.data() + layout.roadOffset;
        for (size_t i = 0; i < RoadGrid * RoadGrid; ++i) {
            const unsigned slot = unsigned(table[2 * i]) | (unsigned(table[2 * i + 1]) << 8);
            if (slot && (slot < RoadTableRows * RoadColumns || slot >= rows * RoadColumns))
                return false;
        }
    }
    return true;
}

inline bool Valid(std::span<const uint8_t> data) {
    SurfaceLayout layout;
    return Valid(data, layout);
}

// The editor and cooker read identical source bytes. Absence selects the
// procedural terrain materials. A malformed authored set must fail loudly.
inline bool Read(const std::filesystem::path& directory, std::vector<uint8_t>& out) {
    out.clear();
    auto path = directory / File;
    std::error_code ec;
    if (!std::filesystem::exists(path, ec))
        return !ec;
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    const auto length = in.tellg();
    std::array<uint8_t, DetailHeader> header{};
    SurfaceLayout layout;
    if (!in || length < std::streamoff(header.size()))
        return false;
    in.seekg(0);
    if (!in.read(reinterpret_cast<char*>(header.data()), header.size()) ||
        !Describe(header, static_cast<size_t>(length), layout))
        return false;
    in.seekg(0);
    out.resize(static_cast<size_t>(length));
    return in.read(reinterpret_cast<char*>(out.data()), std::streamsize(out.size())) && Valid(out);
}

} // namespace tour::terrain_surfaces
