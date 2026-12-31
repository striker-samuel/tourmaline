// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <glm/glm.hpp>
#include <span>

namespace tour::shadow_pages {
// The existing four directional raster views serve three independent detail
// pages plus an always resident coarse map. Page keys are signed light-space
// coordinates, not indices into the small, moving request histogram.
enum class Mode : uint32_t { Cascades, Camera, Feedback };
constexpr int Side = 16;
constexpr int Bins = Side * Side;
constexpr int Slots = 3;
// Reserve 1/32 of each physical tile at either edge. A page therefore
// advances exactly 15/16 of a tile. Adjacent PCF grids align at every
// supported atlas resolution, even when crossing from a negative key.
constexpr float Guard = 1.f / 30.f;
struct Request {
    glm::ivec2 origin{};
    uint64_t epoch = 0, frame = 0;
    bool enabled = false;
};
struct Entry {
    glm::ivec2 page{};
    float blend = 0;
    bool valid = false;
};
struct Table {
    std::array<Entry, Slots> entries{};
    std::array<uint32_t, Bins> hits{};
    Request completed{}, request{};
    glm::vec3 right{}, up{}, axis{};
    float pitch = 0;
    uint64_t epoch = 1;
    Mode mode = Mode::Cascades;
    uint32_t matched = 0, samples = 0, covered = 0;
    bool feedback = false;

    void Reset() {
        const auto next = epoch + 1;
        *this = {};
        epoch = next;
    }
    void Accept(Request source, std::span<const uint32_t, Bins> histogram) {
        if (source.enabled && source.epoch == epoch && source.frame >= completed.frame) {
            completed = source;
            std::copy(histogram.begin(), histogram.end(), hits.begin());
        }
    }
    glm::vec2 Address(glm::vec3 p) const {
        return glm::vec2(glm::dot(right, p), glm::dot(up, p)) / pitch;
    }
    void Select(Mode next,
                glm::vec3 light,
                glm::vec3 focus,
                float metres,
                uint64_t frame,
                bool cut,
                float seconds) {
        light = glm::normalize(light);
        if (cut || next != mode || pitch != metres || axis != light)
            Reset();
        mode = next;
        pitch = metres;
        axis = light;
        const glm::vec3 vertical =
            std::abs(light.y) > .99f ? glm::vec3(0, 0, 1) : glm::vec3(0, 1, 0);
        right = glm::normalize(glm::cross(light, vertical));
        up = glm::cross(right, light);
        const glm::vec2 uv = Address(focus);
        const auto anchor = glm::ivec2(glm::floor(uv));
        request = {anchor - glm::ivec2(Side / 2), epoch, frame, mode == Mode::Feedback};
        feedback = request.enabled && completed.enabled && completed.epoch == epoch &&
                   frame >= completed.frame && frame - completed.frame <= 6 &&
                   glm::all(glm::lessThanEqual(glm::abs(completed.origin - request.origin),
                                               glm::ivec2(2)));
        matched = samples = covered = 0;
        if (feedback)
            for (auto v : hits)
                samples += v;
        feedback &= samples > 0;
        const auto count = [&](glm::ivec2 key) -> uint32_t {
            const auto cell = key - completed.origin;
            if (!feedback || cell.x < 0 || cell.y < 0 || cell.x >= Side || cell.y >= Side)
                return 0;
            return hits[cell.y * Side + cell.x];
        };
        // Rank visible receivers first with a weak optical-axis prior. Retain
        // close contests in place, including the slot, to avoid atlas churn.
        std::array<glm::ivec2, Slots> best{};
        std::array<float, Slots> scores{-1, -1, -1};
        for (int i = 0; i < Bins; ++i) {
            const auto key = request.origin + glm::ivec2(i % Side, i / Side);
            const auto delta = glm::vec2(key) + .5f - uv;
            const float center = 1.f / (1.f + glm::dot(delta, delta));
            float score = feedback ? float(count(key)) + center * (.025f * samples) : center;
            for (const auto& entry : entries)
                if (entry.valid && entry.page == key)
                    score *= 1.18f;
            auto id = key;
            for (int j = 0; j < Slots; ++j)
                if (score > scores[j]) {
                    std::swap(score, scores[j]);
                    std::swap(id, best[j]);
                }
        }
        const bool first = !entries.front().valid;
        const float fade = std::clamp(seconds * 6.f, .025f, 1.f);
        std::array<bool, Slots> reserved{};
        for (auto& entry : entries) {
            if (!entry.valid)
                continue;
            const auto it = std::find(best.begin(), best.end(), entry.page);
            if (it != best.end()) {
                reserved[it - best.begin()] = true;
                entry.blend = std::min(1.f, entry.blend + fade);
                ++matched;
            } else {
                entry.blend = std::max(0.f, entry.blend - fade);
                entry.valid = entry.blend > 0;
            }
        }
        for (auto& entry : entries) {
            if (!entry.valid) {
                const auto j =
                    std::find(reserved.begin(), reserved.end(), false) - reserved.begin();
                reserved[j] = true;
                entry = {best[j], first ? 1.f : fade, true};
            }
            covered += count(entry.page);
        }
    }
    // Light-space depth is snapped independently of XY. It covers the whole
    // receiver range plus upstream casters, without changing with every pan.
    glm::mat4 PageMatrix(int slot, glm::vec3 eye, float reach, float upstream) const {
        const float w = pitch * (1.f + 2.f * Guard);
        const glm::vec2 center = (glm::vec2(entries[slot].page) + .5f) * pitch;
        const float snapped = std::round(glm::dot(eye, axis) / 128.f) * 128.f;
        const float z0 = snapped - reach - upstream - 128.f;
        const float span = reach * 2.f + upstream + 256.f;
        return glm::transpose(glm::mat4(glm::vec4(right * (2.f / w), -center.x * (2.f / w)),
                                        glm::vec4(up * (2.f / w), -center.y * (2.f / w)),
                                        glm::vec4(axis / span, -z0 / span),
                                        glm::vec4(0, 0, 0, 1)));
    }
};

} // namespace tour::shadow_pages
