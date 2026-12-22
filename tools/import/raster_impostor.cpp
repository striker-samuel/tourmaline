// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Offline full-sphere raster impostors. A page is one local-space prototype.
// Keep the original .geometry and the generated .geometry independently usable.
#include "raster_impostor.h"
#include "../../engine/shaders/terrain_snow.hlsli"
#include <Engine/Asset/ktx_decode.h>
#include <Engine/Utils/LutIo.h>
#include <nlohmann/json.hpp>
#include <source_import/asset_export.h>
#include <source_import/gltf.h>
#include <source_import/source_scene.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <vector>

namespace {
namespace fs = std::filesystem;
using glm::vec2;
using glm::vec3;
using glm::vec4;
using Pixel = std::array<uint8_t, 4>;
using json = nlohmann::json;
using smvk::source::AlphaMode;
constexpr unsigned Views = 13; // Matches CrownTile in placement_instanced.vert.hlsl
constexpr int Samples = 2;

struct Image {
    int width{}, height{};
    std::vector<uint8_t> pixels;
    explicit Image(const fs::path& path) {
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        const auto n = file.tellg();
        if (n <= 0 || n > 512 * 1024 * 1024)
            throw std::runtime_error("Invalid atlas source " + path.string());
        std::vector<uint8_t> bytes(static_cast<size_t>(n));
        if (!file.seekg(0).read(reinterpret_cast<char*>(bytes.data()), n))
            throw std::runtime_error("Cannot read " + path.string());
        if (tour::IsKtx2Magic(bytes.data(), bytes.size())) {
            auto decoded = tour::DecodeKtx2ToRgba8(bytes, 8192);
            if (!decoded)
                throw std::runtime_error("Cannot decode " + path.string());
            pixels = std::move(decoded->rgba);
            width = int(decoded->width);
            height = int(decoded->height);
        } else if (!tour::LutLoadPngMemory(bytes.data(), bytes.size(), pixels, width, height)) {
            throw std::runtime_error("Cannot decode " + path.string());
        }
    }
    vec4 Read(vec2 uv) const {
        const auto p = glm::fract(uv) * vec2(width, height);
        const auto offset =
            size_t(std::min(int(p.y), height - 1)) * width + std::min(int(p.x), width - 1);
        const auto* t = pixels.data() + offset * 4;
        return vec4(t[0], t[1], t[2], t[3]) / 255.f;
    }
};

struct Paint {
    const Image *color{}, *surface{};
    vec4 factor{1};
    float cutoff = -1;
    float roughness = .85f;
    bool vegetation = false;
};

struct Sample {
    float depth = -std::numeric_limits<float>::max();
    vec3 rgb{}, normal{};
    vec4 surface{};
    bool foliage{};
};

Pixel Pack(vec4 c) {
    Pixel p{};
    for (int i = 0; i < 4; i++)
        p[i] = uint8_t(std::round(glm::clamp(c[i], 0.f, 1.f) * 255.f));
    return p;
}

struct Atlas {
    int width, height;
    std::vector<Pixel> color, normal, surface;
    Atlas(int w, int h)
        : width(w), height(h), color(size_t(w) * h),
          normal(color.size(), Pixel{128, 128, 255, 255}),
          surface(color.size(), Pixel{255, 220, 0, 0}) {}
    void Save(const fs::path& dir, const std::string& stem, json& doc) const {
        auto write = [&](const std::string& name, const auto& pixels) {
            if (!tour::LutWritePng(
                    (dir / name).string().c_str(), width, height, pixels.front().data()))
                throw std::runtime_error("Cannot write " + name);
            doc["textures"].push_back({{"source", doc["images"].size()}});
            doc["images"].push_back({{"uri", name}});
        };
        write(stem + ".png", color);
        write(stem + "Normal.png", normal);
        write(stem + "Surface.png", surface);
    }
};

// Inverse of the runtime octahedral fold. Including both endpoints keeps
// an exact horizontal ring and both poles. The vertical axis is local Y.
vec3 Direction(int x, int y) {
    vec2 p = vec2(x, y) * (2.f / (Views - 1)) - 1.f;
    float h = 1.f - std::abs(p.x) - std::abs(p.y);
    if (h < 0)
        p = vec2(1.f - std::abs(p.y), 1.f - std::abs(p.x)) *
            vec2(p.x < 0 ? -1 : 1, p.y < 0 ? -1 : 1);
    return glm::normalize(vec3(p.x, h, p.y));
}

float Cross(vec2 a, vec2 b) {
    return a.x * b.y - a.y * b.x;
}

struct Capture {
    int side;
    std::vector<Sample> samples;
    std::vector<vec3> projected;
    std::vector<float> zenith;

