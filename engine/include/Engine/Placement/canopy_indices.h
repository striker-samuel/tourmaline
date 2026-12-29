// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

#include "../../../shaders/terrain_snow.hlsli"
#include <Engine/Renderer/mesh.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <vector>

namespace tour {

// Prefix lengths in indices, relative to the unchanged surface.firstIndex.
// The full surface adds ground litter. All zeros means use the full draw.
struct CanopyIndexRanges {
    uint32_t permanent = 0;
    uint32_t sheltered = 0;
    uint32_t winter = 0;
    // Counts of whole meshlets, never offsets into the original index
    // stream. Zero means the layout did not prove prefix equivalence.
    std::array<uint32_t, 3> meshletEnds{};
};

namespace canopy {

// Match CrownSnowSolid, CrownLitter and CrownSnowLoad in terrain_snow.hlsli.
// Classify the GPU representation, including UV rounding at the open bounds.
enum class Part : uint8_t { Permanent, Sheltered, Exposed, Litter, Invalid };

inline Part Classify(uint32_t color, uint32_t uv) {
    const glm::vec4 c = glm::unpackUnorm4x8(color);
    if (snow::CrownLitter(c.b, c.a))
        return Part::Litter;
    if (c.a == 0.f && snow::CrownSnowSolid(c.a, glm::unpackHalf2x16(uv).x))
        return c.b >= .5f ? Part::Sheltered : Part::Exposed;
    return Part::Permanent;
}

// Source primitives can leave the single whole-mesh surface implicit.
inline bool SingleSurface(std::span<const Surface> surfaces, size_t indexCount) {
    return surfaces.empty() ||
           (surfaces.size() == 1 && surfaces[0].firstIndex == 0 && surfaces[0].baseVertex == 0 &&
            surfaces[0].indexCount == indexCount);
}

// Run only on vegetation after mesh optimization. Keep optimizer order
// inside each part, all vertex streams and the original draw range intact.
inline void Partition(MeshData& mesh) {
    auto& indices = mesh.indices;
    if (!mesh.skin.empty() || indices.empty() || indices.size() % 3 ||
        !SingleSurface(mesh.surfaces, indices.size()))
        return;

    std::vector<Part> parts;
    parts.reserve(mesh.vertices.size());
    bool tagged = false;
    for (const auto& v : mesh.vertices) {
        const auto part = Classify(smvk::vertexpack::PackColorUnorm8(v.color),
                                   smvk::vertexpack::PackUvHalf(v.texCoord));
        parts.push_back(part);
        tagged |= part != Part::Permanent;
    }
    if (!tagged)
        return;

    std::array<size_t, 4> offsets{};
    for (size_t i = 0; i < indices.size(); i += 3) {
        const auto a = indices[i], b = indices[i + 1], c = indices[i + 2];
        if (a >= parts.size() || b >= parts.size() || c >= parts.size() || parts[a] != parts[b] ||
            parts[a] != parts[c])
            return;
        offsets[size_t(parts[a])] += 3;
    }
    if (!offsets[0] || offsets[0] == indices.size())
        return;

    size_t cursor = 0;
    for (auto& offset : offsets) {
        const size_t count = offset;
        offset = cursor;
        cursor += count;
    }
    std::vector<uint32_t> sorted(indices.size());
    for (size_t i = 0; i < indices.size(); i += 3) {
        auto& dst = offsets[size_t(parts[indices[i]])];
        std::copy_n(indices.data() + i, 3, sorted.data() + dst);
        dst += 3;
    }
    indices.swap(sorted);
}

// Probe the tail first so ordinary meshes never pay for a full scan.
// Validate the exact same triangle order for pak, .geometry and glTF.
template <typename Classifier>
inline CanopyIndexRanges ReadRanges(std::span<const uint8_t> indices,
                                    size_t vertexCount,
                                    const Classifier& classify,
                                    const smvk::CookedMeshlets* meshlets = nullptr) {
    constexpr size_t triBytes = 3 * sizeof(uint32_t);
    if (indices.size() % triBytes || indices.size() < 2 * triBytes ||
        indices.size() / sizeof(uint32_t) > UINT32_MAX)
        return {};
    const auto triangle = [&](size_t offset) {
        uint32_t tri[3];
        std::memcpy(tri, indices.data() + offset, sizeof(tri));
        Part part = Part::Invalid;
        for (auto index : tri) {
            if (index >= vertexCount)
                return Part::Invalid;
            const auto next = classify(index);
            if (part != Part::Invalid && part != next)
                return Part::Invalid;
            part = next;
        }
        return part;
    };

    const size_t last = indices.size() - triBytes;
    const auto tail = triangle(last);
    if (tail == Part::Permanent || tail == Part::Invalid)
        return {};
    Part previous = Part::Permanent;
    CanopyIndexRanges ranges;
    for (size_t offset = 0; offset < indices.size(); offset += triBytes) {
        const auto part = offset == last ? tail : triangle(offset);
        if (part == Part::Invalid || part < previous)
            return {};
        previous = part;
        if (part == Part::Permanent)
            ranges.permanent += 3;
        if (part <= Part::Sheltered)
            ranges.sheltered += 3;
        if (part <= Part::Exposed)
            ranges.winter += 3;
    }
    if (!ranges.permanent)
        return {};
    if (meshlets && !meshlets->empty()) {
        // A valid cooked meshlet set may still interleave seasonal parts.
        // First check the cheap index lengths, then the part of each
        // unique vertex. A mixed layout keeps per-vertex filtering.
        const uint32_t ends[] = {ranges.permanent,
                                 ranges.sheltered,
                                 ranges.winter,
                                 uint32_t(indices.size() / sizeof(uint32_t))};
        std::array<uint32_t, 3> counts{};
        uint32_t tier = 0, consumed = 0, count = 0;
        for (const auto& m : meshlets->meshlets) {
            while (tier < 3 && consumed == ends[tier])
                counts[tier++] = count;
            if (!m.triangleCount || !m.vertexCount ||
                m.triangleCount > (ends[tier] - consumed) / 3 ||
                uint64_t(m.vertexOffset) + m.vertexCount > meshlets->vertices.size())
                return ranges;
            for (uint32_t j = 0; j < m.vertexCount; ++j) {
                const auto vertex = meshlets->vertices[m.vertexOffset + j];
                if (vertex >= vertexCount || classify(vertex) != Part(tier))
                    return ranges;
            }
            consumed += m.triangleCount * 3;
            ++count;
        }
        if (consumed == ends[3]) {
            while (tier < 3)
                counts[tier++] = count;
            ranges.meshletEnds = counts;
        }
    }
    return ranges;
}

// The packed streams in a pak can be unaligned.
inline CanopyIndexRanges ReadRanges(std::span<const uint8_t> shading,
                                    std::span<const uint8_t> indices,
                                    const smvk::CookedMeshlets* meshlets = nullptr) {
    constexpr size_t stride = sizeof(PackedVertexShading);
    if (shading.size() % stride)
        return {};
    return ReadRanges(
        indices,
        shading.size() / stride,
        [&](size_t i) {
            PackedVertexShading v;
            std::memcpy(&v, shading.data() + i * stride, sizeof(v));
            return Classify(v.color, v.uv);
        },
        meshlets);
}

template <typename T> inline std::span<const uint8_t> Bytes(std::span<const T> data) {
    return {reinterpret_cast<const uint8_t*>(data.data()), data.size_bytes()};
}

// Loose glTF has no packed stream to borrow. Round only the two shader
// inputs we need, in place, without allocating a second vertex buffer.
inline CanopyIndexRanges ReadRanges(const MeshData& data,
                                    const smvk::CookedMeshlets* meshlets = nullptr) {
    if (!data.skin.empty() || !SingleSurface(data.surfaces, data.indices.size()))
        return {};
    return ReadRanges(
        Bytes<uint32_t>(data.indices),
        data.vertices.size(),
        [&](size_t i) {
            const auto& v = data.vertices[i];
            return Classify(smvk::vertexpack::PackColorUnorm8(v.color),
                            smvk::vertexpack::PackUvHalf(v.texCoord));
        },
        meshlets);
}

} // namespace canopy
} // namespace tour
