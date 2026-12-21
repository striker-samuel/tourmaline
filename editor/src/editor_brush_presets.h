// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

// Small, readable brush-preset assets shared by terrain sculpting and
// PlacementGraph scatter authoring. No editor state or ImGui dependency.
#include <Engine/Placement/brush_tip_io.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace editor::brush {
enum class Kind { Terrain, Scatter, WorldChannels };

// Paint strength and target are independent. A zero weight locks a
// channel even for smoothing, restore and samples taken with the picker.
struct WorldPaint {
    float ecotope = 1, meadow = 1, heath = 0, wetland = 0;
    // Negative indices use the preset's three foundation weights.
    int first = -1, second = -1;
    float blend = 0;
    float density = 0, densityTarget = 0;
    float coverage = 0, coverageTarget = 1;
    bool valid() const {
        for (auto v :
             {ecotope, meadow, heath, wetland, density, densityTarget, coverage, coverageTarget})
            if (!(v >= 0 && v <= 1))
                return false;
        return first >= -1 && first < 32 && second >= -1 && second < 32 &&
               (first >= 0 || second < 0) && blend >= 0 && blend <= 1 &&
               std::abs(meadow + heath + wetland - 1) <= 1e-5f &&
               (ecotope > 0 || density > 0 || coverage > 0);
    }
};
struct PaintProperty {
    const char* key;
    float WorldPaint::* value;
};
inline constexpr PaintProperty paintProperties[] = {
    {"surface.ecotope.weight", &WorldPaint::ecotope},
    {"surface.ecotope.meadow", &WorldPaint::meadow},
    {"surface.ecotope.heath", &WorldPaint::heath},
    {"surface.ecotope.wetland", &WorldPaint::wetland},
    {"placement.density.weight", &WorldPaint::density},
    {"placement.density.value", &WorldPaint::densityTarget},
    {"terrain.coverage.weight", &WorldPaint::coverage},
    {"terrain.coverage.value", &WorldPaint::coverageTarget},
};

struct Preset {
    Kind kind = Kind::Terrain;
    WorldPaint channels;
    tour::brush::Tip tip;
    float hardness = 0.5f;
    float low = -10000, high = 10000, slope = 90;
    bool filterHeight = false, filterSlope = false;
    std::string name = "Custom";
    float radius = 8.0f;   // world-space metres
    float strength = 0.5f; // per-stamp sculpt delta / mask opacity
    float spacing = 0.5f;  // stroke spacing as fraction of radius
    int operation = 0;     // terrain: raise/lower/flatten/smooth/rake
    float density = 0.5f;  // scatter graph Density.value
    float minScale = 0.8f;
    float maxScale = 1.2f;
    float minDistance = 0.0f; // scatter graph Spacing.minSpacing
};

inline bool Valid(const Preset& p) {
    if (!p.tip.valid() || p.name.find_first_of("\r\n") != std::string::npos)
        return false;
    if (p.kind == Kind::WorldChannels)
        return !p.name.empty() && p.name.size() < 128 && p.radius > 0 && p.radius <= 40000 &&
               p.strength >= .01f && p.strength <= 1 && p.spacing >= .05f && p.spacing <= .9f &&
               p.operation >= 0 && p.operation <= 2 && p.hardness >= 0 && p.hardness <= 1 &&
               p.channels.valid() && std::isfinite(p.low) && std::isfinite(p.high) &&
               p.low <= p.high && p.slope >= 0 && p.slope <= 90;
    return !p.name.empty() && p.name.size() < 128 && std::isfinite(p.radius) && p.radius >= 0.5f &&
           p.radius <= 256.0f && std::isfinite(p.strength) && p.strength >= 0.0f &&
           p.strength <= 64.0f && std::isfinite(p.spacing) && p.spacing >= 0.05f &&
           p.spacing <= 2.0f && p.operation >= 0 &&
           p.operation <= (p.kind == Kind::Terrain ? 4 : 3) && std::isfinite(p.density) &&
           p.density >= 0.0f && p.density <= 1.0f && std::isfinite(p.minScale) &&
           p.minScale > 0.0f && p.minScale <= 32.0f && std::isfinite(p.maxScale) &&
           p.maxScale >= p.minScale && p.maxScale <= 32.0f && std::isfinite(p.minDistance) &&
           p.minDistance >= 0.0f && p.minDistance <= 64.0f;
}