    // Project the prototype once into a canopy height map. Estimate the
    // open sky above the *actual* surface, before flattening it into a card.
    // The test uses neighbouring columns to cope with gaps between leaves.
    void StoreHeights() {
        zenith.resize(samples.size());
        for (size_t i = 0; i < samples.size(); ++i) {
            zenith[i] = samples[i].depth;
            samples[i] = Sample{};
        }
    }

    float SkyAccess(vec3 p, float radius) const {
        // Direction(6,6) has right = -X, up = +Z.
        vec2 st = (1.f - vec2(p.x, p.z) / radius) * (.5f * side);
        float blocked = 0;
        for (int ring : {1, 3}) {
            float step = float(side) * .022f * ring;
            for (int i = -1; i <= 1; ++i)
                for (int j = -1; j <= 1; ++j) {
                    if (!i && !j)
                        continue;
                    int x = int(st.x + step * i), y = int(st.y + step * j);
                    if (x >= 0 && y >= 0 && x < side && y < side) {
                        float dh = (zenith[y * side + x] - p.y) / radius;
                        blocked += glm::clamp((dh - .025f) / (.15f * ring), 0.f, 1.f);
                    }
                }
        }
        return 1.f - blocked / 16.f;
    }

    explicit Capture(int resolution) : side(Samples * resolution), samples(size_t(side) * side) {}

    void Draw(const smvk::source::Primitive& prim,
              const Paint& paint,
              const glm::mat3& basis,
              vec3 centre,
              float radius) {
        projected.clear();
        for (const auto& v : prim.vertices) {
            vec3 p = (v.position - centre) * basis;
            projected.emplace_back((vec2(p) * vec2(1, -1) / radius + 1.f) * (.5f * side), p.z);
        }
        for (size_t t = 0; t < prim.indices.size(); t += 3) {
            const auto* tri = prim.indices.data() + t;
            // Keep the shared distant atlas season neutral. The placement
            // material derives its frost from the captured normals and AO.
            const auto& first = prim.vertices[tri[0]];
            if (paint.vegetation && prim.hasColors &&
                (tour::snow::CrownSnowSolid(first.color.a, first.uv0.x) ||
                 tour::snow::CrownLitter(first.color.b, first.color.a)))
                continue;
            vec3 a = projected[tri[0]], b = projected[tri[1]], c = projected[tri[2]];
            vec2 e = b - a, f = c - a;
            float area = Cross(e, f);
            if (std::abs(area) < 1.e-7f)
                continue;
            const auto lo = glm::max(glm::ivec2(glm::min(a, glm::min(b, c))), glm::ivec2(0));
            const auto hi = glm::min(glm::ivec2(glm::max(a, glm::max(b, c))), glm::ivec2(side - 1));
            for (int y = lo.y; y <= hi.y; ++y)
                for (int x = lo.x; x <= hi.x; ++x) {
                    vec2 d = vec2(x + .5f, y + .5f) - vec2(a);
                    float v = Cross(d, f) / area, w = Cross(e, d) / area, u = 1.f - v - w;
                    if (u < 0 || v < 0 || w < 0)
                        continue;
                    float z = a.z * u + b.z * v + c.z * w;
                    auto& s = samples[y * side + x];
                    if (z <= s.depth)
                        continue;
                    const auto& m = prim.vertices[tri[0]];
                    const auto& n = prim.vertices[tri[1]];
                    const auto& o = prim.vertices[tri[2]];
                    vec2 uv = m.uv0 * u + n.uv0 * v + o.uv0 * w;
                    vec4 albedo = paint.color ? paint.color->Read(uv) : vec4(1);
                    if (albedo.a * paint.factor.a < paint.cutoff)
                        continue;
                    s.depth = z;
                    s.rgb = vec3(albedo) * vec3(albedo) * vec3(paint.factor);
                    vec3 normal = prim.hasNormals ? m.normal * u + n.normal * v + o.normal * w
                                                  : glm::cross(n.position - m.position,
                                                               o.position - m.position);
                    // Retain the signed, mesh-local normal across the whole
                    // sphere. Flipping the hidden hemisphere towards each
                    // camera would destroy the authored crown lighting.
                    if (glm::dot(normal, normal) < 1.e-10f)
                        normal = {0, 1, 0};
                    s.normal = glm::normalize(normal);
                    s.surface = {1.f, paint.roughness, 0.f, 0.f};
                    s.foliage = paint.vegetation;
                    if (paint.vegetation) {
                        if (paint.surface)
                            s.surface = paint.surface->Read(uv);
                        else {
                            float leaf = glm::clamp((s.rgb.g - .78f * s.rgb.r) * 3.f /
                                                        std::max(.012f, s.rgb.g),
                                                    0.f,
                                                    1.f);
                            s.surface = {1, paint.roughness, leaf * .6f, leaf};
                        }
                    }
                }
        }
    }

