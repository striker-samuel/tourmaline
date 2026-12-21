// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#pragma once

#include <Engine/Placement/placement_spline.h>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <memory>
#include <sstream>

namespace tour {

// Optional placement layer in the terrain registry directory. A logical
// mesh URI selects the resident prototype and its scene material. Never
// persist per-session heap ranges or draw item indices.
struct SplinePlacementAsset {
    static constexpr char File[] = "spline.placement";
    static constexpr char Blob[] = "terrain/spline";
    static constexpr size_t MaxBytes = 4 * 1024 * 1024;
    std::string mesh;
    PlacementSpline path;
    uint32_t count = 0;
    float minScale = 1, maxScale = 1, radius = 0;
    uint64_t seed = 0;
    int mask = -1;

    static bool Decode(std::span<const uint8_t> bytes,
                       std::shared_ptr<const SplinePlacementAsset>& out) {
        if (bytes.empty() || bytes.size() > MaxBytes)
            return false;
        std::istringstream in(
            std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()));
        in.imbue(std::locale::classic());
        auto a = std::make_shared<SplinePlacementAsset>();
        SplineAsset curve;
        SplineScatter scatter;
        std::vector<float> offsets;
        std::string tag;
        unsigned steps = 0;
        if (!(in >> tag) || tag != "spline1" || !(in >> tag >> std::quoted(a->mesh)) ||
            tag != "mesh" || a->mesh.empty() ||
            !(in >> tag >> a->count >> a->minScale >> a->maxScale >> a->radius >> a->seed >>
              a->mask) ||
            tag != "instances" || a->count == 0 || a->count > 65536 ||
            !(a->minScale > 0 && a->maxScale >= a->minScale && a->maxScale <= 10000) ||
            !(a->radius > 0 && a->radius <= 10000) || a->mask < -1 || a->mask > 3 ||
            !(in >> tag >> steps >> curve.closed >> scatter.bothSides >> scatter.align >>
              scatter.spread >> scatter.lift >> scatter.jitter) ||
            tag != "curve")
            return false;
        bool hasBand = false;
        while (in >> tag) {
            if (tag == "band" && !hasBand && offsets.empty()) {
                if (!(in >> scatter.band >> scatter.area) || !(scatter.band > 0))
                    return false;
                hasBand = true;
                continue;
            }
            glm::vec3 p(0);
            float offset = 0;
            if (tag != "knot" || !(in >> p.x >> p.z >> offset) || offsets.size() >= 65534)
                return false;
            curve.points.push_back(p);
            offsets.push_back(offset);
        }
        if (!in.eof() || !a->path.Build(curve, offsets, scatter, steps))
            return false;
        out = std::move(a);
        return true;
    }

    static bool Read(const std::filesystem::path& directory,
                     std::shared_ptr<const SplinePlacementAsset>& out,
                     std::vector<uint8_t>& bytes) {
        bytes.clear();
        const auto path = directory / File;
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) {
            if (!ec)
                out.reset();
            return !ec;
        }
        std::ifstream in(path, std::ios::binary | std::ios::ate);
        if (!in || in.tellg() <= 0 || in.tellg() > std::streamoff(MaxBytes))
            return false;
        bytes.resize(size_t(in.tellg()));
        in.seekg(0);
        return in.read(reinterpret_cast<char*>(bytes.data()), std::streamsize(bytes.size())) &&
               Decode(bytes, out);
    }
};
} // namespace tour
