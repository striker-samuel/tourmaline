// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// The cooker stores this as an uncompressed SMPA terrain page. The page CRC
// covers the complete mesh. Consumers borrow the two final byte ranges and
// never sample tiles, tessellate or sort primitives.
#include <Engine/Renderer/ray_hull_asset.h>
#include <array>
#include <memory>

namespace tour::ray_hulls {
inline constexpr char GroundPath[] = "terrain/rt/ground";
struct GroundHeader {
    static constexpr uint32_t Magic = 0x31475254; // TRG1
    // A complete uniform page at the cap takes 225 MiB plus its last
    // vertex row and column. The common geometry upload (including its
    // unused 16-byte shading stream) fits the 512 MiB staging tier.
    static constexpr uint32_t Limit = 2560;
    uint32_t magic = Magic;
    uint32_t quads = 0;
    std::array<uint32_t, 3> counts{}; // index counts in ground palette order
};
static_assert(sizeof(GroundHeader) == 20 && sizeof(Point) == 12);
inline constexpr size_t MaxGroundBytes =
    sizeof(GroundHeader) + sizeof(Point) * (GroundHeader::Limit + 1) * (GroundHeader::Limit + 1) +
    sizeof(uint32_t) * 6 * GroundHeader::Limit * GroundHeader::Limit;

struct GroundView {
    GroundHeader header;
    std::span<const uint8_t> positions, indices;
};

// Entries may start at arbitrary byte offsets. Check each range before
// any GPU allocation. A field made entirely of holes is a valid result.
inline bool ReadGround(std::span<const uint8_t> bytes, GroundView& view) {
    GroundHeader h;
    if (bytes.size() < sizeof(h) || bytes.size() > MaxGroundBytes)
        return false;
    std::memcpy(&h, bytes.data(), sizeof(h));
    if (h.magic != GroundHeader::Magic || !h.quads || h.quads > GroundHeader::Limit)
        return false;
    bytes = bytes.subspan(sizeof(h));
    const auto row = h.quads + 1;
    const auto vertices = row * row;
    uint32_t indices = 0;
    for (const auto count : h.counts) {
        if (count % 6 || count > h.quads * h.quads * 6 - indices)
            return false;
        indices += count;
    }
    const size_t positions = sizeof(Point) * vertices;
    if (bytes.size() != positions + sizeof(uint32_t) * indices)
        return false;
    for (uint32_t i = 0; i < vertices; ++i) {
        Point v;
        std::memcpy(&v, bytes.data() + sizeof(v) * i, sizeof(v));
        if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z))
            return false;
    }
    for (uint32_t i = 0; i < indices; i += 6) {
        uint32_t q[6];
        std::memcpy(q, bytes.data() + positions + sizeof(uint32_t) * i, sizeof(q));
        const auto a = q[0];
        if (a >= vertices - row || a % row == h.quads || q[1] != a + row || q[2] != a + 1 ||
            q[3] != q[2] || q[4] != q[1] || q[5] != a + row + 1)
            return false;
    }
    view = {h, bytes.first(positions), bytes.subspan(positions)};
    return true;
}

// The page borrows a verified range of a pinned image or owns a single
// copy for an unpinned reader and an editor preview.
class GroundPage {
    std::shared_ptr<const void> storage;
    GroundView view;
    // The verified SMPA entry CRC, or its exact equivalent at editor bake
    // time. Reuse it for DDGI instead of hashing the whole page per cell.
    uint32_t crc = 0;
    GroundPage() = default;

  public:
    static std::shared_ptr<const GroundPage> Open(std::span<const uint8_t> data,
                                                  std::shared_ptr<const void> pin,
                                                  uint32_t contentCrc) {
        if (!pin)
            return {};
        auto page = std::shared_ptr<GroundPage>(new GroundPage);
        if (!ReadGround(data, page->view))
            return {};
        page->storage = std::move(pin);
        page->crc = contentCrc;
        return page;
    }
    static std::shared_ptr<const GroundPage> Own(std::vector<uint8_t> bytes, uint32_t contentCrc) {
        auto pin = std::make_shared<const std::vector<uint8_t>>(std::move(bytes));
        return Open(*pin, pin, contentCrc);
    }
    uint32_t contentCrc() const {
        return crc;
    }
    const GroundView& mesh() const {
        return view;
    }
};
} // namespace tour::ray_hulls
