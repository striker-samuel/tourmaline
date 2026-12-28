// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Offline placement hull asset. The renderer consumes finished indexed
// geometry. Only the baker needs placement, height field or tile data.
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <vector>

namespace tour::ray_hulls {
struct Point {
    float x, y, z;
};
struct Stats {
    uint32_t stamps{}, tiles{}, splitTiles{}, lower{}, upper{}, holes{}, triangles{};
};

struct Plan {
    int32_t lod{}, openings{15}, x{}, z{}, radius{7};
    static constexpr int Width = 32;
    bool valid() const {
        return lod >= 0 && lod <= 3 && openings >= 0 && openings <= 100 && radius >= 0 &&
               radius <= 32 && x >= -31250 && x <= 31250 && z >= -31250 && z <= 31250;
    }
    int side() const {
        return (2 * radius + 1) * Width;
    }
    bool operator==(const Plan&) const = default;
};

// Each range owns consecutive indices. Lower ranges precede upper
// ranges. Resolve mesh URIs in the destination world, never persist a
// renderer material index or a static heap address.
struct Range {
    std::string uri;
    uint32_t count{};
    bool upper{};
};
struct Asset {
    static constexpr uint32_t MaxVertices = 1u << 20;
    static constexpr uint32_t MaxIndices = 6 * MaxVertices;
    static constexpr uint32_t MaxRanges = 4096;
    static constexpr uint32_t MaxBytes = 48u << 20;
    Plan plan;
    Stats stats;
    std::vector<Point> vertices;
    std::vector<uint32_t> indices;
    std::vector<Range> ranges;
};

namespace wire {
struct Header {
    uint32_t magic, version, checksum;
    Plan plan;
    Stats stats;
    uint32_t vertices, indices, ranges;
};
static_assert(sizeof(Header) == 72 && sizeof(Point) == 12);
inline constexpr uint32_t Magic = 0x4c554852; // RHUL, little endian
inline uint32_t Checksum(std::span<const uint8_t> bytes) {
    uint32_t h = 2166136261u;
    for (const auto v : bytes.subspan(12))
        h = (h ^ v) * 16777619u;
    return h;
}
} // namespace wire

// Validate all offsets and indices before allocating GPU storage. A failed
// reload never modifies the caller's currently published bake.
inline bool Decode(std::span<const uint8_t> bytes, Asset& result) {
    wire::Header h{};
    if (bytes.size() < sizeof(h) || bytes.size() > Asset::MaxBytes)
        return false;
    std::memcpy(&h, bytes.data(), sizeof(h));
    // V1 is the original prism layout. V2 uses arbitrary shared triangles
    // in the same container. Keep strict legacy validation for old paks.
    const bool legacy = h.version == 1;
    const uint32_t unit = legacy ? 36u : 3u;
    if (h.magic != wire::Magic || (!legacy && h.version != 2) || !h.plan.valid() ||
        h.vertices > Asset::MaxVertices || h.indices > Asset::MaxIndices ||
        (legacy && (h.vertices % 8 || h.indices != h.vertices / 8 * 36)) ||
        (h.vertices == 0) != (h.indices == 0) || h.indices % unit ||
        h.stats.triangles != h.indices / 3 || !h.stats.stamps ||
        h.stats.splitTiles > h.stats.tiles || h.ranges > Asset::MaxRanges ||
        h.ranges > h.indices / unit || wire::Checksum(bytes) != h.checksum)
        return false;
    bytes = bytes.subspan(sizeof(h));
    Asset next;
    next.plan = h.plan;
    next.stats = h.stats;
    uint32_t left = h.indices;
    bool upper = false;
    for (uint32_t i = 0; i < h.ranges; ++i) {
        uint32_t record[3]{};
        if (bytes.size() < sizeof(record))
            return false;
        std::memcpy(record, bytes.data(), sizeof(record));
        bytes = bytes.subspan(sizeof(record));
        const auto [count, layer, length] = record;
        if (!count || count > left || count % unit || layer > 1 || (upper && !layer) ||
            length > 4096 || length > bytes.size())
            return false;
        upper = layer != 0;
        std::string uri(reinterpret_cast<const char*>(bytes.data()), length);
        if (uri.find('\0') != std::string::npos)
            return false;
        next.ranges.push_back({std::move(uri), count, upper});
        bytes = bytes.subspan(length);
        left -= count;
    }
    const size_t positions = sizeof(Point) * h.vertices;
    if (left || bytes.size() != positions + sizeof(uint32_t) * h.indices)
        return false;
    if (h.vertices) {
        next.vertices.resize(h.vertices);
        next.indices.resize(h.indices);
        std::memcpy(next.vertices.data(), bytes.data(), positions);
        std::memcpy(next.indices.data(), bytes.data() + positions, bytes.size() - positions);
        for (const auto& p : next.vertices)
            if (!(std::abs(p.x) < 1.1e6f && std::abs(p.y) < 1.1e6f && std::abs(p.z) < 1.1e6f))
                return false;
        for (auto index : next.indices)
            if (index >= h.vertices)
                return false;
    }
    result = std::move(next);
    return true;
}
} // namespace tour::ray_hulls