inline bool Read(std::istream& in, Preset& out) {
    Preset p;
    bool version = false, type = false, indices = false;
    std::array<bool, std::size(paintProperties)> seen{};
    std::string line;
    try {
        while (std::getline(in, line)) {
            if (!line.empty() && line.back() == '\r')
                line.pop_back();
            if (line.empty() || line[0] == '#')
                continue;
            const size_t eq = line.find('=');
            if (eq == std::string::npos)
                return false;
            const std::string key = line.substr(0, eq);
            const std::string val = line.substr(eq + 1);
            if (key == "version") {
                if (val != "1")
                    return false;
                version = true;
            } else if (key == "kind") {
                if (val == "terrain")
                    p.kind = Kind::Terrain;
                else if (val == "scatter")
                    p.kind = Kind::Scatter;
                else if (val == "world_channels")
                    p.kind = Kind::WorldChannels;
                else
                    return false;
                type = true;
            } else if (key == "name")
                p.name = val;
            else if (key == "radius")
                p.radius = std::stof(val);
            else if (key == "strength")
                p.strength = std::stof(val);
            else if (key == "spacing")
                p.spacing = std::stof(val);
            else if (key == "tip") {
                if (!tour::brush::TipStream().decode(val, p.tip))
                    return false;
            } else if (key == "operation")
                p.operation = std::stoi(val);
            else if (key == "ecotopeIndices") {
                if (indices)
                    return false;
                indices = true;
                std::istringstream row(val);
                if (!(row >> p.channels.first >> p.channels.second >> p.channels.blend) ||
                    !(row >> std::ws).eof())
                    return false;
            } else if (key.find('.') != std::string::npos) {
                size_t i = 0;
                while (i < seen.size() && key != paintProperties[i].key)
                    ++i;
                if (i == seen.size() || seen[i])
                    return false;
                size_t end = 0;
                p.channels.*paintProperties[i].value = std::stof(val, &end);
                if (end != val.size())
                    return false;
                seen[i] = true;
            } else if (key == "hardness")
                p.hardness = std::stof(val);
            else if (key == "heightMin")
                p.low = std::stof(val);
            else if (key == "heightMax")
                p.high = std::stof(val);
            else if (key == "maxSlope")
                p.slope = std::stof(val);
            else if (key == "filterHeight" && (val == "0" || val == "1"))
                p.filterHeight = val == "1";
            else if (key == "filterSlope" && (val == "0" || val == "1"))
                p.filterSlope = val == "1";
            else if (key == "density")
                p.density = std::stof(val);
            else if (key == "minScale")
                p.minScale = std::stof(val);
            else if (key == "maxScale")
                p.maxScale = std::stof(val);
            else if (key == "minDistance")
                p.minDistance = std::stof(val);
            else
                return false; // schema typo, not a silent partial load
        }
    } catch (...) {
        return false;
    }
    for (bool present : seen)
        if (present != (p.kind == Kind::WorldChannels))
            return false;
    if (!version || !type || (indices && p.kind != Kind::WorldChannels) || !Valid(p))
        return false;
    out = p; // transactional parse: never modify caller on failure
    return true;
}

inline void Write(std::ostream& out, const Preset& p) {
    if (p.tip.alpha || (p.kind == Kind::Terrain && p.operation == 4))
        out << "tip=" << tour::brush::TipStream().encode(p.tip) << '\n';
    if (p.kind == Kind::WorldChannels) {
        const auto precision = out.precision();
        out << std::setprecision(9) << "version=1\nkind=world_channels\nname=" << p.name
            << "\nradius=" << p.radius << "\nstrength=" << p.strength << "\nspacing=" << p.spacing
            << "\noperation=" << p.operation << "\nhardness=" << p.hardness;
        if (p.channels.first >= 0)
            out << "\necotopeIndices=" << p.channels.first << ' ' << p.channels.second << ' '
                << p.channels.blend;
        for (const auto& property : paintProperties)
            out << '\n' << property.key << '=' << p.channels.*property.value;
        out << "\nfilterHeight=" << int(p.filterHeight) << "\nheightMin=" << p.low
            << "\nheightMax=" << p.high << "\nfilterSlope=" << int(p.filterSlope)
            << "\nmaxSlope=" << p.slope << '\n';
        out.precision(precision);
        return;
    }
    out << "version=1\nkind=" << (p.kind == Kind::Terrain ? "terrain" : "scatter")
        << "\nname=" << p.name << "\nradius=" << p.radius << "\nstrength=" << p.strength
        << "\nspacing=" << p.spacing << "\noperation=" << p.operation << "\ndensity=" << p.density
        << "\nminScale=" << p.minScale << "\nmaxScale=" << p.maxScale
        << "\nminDistance=" << p.minDistance << '\n';
}

// Prefer the source checkout's editor/brush_presets even when launched from
// a build directory. Outside a checkout, create a local asset folder.
inline std::filesystem::path Directory() {
    std::error_code ec;
    auto p = std::filesystem::current_path(ec);
    if (ec)
        return "editor/brush_presets";
    for (int i = 0; i < 7; ++i) {
        if (std::filesystem::exists(p / "editor" / "CMakeLists.txt", ec))
            return p / "editor" / "brush_presets";
        if (!p.has_parent_path() || p == p.parent_path())
            break;
        p = p.parent_path();
    }
    return std::filesystem::path("editor") / "brush_presets";
}

inline std::vector<std::filesystem::path> Assets(const std::filesystem::path& dir = Directory()) {
    std::vector<std::filesystem::path> files;
    std::error_code ec;
    if (!std::filesystem::is_directory(dir, ec))
        return files;
    for (const auto& entry : std::filesystem::directory_iterator(dir, ec)) {
        if (ec)
            break;
        if (entry.is_regular_file(ec) && entry.path().extension() == ".brushpreset")
            files.push_back(entry.path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

inline bool Load(const std::filesystem::path& path, Preset& p) {
    std::ifstream in(path);
    return in && Read(in, p);
}

inline bool Save(Preset p) {
    if (!Valid(p))
        return false;
    std::string stem;
    for (char c : p.name) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            c == '-' || c == '_')
            stem += c;
        else if (c == ' ')
            stem += '_';
    }
    if (stem.empty())
        return false;
    const auto dir = Directory();
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (ec)
        return false;
    const auto path = dir / (stem + ".brushpreset");
    if (std::filesystem::exists(path, ec)) {
        Preset old;
        if (!Load(path, old) || old.name != p.name || old.kind != p.kind)
            return false;
    }
    std::ofstream out(path, std::ios::trunc);
    if (!out)
        return false;
    Write(out, p);
    return bool(out);
}
} // namespace editor::brush
