// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include "editor_mask_revision.h"
#include <Engine/Rendergraph/terrain_height_edit.h>
#include <Engine/WorldPartition/ChannelResolution.h>
#include <algorithm>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <vector>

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
    std::vector<ecotope::MaskRevision> maskRevisions;
    uint64_t maskDocument = 0, maskSerial = 0;
    tour::worldchannels::ResolutionProfile maskProfile{};
    std::shared_ptr<ecotope::PlacementPreview> placement;
    glm::vec2 samplePoint{};
    uint32_t width = 0;
    bool ready = false;
    bool rebuildRoads = false;
    std::optional<float> water;
    // Recovery serializes the whole sparse height layer after every gesture.
    // Keep it in the document's row-major order. Only the current stroke
    // needs keyed insertion for revisiting a sample.
    using Sample = std::pair<uint32_t, uint16_t>;
    std::vector<Sample> edited;
    std::map<uint32_t, uint16_t> before;

    bool hasOverride(uint32_t index) const {
        const auto it = std::lower_bound(
            edited.begin(), edited.end(), index, [](const Sample& item, uint32_t key) {
                return item.first < key;
            });
        return it != edited.end() && it->first == index;
    }

    // Both the original patch (from before) and undo/redo retain unique,
    // ascending sample indices. Merge once, never shift the tail per dab.
    void applyOverrides(std::span<const TerrainChange> patch, bool forward) {
        if (patch.empty())
            return;
        // Repainting existing samples changes no keys in either direction.
        // Seek once, then walk only the affected range without rebuilding edited.
        if (std::all_of(patch.begin(), patch.end(), [](const TerrainChange& delta) {
                return delta.hadOverride;
            })) {
            auto pos =
                std::lower_bound(edited.begin(),
                                 edited.end(),
                                 patch.front().index,
                                 [](const Sample& item, auto key) { return item.first < key; });
            size_t matched = 0;
            for (const auto& delta : patch) {
                while (pos != edited.end() && pos->first < delta.index)
                    ++pos;
                if (pos == edited.end() || pos->first != delta.index)
                    break;
                pos->second = forward ? delta.after : delta.before;
                ++pos;
                ++matched;
            }
            if (matched == patch.size())
                return;
        }
        std::vector<Sample> next;
        next.reserve(edited.size() + (forward ? patch.size() : 0));
        auto it = edited.begin();
        for (auto& delta : patch) {
            while (it != edited.end() && it->first < delta.index)
                next.push_back(*it++);
            if (it != edited.end() && it->first == delta.index)
                ++it;
            if (forward || delta.hadOverride)
                next.emplace_back(delta.index, forward ? delta.after : delta.before);
        }
        next.insert(next.end(), it, edited.end());
        edited.swap(next);
    }

    // Rendering and the map consume changes on independent schedules.
    tour::terrain_lod::HeightEdit dirtyHeights, mapHeights;
    uint64_t heightRevision{};
    size_t lastStrokeSamples{}, lastStrokeRaised{};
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

    // The undo map preserves the first value even when a dab revisits a
    // texel. Draw a bounded sample of large patches, with no second map.
    template <class Visit>
    void visitStrokeChanges(const smvk::terrain::TerrainHField& field, Visit visit) const {
        if (before.empty() || !width || width != field.tilesPerAxis() * field.meta.hRes)
            return;
        const auto& m = field.meta;
        const float spacing = m.hTileSize / m.hRes;
        const float quantum = m.range / 65535.f;
        constexpr size_t budget = 4096;
        const auto stride = (before.size() + budget - 1) / budget;
        size_t skip = 0;
        for (const auto& [index, original] : before) {
            if (skip) {
                --skip;
                continue;
            }
            skip = stride - 1;
            const auto x = index % width, z = index / width;
            const int live = int(std::lround(65535.f * smvk::terrain::GlobalH01At(field, x, z)));
            if (live != original)
                visit(glm::vec3(m.originX + (x + .5f) * spacing,
                                m.baseY + live * quantum,
                                m.originZ + (z + .5f) * spacing),
                      m.baseY + original * quantum,
                      live - original);
        }
    }

    // Use the sparse undo patch to pick against the terrain as it was
    // at press. Otherwise a raised dab moves the next hit toward the eye
    // even when the pointer has not moved. Keep live height sampling for
    // the brush outline, sculpt operations and unrelated picks.
    static float pickHeight(const smvk::terrain::TerrainHField& f,
                            float x,
                            float z,
                            const SceneTerrain* stroke) {
        if (!stroke || stroke->before.empty())
            return smvk::terrain::SampleHeight(f, x, z);
        const auto old = [stroke](const auto& field, int32_t ix, int32_t iz) {
            const int end = int(stroke->width) - 1;
            const uint32_t key =
                uint32_t(std::clamp(iz, 0, end)) * stroke->width + uint32_t(std::clamp(ix, 0, end));
            const auto it = stroke->before.find(key);
            return it == stroke->before.end() ? smvk::terrain::GlobalH01At(field, ix, iz)
                                              : it->second * (1.f / 65535.f);
        };
        return f.meta.baseY + smvk::terrain::SampleH01With(f, x, z, old) * f.meta.range;
    }

    // A small pointer delta across a silhouette can put the next hit
    // kilometres beyond a ridge. Avoid painting hidden ground between
    // the hits without imposing a speed limit on a visible stroke.
    static bool crossesRidge(const smvk::terrain::TerrainHField& f,
                             glm::vec3 eye,
                             glm::vec2 last,
                             glm::vec2 hit,
                             float radius,
                             const SceneTerrain* stroke = nullptr) {
        const auto delta = hit - last;
        if (glm::dot(delta, delta) <= 4 * radius * radius)
            return false;
        const auto mid = (last + hit) * .5f;
        const glm::vec3 toGround =
            glm::vec3(mid.x, pickHeight(f, mid.x, mid.y, stroke), mid.y) - eye;
        const float distance = glm::length(toGround);
        glm::vec3 blocker;
        return distance > radius &&
               intersect(f, eye, toGround / distance, distance - radius, blocker, stroke);
    }

    // Clip first so a near-horizontal ray never marches beyond the map.
    static bool intersect(const smvk::terrain::TerrainHField& f,
                          glm::vec3 origin,
                          glm::vec3 ray,
                          float limit,
                          glm::vec3& point,
                          const SceneTerrain* stroke = nullptr) {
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
            return p.y - pickHeight(f, p.x, p.z, stroke);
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
                point.y = pickHeight(f, point.x, point.z, stroke);
                return true;
            }
            prev = d;
            a = b;
        }
        return false;
    }
};
} // namespace editor