    void Resolve(Atlas& atlas, int ox, int oy, const glm::mat3& basis, float radius) {
        const int res = side / Samples;
        for (int y = 0; y < res; ++y)
            for (int x = 0; x < res; ++x) {
                vec3 color(0), normal(0);
                vec4 surface(0);
                float kept = 0;
                for (int j = 0; j < Samples; ++j)
                    for (int i = 0; i < Samples; ++i) {
                        auto& s = samples[(y * Samples + j) * side + x * Samples + i];
                        if (s.depth == -std::numeric_limits<float>::max())
                            continue;
                        if (s.foliage) {
                            vec2 xy =
                                (vec2(x * Samples + i, y * Samples + j) + .5f) * (2.f / side) - 1.f;
                            vec3 pos = basis * vec3(xy.x * radius, -xy.y * radius, s.depth);
                            s.surface.r *= .30f + .70f * SkyAccess(pos, radius);
                        }
                        ++kept;
                        color += s.rgb;
                        normal += s.normal;
                        surface += s.surface;
                        s = Sample{};
                    }
                if (kept == 0)
                    continue;
                auto index = (oy + y) * atlas.width + ox + x;
                atlas.color[index] =
                    Pack(vec4(glm::sqrt(color / kept), kept / (Samples * Samples)));
                if (glm::dot(normal, normal) < 1.e-10f)
                    normal = {0, 1, 0};
                atlas.normal[index] = Pack(vec4(glm::normalize(normal) * .5f + .5f, 1.f));
                atlas.surface[index] = Pack(surface / kept);
            }
        // Extrude RGB and lighting data through transparent edge texels.
        // Never bleed between views, and preserve the original coverage.
        for (int y = 0; y < res; ++y)
            for (int x = 0; x < res; ++x) {
                int k = (oy + y) * atlas.width + ox + x;
                if (atlas.color[k][3])
                    continue;
                for (auto delta : {glm::ivec2(1, 0),
                                   glm::ivec2(-1, 0),
                                   glm::ivec2(0, 1),
                                   glm::ivec2(0, -1),
                                   glm::ivec2(1, 1),
                                   glm::ivec2(-1, 1),
                                   glm::ivec2(1, -1),
                                   glm::ivec2(-1, -1)}) {
                    int i = x + delta.x, j = y + delta.y;
                    if (i < 0 || j < 0 || i >= res || j >= res)
                        continue;
                    int q = (oy + j) * atlas.width + ox + i;
                    if (!atlas.color[q][3])
                        continue;
                    atlas.color[k] = atlas.color[q];
                    atlas.color[k][3] = 0;
                    atlas.normal[k] = atlas.normal[q];
                    atlas.surface[k] = atlas.surface[q];
                    break;
                }
            }
    }
};

// A row stores distances from the centreline to its left and right ends.
// They are UNORM8 already, so quantisation cannot move an edge inside a leaf.
struct CardStrip {
    using Row = std::array<int, 2>;
    std::array<Row, 3> widths{};
    int rows = 2;
    int widest = 0;
    int polarTrim = 0;
};

// Estimate the number of pixel lanes invoked by the triangles of a
// distant card. A 2x2 quad can touch an edge half a pixel beyond its
// centre on each axis. Averaged over roll this adds 2/pi times the edge
// length. Internal edges count twice because each triangle runs helpers.
double QuadFootprint(const CardStrip& strip) {
    constexpr double diameter = 16.; // small trees in distant shadow cascades
    constexpr double unit = diameter / (2 * 255);
    const double height = diameter / (strip.rows - 1);
    double area = 0., perimeter = 0.;
    for (int i = 1; i < strip.rows; ++i) {
        const auto& lo = strip.widths[i - 1];
        const auto& hi = strip.widths[i];
        const double bases = unit * (lo[0] + lo[1] + hi[0] + hi[1]);
        const double diagonal = unit * std::min(lo[0] + hi[1], lo[1] + hi[0]);
        area += .5 * height * bases;
        perimeter += bases + 2. * std::hypot(height, diagonal);
        for (int side = 0; side < 2; ++side)
            perimeter += std::hypot(height, unit * (hi[side] - lo[side]));
    }
    return area + .6366197723675814 * perimeter;
}

CardStrip FitCard(const Atlas& atlas, int ox, int oy, int res) {
    // All three sampled views use this same silhouette before roll. Accumulate
    // even partially covered texels. Keep 2.5 texels for the filter footprint.
    // Caps are nested sets of cells on the octahedral grid. Radial
    // support is invariant under roll, even over either pole.
    constexpr int guard = 5; // half texels
    int radiusSquared[3]{};
    std::vector<CardStrip::Row> mask(res);
    for (int j = 0; j < int(Views) * res; ++j) {
        const auto* row = atlas.color.data() + (oy + j) * atlas.width + ox;
        for (int i = 0; i < int(Views) * res; ++i) {
            if (!row[i][3])
                continue;
            const int x = 2 * (i % res) + 1 - res;
            const int ring = std::abs(6 - std::abs(i / res - 6) - std::abs(j / res - 6));
            if (ring >= 3) {
                const int dx = std::abs(x) + guard;
                const int dy = std::abs(2 * (j % res) + 1 - res) + guard;
                int& peak = radiusSquared[std::min(5, ring) - 3];
                peak = std::max(peak, dx * dx + dy * dy);
            }
            auto& at = mask[j % res];
            at[x > 0] = std::max(at[x > 0], std::abs(x));
        }
    }

    // Widths are relative to the half-width. On a two-unit-tall card
    // both ends need a wider base than on a one-unit-tall strip.
    constexpr int minCardEnd = 112;
    constexpr int minStripEnd = 92;
    constexpr int maxSlope = 115; // 115 / 255, bounded by .46 in the VS
    CardStrip single, split;
    split.rows = 3;
    int singleArea = 0, splitArea = 0;
    for (int side = 0; side < 2; ++side) {
        // Solve for rounded-outwards end points on this side of a trapezoid.
        // Twice its height times its mean width is the area cost. Limit slope
        // and minimum base to avoid needle triangles on the taper of a fir.
        int best = 511;
        for (int delta = -2 * maxSlope; delta <= 2 * maxSlope; ++delta) {
            int bottom = std::max(minCardEnd, minCardEnd - delta);
            for (int j = 0; j < res; ++j) {
                const int x = mask[j][side];
                if (!x)
                    continue;
                const int y = std::clamp(res - 1 - 2 * j - (delta < 0 ? -guard : guard), -res, res);
                const int need = 510 * (x + guard) - delta * (res + y);
                bottom = std::max(bottom, (need + 2 * res - 1) / (2 * res));
            }
            const int top = bottom + delta;
            if (bottom <= 255 && top <= 255 && bottom + top < best) {
                best = bottom + top;
                single.widths[0][side] = bottom;
                single.widths[1][side] = top;
            }
        }
        // The square is always safe for a mask touching the capture boundary.
        if (best > 510) {
            single.widths[0][side] = single.widths[1][side] = 255;
            best = 510;
        }
        singleArea += 2 * best;

        // Two adjacent quads share the middle edge. Enumerate its width,
        // then find the smallest possible other ends at y = -1 and +1.
        best = 1021;
        for (int middle = 128; middle <= 255; ++middle) {
            const int minimum = std::max(minStripEnd, middle - maxSlope);
            int ends[2] = {minimum, minimum};
            for (int j = 0; j < res; ++j) {
                const int x = mask[j][side];
                if (!x)
                    continue;
                const int y = res - 1 - 2 * j;
                for (int k = 0; k < 2; ++k) {
                    const int t = std::min(res, (k ? y : -y) + guard);
                    if (t <= 0)
                        continue;
                    const int need = 255 * (x + guard) - middle * (res - t);
                    ends[k] = std::max(ends[k], (need + t - 1) / t);
                }
            }
            // Monotone from middle to tip makes the most distant end of the
            // texel footprint conservative even when it crosses the middle.
            const int cost = ends[0] + 2 * middle + ends[1];
            if (std::max(ends[0], ends[1]) <= middle && cost < best) {
                best = cost;
                split.widths[0][side] = ends[0];
                split.widths[1][side] = middle;
                split.widths[2][side] = ends[1];
            }
        }
        splitArea += best > 1020 ? 4096 : best;
    }
    // Prefer two large triangles when the extra edges would cost more
    // than the transparent area removed. An unfit split has a sentinel cost.
    CardStrip result =
        splitArea < singleArea && QuadFootprint(split) < QuadFootprint(single) ? split : single;
    for (int i = 0; i < result.rows; ++i)
        result.widest = std::max({result.widest, result.widths[i][0], result.widths[i][1]});
    if (result.widest == 255) {
        result.rows = 2;
        result.widths[0] = result.widths[1] = {255, 255};
    } else {
        // Seven bits in green. Quantise the safe inset down, never the
        // radius. A zero code means no trimming. The other bit selects
        // the middle or the outer row. See placement_instanced.vert.hlsl.
        int peak = 0;
        for (int i = 2; i >= 0; --i) {
            peak = std::max(peak, radiusSquared[i]);
            const int units = i == 1 ? 10 : 15;
            const int inset = units - int(std::ceil(units * std::sqrt(double(peak)) / res));
            result.polarTrim |= std::clamp(inset, 0, i == 2 ? 7 : 3) << (2 * i);
        }
    }
    return result;
}

void AddPage(json& doc,
             std::ofstream& bin,
             vec3 centre,
             float radius,
             unsigned layout,
             int id,
             const CardStrip& strip) {
    auto add = [&](const auto& data, int components, const char* type, bool indices = false) {
        const size_t bytes = data.size() * sizeof(data.front());
        size_t view = doc["bufferViews"].size();
        doc["bufferViews"].push_back(
            {{"buffer", 0}, {"byteOffset", size_t(bin.tellp())}, {"byteLength", bytes}});
        bin.write(reinterpret_cast<const char*>(data.data()), bytes);
        size_t index = doc["accessors"].size();
        doc["accessors"].push_back({{"bufferView", view},
                                    {"componentType", indices ? 5125 : 5126},
                                    {"count", data.size() / components},
                                    {"type", type}});
        return index;
    };
    // Real positions describe the common reference plane. RG recovers its
    // pivot, BA encodes start and end for each shared row. Keep the metadata
    // on both vertices identical even if mesh optimisation reorders them.
    const float span = strip.widest / 255.f;
    std::vector<float> positions, normals, colors, tangents, coordinates;
    std::vector<uint32_t> triangles;
    for (int i = 0; i < strip.rows; ++i) {
        const float y = 2.f * i / (strip.rows - 1) - 1.f;
        const int row = y == 0.f ? strip.polarTrim : 255 - strip.polarTrim;
        for (float x : {-span, span}) {
            positions.insert(positions.end(),
                             {centre.x + radius * x, centre.y + radius * y, centre.z});
            normals.insert(normals.end(), {0.f, 0.f, 1.f});
            // Texture coordinates exist only in the placement VS.
            tangents.insert(tangents.end(), {1.f, 0.f, 0.f, 1.f});
            coordinates.insert(coordinates.end(),
                               {std::copysign(radius, x), std::copysign(float(layout + 1), y)});
            colors.insert(
                colors.end(),
                {span, row / 255.f, strip.widths[i][0] / 255.f, strip.widths[i][1] / 255.f});
        }
        if (i > 0) {
            const uint32_t a = 2 * (i - 1);
            // The shorter diagonal maximises the smaller angle. Adjacent
            // strips use exactly the same two vertices along their seam.
            const auto& lo = strip.widths[i - 1];
            const auto& hi = strip.widths[i];
            if (lo[0] + hi[1] < lo[1] + hi[0])
                triangles.insert(triangles.end(), {a, a + 1, a + 3, a, a + 3, a + 2});
            else
                triangles.insert(triangles.end(), {a, a + 1, a + 2, a + 2, a + 1, a + 3});
        }
    }
    const auto pos = add(positions, 3, "VEC3");
    doc["accessors"][pos]["min"] = {centre.x - radius * span, centre.y - radius, centre.z};
    doc["accessors"][pos]["max"] = {centre.x + radius * span, centre.y + radius, centre.z};
    const auto n = add(normals, 3, "VEC3");
    const auto tangent = add(tangents, 4, "VEC4");
    const auto uv = add(coordinates, 2, "VEC2");
    const auto color = add(colors, 4, "VEC4");
    const auto indices = add(triangles, 1, "SCALAR", true);
    json prim = {{"attributes",
                  {{"POSITION", pos},
                   {"NORMAL", n},
                   {"TANGENT", tangent},
                   {"TEXCOORD_0", uv},
                   {"COLOR_0", color}}},
                 {"indices", indices},
                 {"material", 0},
                 {"mode", 4}};
    auto name = "Octahedral_" + std::to_string(id);
    doc["meshes"].push_back({{"name", name}, {"primitives", json::array({prim})}});
    doc["nodes"].push_back({{"name", name}, {"mesh", id}});
    doc["scenes"][0]["nodes"].push_back(id);
}
} // namespace

