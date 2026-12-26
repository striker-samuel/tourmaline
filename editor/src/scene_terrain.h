// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Rendergraph/terrain_height_edit.h>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace editor {
namespace ecotope {
struct PlacementPreview;
}
struct TerrainChange {
    uint32_t index;
    uint16_t before, after;
    bool hadOverride;
};

struct SceneTerrain {
    std::string guid, name;
    std::filesystem::path directory;
    std::vector<uint64_t> maskRevisions;
    std::shared_ptr<ecotope::PlacementPreview> placement;
    glm::vec2 samplePoint{};
    uint32_t width = 0;
    bool ready = false;
    std::optional<float> water;
    std::map<uint32_t, uint16_t> edited, before;
    // Rendering and the map consume changes on independent schedules.
    tour::terrain_lod::HeightEdit dirtyHeights, mapHeights;
    uint64_t heightRevision{};
    uint16_t paint(smvk::terrain::TerrainHField& field, uint32_t index, uint16_t value) {
        const auto old = set(field, index, value);
        if (old != value) {
            dirtyHeights.include(index % width, index / width);
            mapHeights.include(index % width, index / width);
            ++heightRevision;
        }
        return old;
    }
    float flatten = 0;
    bool loaded() const {
        return ready;
    }

    static float sculptRadius(const smvk::terrain::TerrainMeta& m, float requested) {
        // At least the nearest sample even at a cell corner. Use this same
        // footprint for the cursor, spacing and the actual dab.
        return std::max(requested, .8f * (m.hTileSize / m.hRes));
    }
    // Only the editor's owned, unpaged TRM3 source can be painted.
    static uint16_t set(smvk::terrain::TerrainHField& f, uint32_t index, uint16_t value) {
        const auto n = f.tilesPerAxis(), r = f.meta.hRes;
        const auto x = index % (n * r), z = index / (n * r);
        auto& bytes = f.tiles[(z / r) * n + x / r];
        const size_t pixel = (z % r) * r + x % r;
        const auto old = f.meta.ReadHeight(bytes.data(), pixel);
        bytes[pixel * 2] = uint8_t(value);
        bytes[pixel * 2 + 1] = uint8_t(value >> 8);
        return old;
    }

    // A small pointer delta across a silhouette can put the next hit
    // kilometres beyond a ridge. Avoid painting hidden ground between
    // the hits without imposing a speed limit on a visible stroke.
    static bool crossesRidge(const smvk::terrain::TerrainHField& f,
                             glm::vec3 eye,
                             glm::vec2 last,
                             glm::vec2 hit,
                             float radius) {
        const auto delta = hit - last;
        if (glm::dot(delta, delta) <= 4 * radius * radius)
            return false;
        const auto mid = (last + hit) * .5f;
        const glm::vec3 toGround =
            glm::vec3(mid.x, smvk::terrain::SampleHeight(f, mid.x, mid.y), mid.y) - eye;
        const float distance = glm::length(toGround);
        glm::vec3 blocker;
        return distance > radius &&
               intersect(f, eye, toGround / distance, distance - radius, blocker);
    }

    // Clip first so a near-horizontal ray never marches beyond the map.
    static bool intersect(const smvk::terrain::TerrainHField& f,
                          glm::vec3 origin,
                          glm::vec3 ray,
                          float limit,
                          glm::vec3& point) {
        const auto& m = f.meta;
        const glm::vec3 lo(m.originX, m.baseY, m.originZ);
        const glm::vec3 hi = lo + glm::vec3(m.worldSize, m.range, m.worldSize);
        float start = 0;
        for (int i = 0; i < 3; ++i) {
            if (!std::isfinite(origin[i]) || !std::isfinite(ray[i]))
                return false;
            if (std::abs(ray[i]) < 1e-7f) {
                if (origin[i] < lo[i] || origin[i] > hi[i])
                    return false;
                continue;
            }
            float a = (lo[i] - origin[i]) / ray[i], b = (hi[i] - origin[i]) / ray[i];
            start = std::max(start, std::min(a, b));
            limit = std::min(limit, std::max(a, b));
        }
        if (start > limit)
            return false;
        auto above = [&](float t) {
            const auto p = origin + t * ray;
            return p.y - smvk::terrain::SampleHeight(f, p.x, p.z);
        };
        const float span = (limit - start) * std::max(std::abs(ray.x), std::abs(ray.z));
        const int steps = std::max(1, int(std::ceil(2 * span * m.hRes / m.hTileSize)));
        float a = start, prev = above(a);
        for (int i = 1; i <= steps; ++i) {
            float b = std::lerp(start, limit, float(i) / steps);
            const float d = above(b);
            if (prev >= 0 && d <= 0) {
                for (int j = 0; j < 14; ++j) {
                    const float mid = (a + b) * .5f;
                    if (above(mid) > 0)
                        a = mid;
                    else
                        b = mid;
                }
                point = origin + ray * b;
                point.y = smvk::terrain::SampleHeight(f, point.x, point.z);
                return true;
            }
            prev = d;
            a = b;
        }
        return false;
    }
};
} // namespace editor
