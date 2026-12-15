// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Authored subtree substitution policy, independent of spatial leaf topology.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <iomanip>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <string_view>

namespace tour::gpu_scene::hlod_recipe {
struct Recipe {
    bool enabled = false;
    double distance = 150; // metres, nearest point of full subtree world bounds
    double hysteresis = 10; // exit threshold = distance - hysteresis
    double minVolume = 0; // m^3; zero disables test
    double minArea = 0; // m^2, max of XY/XZ/YZ; zero disables test
    bool fuseSurfaces = true;
    bool operator==(const Recipe&) const = default;
};
inline bool Valid(const Recipe& r) {
    return std::isfinite(r.distance) && r.distance > 0 &&
           std::isfinite(r.hysteresis) && r.hysteresis >= 0 &&
           r.hysteresis < r.distance && std::isfinite(r.minVolume) &&
           r.minVolume >= 0 && std::isfinite(r.minArea) && r.minArea >= 0;
}
// One versioned quoted .tour value; stable locale and round-trip precision.
// Field order: version, enabled, distance, hysteresis, minVolume, minArea, fuse.
inline std::string Encode(const Recipe& r) {
    std::ostringstream s;
    s.imbue(std::locale::classic());
    s << std::setprecision(std::numeric_limits<double>::max_digits10)
      << 1 << ' ' << int(r.enabled) << ' ' << r.distance << ' ' << r.hysteresis
      << ' ' << r.minVolume << ' ' << r.minArea << ' ' << int(r.fuseSurfaces);
    return s.str();
}
inline bool Decode(std::string_view text, Recipe& out) {
    if (text.size() > 512) return false;
    std::istringstream s{std::string(text)};
    s.imbue(std::locale::classic());
    int version = 0, enabled = 0, fuse = 0;
    Recipe r;
    if (!(s >> version >> enabled >> r.distance >> r.hysteresis >> r.minVolume
          >> r.minArea >> fuse) || version != 1 || (enabled != 0 && enabled != 1) ||
          (fuse != 0 && fuse != 1)) return false;
    s >> std::ws;
    if (!s.eof() || !Valid(r)) return false;
    r.enabled = enabled != 0; r.fuseSurfaces = fuse != 0;
    out = r;
    return true;
}
using Vec = std::array<double,3>;
inline bool ValidBox(const Vec& lo, const Vec& hi) {
    for (unsigned i = 0; i < 3; ++i)
        if (!std::isfinite(lo[i]) || !std::isfinite(hi[i]) || hi[i] < lo[i]) return false;
    return true;
}
// Use ORIGINAL world-space object extents, not a possibly tiny simplified
// LOD. All enabled thresholds must pass (AND), to preserve thin large walls.
// Protected objects and unknown/nonfinite data never disappear.
inline bool Omit(const Recipe& r, const Vec& lo, const Vec& hi, bool protect) {
    if (!r.enabled || protect || !Valid(r) || !ValidBox(lo,hi) ||
        (r.minVolume == 0 && r.minArea == 0)) return false;
    const double x=hi[0]-lo[0], y=hi[1]-lo[1], z=hi[2]-lo[2];
    const double vol=x*y*z, area=std::max({x*y,x*z,y*z});
    if (!std::isfinite(vol) || !std::isfinite(area)) return false;
    return (r.minVolume == 0 || vol < r.minVolume) &&
           (r.minArea == 0 || area < r.minArea);
}
// Distance is authored in world metres; near-side AABB distance avoids
// replacing large groups prematurely. The parent must cover all descendants
// before this can grant raster ownership; no implicit missing-page holes.
inline bool WantProxy(const Recipe& r, const Vec& lo, const Vec& hi,
                      const Vec& eye, bool wasProxy, bool resident,
                      bool complete) {
    if (!r.enabled || !Valid(r) || !resident || !complete || !ValidBox(lo,hi))
        return false;
    Vec delta{};
    for (unsigned i=0;i<3;++i) {
        if (!std::isfinite(eye[i])) return false;
        delta[i]=std::max({0.0,lo[i]-eye[i],eye[i]-hi[i]});
    }
    const double d=std::hypot(delta[0],delta[1],delta[2]);
    return std::isfinite(d) && d >= r.distance - (wasProxy ? r.hysteresis : 0);
}
// Resolve to a scene slot and its generation at replay, never a GPU slot.
// Caller must check ::tour::transformhierarchy::NodeHandleValid/::tour::transformhierarchy::NodeGenerationOf before consuming.
struct AuthoredRoot {
    uint32_t node = 0, generation = 0;
    Recipe recipe{};
};
} // namespace tour::gpu_scene::hlod_recipe