void BakeRasterImpostors(const std::filesystem::path& input, unsigned resolution, unsigned count) {
    tinygltf::Model model;
    smvk::source::Scene scene;
    std::string err;
    if (!LoadModelFromSourceFile(model, input.string().c_str()) ||
        !DecodeGltfSourceScene(model, scene, &err) || !smvk::source::Validate(scene, err))
        throw std::runtime_error("Cannot decode impostor source: " + err);
    if (!count)
        count = unsigned(scene.meshes.size());
    if (!count || count > 16 || count > scene.meshes.size() || resolution < 32 || resolution > 256)
        throw std::runtime_error("Expected 1..16 static meshes and 32..256 pixels per view");
    const unsigned cols = unsigned(std::ceil(std::sqrt(float(count))));
    const unsigned rows = (count + cols - 1) / cols;
    const unsigned size = resolution * Views;
    if (cols * size > 8192 || uint64_t(cols) * rows * size * size > 4096 * 8192)
        throw std::runtime_error("Atlas exceeds budget, reduce --raster-impostor-res");
    const fs::path dir = input.parent_path();
    const std::string stem = input.stem().string() + "_Octahedral";
    const auto path = dir / (stem + ".gltf");
    constexpr auto generator = "Tourmaline raster impostors";
    // Re-import our own bundle, but never claim an existing artist asset.
    bool ours = false;
    if (fs::exists(path)) {
        auto previous = json::parse(std::ifstream(path), nullptr, false);
        ours = previous.is_object() && previous.contains("asset") &&
               previous["asset"].is_object() &&
               previous["asset"].value("generator", std::string{}) == generator;
    }
    if (!ours) {
        for (auto ext : {".gltf",
                         ".bin",
                         ".png",
                         "Normal.png",
                         "Surface.png",
                         ".geometry",
                         ".mat0_Octahedral.material",
                         ".ktx2",
                         ".coverage.ktx2",
                         "Normal.ktx2",
                         "Surface.ktx2"}) {
            auto file = dir / (stem + ext);
            if (fs::exists(file))
                throw std::runtime_error("Refusing to overwrite " + file.string());
        }
    }
    std::map<int, Image> images;
    auto image = [&](const smvk::source::TextureRef& t) -> const Image* {
        if (t.texCoord != 0 || !t.valid())
            throw std::runtime_error("Impostors require UV0");
        return &images.try_emplace(t.imageIndex, dir / scene.images.at(t.imageIndex).uri)
                    .first->second;
    };
    Atlas atlas(cols * size, rows * size);
    Capture capture(resolution);
    json doc;
    doc["asset"] = {{"version", "2.0"}, {"generator", generator}};
    doc["scene"] = 0;
    doc["scenes"] = json::array({{{"nodes", json::array()}}});
    const auto filename = stem + ".bin";
    std::vector<std::pair<vec3, float>> pages;
    for (unsigned i = 0; i < count; i++) {
        const auto& mesh = scene.meshes[i];
        vec3 lo(std::numeric_limits<float>::max()), hi(-lo);
        std::vector<Paint> paints;
        for (const auto& prim : mesh.primitives) {
            if (prim.hasSkinWeights || prim.indices.empty() || prim.indices.size() % 3)
                throw std::runtime_error("Expected rigid triangle prototypes");
            for (const auto& v : prim.vertices) {
                lo = glm::min(lo, v.position);
                hi = glm::max(hi, v.position);
            }
            Paint p;
            if (prim.material >= 0) {
                const auto& m = scene.materials.at(prim.material);
                if (m.alphaMode == AlphaMode::Blend)
                    throw std::runtime_error("Alpha-blended surfaces need a transparency bake");
                if (!prim.hasUv0 && (m.baseColorTex || (m.vegetation && m.metallicRoughnessTex)))
                    throw std::runtime_error("Textured impostors require UV0");
                if (m.baseColorTex)
                    p.color = image(*m.baseColorTex);
                if (m.alphaMode == AlphaMode::Mask)
                    p.cutoff = float(m.alphaCutoff);
                for (int c = 0; c < 4; c++)
                    p.factor[c] = float(m.baseColorFactor[c]);
                p.roughness = float(m.roughnessFactor);
                p.vegetation = m.vegetation;
                if (p.vegetation && m.metallicRoughnessTex)
                    p.surface = image(*m.metallicRoughnessTex);
            }
            paints.push_back(p);
        }
        vec3 centre = (lo + hi) * .5f;
        float radius = 0;
        for (const auto& prim : mesh.primitives)
            for (const auto& v : prim.vertices)
                radius = std::max(radius, glm::length(v.position - centre));
        if (!(radius > 0) || !std::isfinite(radius))
            throw std::runtime_error("Empty or invalid bounds");
        radius *= float(resolution) / (resolution - 6.f);
        // Keep the geometric radius exactly representable in half UVs.
        // Otherwise opposite corners reconstruct slightly different pivots.
        if (radius < 0x1p-14f || radius > 65504.f)
            throw std::runtime_error("Card exceeds the packed UV range");
        float step = std::ldexp(1.f, std::ilogb(radius) - 10);
        radius = std::ceil(radius / step) * step;
        pages.emplace_back(centre, radius);
        glm::mat3 top(vec3(-1, 0, 0), vec3(0, 0, 1), vec3(0, 1, 0));
        for (size_t p = 0; p < mesh.primitives.size(); ++p)
            capture.Draw(mesh.primitives[p], paints[p], top, centre, radius);
        capture.StoreHeights();
        for (unsigned y = 0; y < Views; ++y)
            for (unsigned x = 0; x < Views; ++x) {
                vec3 d = Direction(x, y);
                vec3 u = std::abs(d.y) > .99999f ? vec3(0, 0, 1) : vec3(0, 1, 0);
                vec3 r = glm::normalize(glm::cross(u, d));
                glm::mat3 basis(r, glm::cross(d, r), d);
                for (size_t p = 0; p < mesh.primitives.size(); ++p)
                    capture.Draw(mesh.primitives[p], paints[p], basis, centre, radius);
                capture.Resolve(atlas,
                                (i % cols) * size + x * resolution,
                                (i / cols) * size + y * resolution,
                                basis,
                                radius);
            }
    }

    std::ofstream bin(dir / filename, std::ios::binary);
    for (unsigned i = 0; i < count; i++)
        AddPage(doc,
                bin,
                pages[i].first,
                pages[i].second,
                i + 32 * (cols - 1) + 256 * (rows - 1),
                int(i),
                FitCard(atlas, int((i % cols) * size), int((i / cols) * size), int(resolution)));
    doc["buffers"] = json::array({{{"uri", filename}, {"byteLength", size_t(bin.tellp())}}});
    bin.close();
    if (!bin)
        throw std::runtime_error("Cannot write impostor geometry");
    atlas.Save(dir, stem, doc);
    // Each direction is a separate alpha mask. Share the exact same
    // filter as CutoutMips, then reference the cooked KTX2 explicitly so
    // the regular image sidecar cache cannot replace the custom chain.
    constexpr float cutoff = .48f;
    static_assert(sizeof(Pixel) == 4);
    std::vector<uint8_t> bytes(atlas.color.size() * sizeof(Pixel)), encoded;
    std::memcpy(bytes.data(), atlas.color.data(), bytes.size());
    tour::CutoutMipSettings settings;
    settings.cutoff = cutoff;
    settings.columns = cols * Views;
    settings.rows = rows * Views;
    std::string error;
    if (!tour::EncodeRgbaToKtx2(std::move(bytes),
                                atlas.width,
                                atlas.height,
                                true,
                                stem,
                                encoded,
                                error,
                                KtxEncodeFormat::Rgba8,
                                0,
                                &settings))
        throw std::runtime_error(error);
    const auto coverageFile = stem + ".coverage.ktx2";
    std::ofstream output(dir / coverageFile, std::ios::binary);
    output.write(reinterpret_cast<const char*>(encoded.data()), encoded.size());
    output.close();
    if (!output)
        throw std::runtime_error("Cannot write raster impostor cutout atlas");
    doc["images"][0]["uri"] = coverageFile;
    doc["extensionsUsed"] = {"SMVK_materials_vegetation", "SMVK_materials_translucency"};
    json material = {{"name", "Octahedral"},
                     {"alphaMode", "MASK"},
                     {"alphaCutoff", cutoff},
                     {"doubleSided", true},
                     {"normalTexture", {{"index", 1}}},
                     {"pbrMetallicRoughness",
                      {{"baseColorTexture", {{"index", 0}}},
                       {"metallicRoughnessTexture", {{"index", 2}}},
                       {"metallicFactor", 0},
                       {"roughnessFactor", 1}}},
                     {"extensions",
                      {{"SMVK_materials_vegetation", {{"enabled", true}}},
                       {"SMVK_materials_translucency", {{"factor", .78}}}}}};
    doc["materials"] = json::array({material});
    std::ofstream text(path);
    text << doc.dump(2) << '\n';
    text.close();
    if (!text)
        throw std::runtime_error("Cannot write impostor glTF");
    smvk::assets::AssetManifest manifest;
    smvk::assets::DeriveConfig cfg{};
    cfg.meshlets = true;
    cfg.lods = false;
    if (!smvk::assets::ImportMeshSource(path, "", nullptr, cfg, manifest, nullptr, &err))
        throw std::runtime_error("Impostor import failed: " + err);
    std::cout << "Raster impostors: " << count << " pages, " << Views * Views << " views/page, "
              << atlas.width << "x" << atlas.height << " -> " << stem << ".geometry\n";
}
