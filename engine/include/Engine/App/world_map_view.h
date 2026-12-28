// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

#pragma once

// Host-local map state. All coordinates, including pins and ruler ends,
// are world XZ in metres. No camera, scene or GPU ownership.
#include <Engine/WorldPartition/ChannelResolution.h>
#include <Engine/WorldPartition/WorldPalette.h>
#include <algorithm>
#include <cmath>
#include <glm/glm.hpp>
#include <optional>
#include <vector>

namespace tour::worldmap {

struct Bounds {
    glm::vec2 lo, hi;
    glm::vec2 center() const {
        return (lo + hi) * 0.5f;
    }
    bool contains(glm::vec2 p) const {
        return glm::all(glm::greaterThanEqual(p, lo)) && glm::all(glm::lessThanEqual(p, hi));
    }
};

inline glm::vec2 xz(glm::vec3 p) {
    return {p.x, p.z};
}

// Largest round metric division no longer than the requested length.
inline float division(float length) {
    if (!(length > 0) || !std::isfinite(length))
        return 1.f;
    const float unit = std::pow(10.f, std::floor(std::log10(length)));
    return unit * (length >= unit * 5 ? 5 : length >= unit * 2 ? 2 : 1);
}

struct View {
    glm::vec2 center{0};
    float scale = 0; // pixels per metre, zero requests a fit
    bool follow = false;

    glm::vec2 world(glm::vec2 fromMid) const {
        return center + fromMid / scale;
    }
    glm::vec2 offset(glm::vec2 p) const {
        return (p - center) * scale;
    }
    void focus(glm::vec2 point) {
        center = point;
        follow = false;
    }
    void fit(Bounds bounds, glm::vec2 size) {
        const glm::vec2 ratio = size / glm::max(bounds.hi - bounds.lo, glm::vec2(0.01f));
        scale = std::clamp(0.91f * std::min(ratio.x, ratio.y), 0.00001f, 4096.f);
        focus(bounds.center());
    }
    void zoom(float wheel, glm::vec2 fromMid) {
        const glm::vec2 anchor = world(fromMid);
        scale = std::clamp(scale * std::pow(1.2f, wheel), 0.00001f, 4096.f);
        if (!follow)
            center += anchor - world(fromMid);
    }
    void pan(glm::vec2 delta) {
        focus(center - delta / scale);
    }
};

enum class Tool { Navigate, Pin, Ruler, Sculpt };
// A host with its own toolbar can submit one command to the map at draw
// time. Bounds, menu contents and camera position belong to the live canvas.
enum class Command {
    None,
    Fit,
    Local,
    Follow,
    Layers,
    Location,
    Navigate,
    Pin,
    Ruler,
    Paint,
    Clear
};

// Only hosts with versioned, immutable inputs opt in. Keep one visible grid,
// never page leases, projected coordinates or pointers into ImGui draw lists.
struct ReliefSource {
    uint64_t heightPages = 0, maskPages = 0, revision = 0;
    uint32_t maskSide = 0, maskResolution = 0;
    worldchannels::ResolutionProfile channels{};
    worldchannels::WorldPalette palette{};
    bool operator==(const ReliefSource&) const = default;
};

struct ReliefKey {
    ReliefSource source;
    glm::vec2 boundsLo, boundsHi, lo, hi;
    int nx, nz;
    float low, high;
    std::optional<float> water;
    bool shaded, ecotopes;
    bool operator==(const ReliefKey&) const = default;
};

struct State {
    View view;
    Tool tool = Tool::Navigate;
    bool grid = true, terrain = true, contours = true, camera = true;
    bool zones = true, labels = true, tiles = true, markers = true;
    bool ecotopes = false, water = true;
    std::optional<glm::vec2> pin, start, end;
    std::optional<Bounds> frame;
    glm::vec2 destination{0};
    std::vector<float> heights;
    std::vector<uint32_t> colors;
    std::optional<ReliefKey> reliefKey;
    // World endpoints survive window moves. A new height grid or water
    // level invalidates them. Color-only painting leaves them unchanged.
    std::vector<glm::vec4> contourSegments;
    bool contoursReady = false;
    float bottom = 0, top = 0;

    void mark(glm::vec2 p) {
        if (tool == Tool::Pin)
            pin = p;
        if (tool == Tool::Ruler) {
            if (!start || end) {
                start = p;
                end.reset();
            } else {
                end = p;
            }
        }
    }
};

// A drag, a press outside the canvas and a release outside it must
// never trigger a navigation or measurement click.
inline bool releasedClick(bool deactivated,
                          bool released,
                          bool inside,
                          float maxDistanceSquared,
                          float threshold) {
    return deactivated && released && inside && maxDistanceSquared < threshold * threshold;
}

} // namespace tour::worldmap
