// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// Offline exterior HLOD for repeated, static blocks. The six orthographic
// views supply both a visibility sample and the base-color atlas. This is
// deliberately a lossy distant mesh, never an occlusion oracle for gameplay.
#include <Engine/Asset/ktx_decode.h>
#include <Engine/Utils/LutIo.h>
#include <meshoptimizer.h>
#include <nlohmann/json.hpp>
#include <source_import/gltf.h>

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <map>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
namespace fs = std::filesystem;
using glm::vec2;
using glm::vec3;
using glm::vec4;
using Pixel = std::array<uint8_t, 4>;
constexpr uint32_t Empty = UINT32_MAX;

struct Vertex {
    vec3 p;
    vec2 uv;
};
struct Soup {
    std::vector<Vertex> vertices;
    std::vector<uint32_t> indices;
    std::vector<int> materials;
    vec3 lo{std::numeric_limits<float>::max()}, hi{std::numeric_limits<float>::lowest()};
};

void Gather(const smvk::source::Scene& scene, uint32_t id, glm::mat4 parent, Soup& soup) {
    const auto& node = scene.nodes.at(id);
    const auto world = parent * node.localTransform;
    if (node.skin >= 0)
        throw std::runtime_error("Only rigid geometry is supported");
    if (node.mesh >= 0) {
        for (const auto& prim : scene.meshes.at(node.mesh).primitives) {
            if (prim.material >= 0 &&
                scene.materials.at(prim.material).alphaMode != smvk::source::AlphaMode::Opaque)
                continue;
            if (soup.vertices.size() + prim.vertices.size() >= Empty ||
                soup.indices.size() + prim.indices.size() >= Empty || prim.indices.size() % 3)
                throw std::runtime_error("Invalid or oversized indexed triangle mesh");
            const auto base = uint32_t(soup.vertices.size());
            for (const auto& v : prim.vertices) {
                const vec3 p = world * vec4(v.position, 1);
                if (!std::isfinite(glm::dot(p, p)) || !std::isfinite(glm::dot(v.uv0, v.uv0)))
                    throw std::runtime_error("Non-finite vertex");
                soup.vertices.push_back({p, v.uv0});
                soup.lo = glm::min(soup.lo, p);
                soup.hi = glm::max(soup.hi, p);
            }
            const bool flip = glm::determinant(glm::mat3(world)) < 0;
            for (size_t i = 0; i < prim.indices.size(); i += 3) {
                for (int j : {0, flip ? 2 : 1, flip ? 1 : 2}) {
                    if (prim.indices[i + j] >= prim.vertices.size())
                        throw std::runtime_error("Index outside primitive");
                    soup.indices.push_back(base + prim.indices[i + j]);
                }
                soup.materials.push_back(prim.material);
            }
        }
    }
    for (auto child : node.children)
        Gather(scene, child, world, soup);
}

struct Paint {
    vec3 factor{1};
    tour::DecodedRgba8 texture;
    Pixel Sample(vec2 uv) const {
        vec3 c = factor;
        if (!texture.rgba.empty()) {
            const auto x = std::min(texture.width - 1, uint32_t(glm::fract(uv.x) * texture.width));
            const auto y =
                std::min(texture.height - 1, uint32_t(glm::fract(uv.y) * texture.height));
            const auto* t = texture.rgba.data() + 4 * (size_t(y) * texture.width + x);
            for (int k = 0; k < 3; ++k) {
                const float f = t[k] / 255.f;
                c[k] *= texture.srgb ? std::pow(f, 2.2f) : f;
            }
        }
        Pixel out{0, 0, 0, 255};
        for (int i = 0; i < 3; i++)
            out[i] = uint8_t(std::round(255 * std::pow(glm::clamp(c[i], 0.f, 1.f), 1.f / 2.2f)));
        return out;
    }
};

Paint LoadPaint(const smvk::source::Scene& scene, const fs::path& dir, int material) {
    Paint paint;
    if (material < 0)
        return paint;
    const auto& m = scene.materials.at(material);
    for (int k = 0; k < 3; ++k)
        paint.factor[k] = float(m.baseColorFactor[k]);
    if (!m.baseColorTex)
        return paint;
    const auto& ref = *m.baseColorTex;
    if (ref.texCoord != 0)
        throw std::runtime_error("Only UV0 base color is supported");
    const auto file = dir / scene.images.at(ref.imageIndex).uri;
    std::ifstream in(file, std::ios::binary | std::ios::ate);
    const auto n = in.tellg();
    if (n <= 0 || n > 512 * 1024 * 1024)
        throw std::runtime_error("Invalid texture " + file.string());
    std::vector<uint8_t> bytes(static_cast<size_t>(n));
    if (!in.seekg(0).read(reinterpret_cast<char*>(bytes.data()), n))
        throw std::runtime_error("Cannot read " + file.string());
    auto decoded = tour::DecodeKtx2ToRgba8(bytes, 512);
    if (!decoded)
        throw std::runtime_error("Expected KTX2 base color " + file.string());
    paint.texture = std::move(*decoded);
    return paint;
}

struct View {
    int axis;
    float sign;
    vec3 lo, inv;
    int size;
    vec3 Project(vec3 p) const {
        vec3 q = (p - lo) * inv;
        // Reserve a gutter on every side of each atlas tile.
        return {4.f + q[(axis + 1) % 3] * (size - 8),
                4.f + q[(axis + 2) % 3] * (size - 8),
                sign * p[axis]};
    }
};

struct Texel {
    float depth = std::numeric_limits<float>::lowest();
    uint32_t triangle = Empty;
    vec2 uv{0};
};

float Cross(vec2 a, vec2 b) {
    return a.x * b.y - a.y * b.x;
}

std::vector<Texel> Raster(const Soup& soup, const View& view) {
    const int n = view.size;
    std::vector<Texel> pixels(size_t(n) * n);
    std::vector<vec3> projected;
    projected.reserve(soup.vertices.size());
    for (const auto& v : soup.vertices)
        projected.push_back(view.Project(v.p));
    for (size_t i = 0; i < soup.indices.size(); i += 3) {
        const auto* t = &soup.indices[i];
        const auto a = projected[t[0]], b = projected[t[1]], c = projected[t[2]];
        const vec2 ab = b - a, ac = c - a;
        const float det = Cross(ab, ac);
        if (std::abs(det) < 1e-8f)
            continue;
        const vec2 low = glm::min(a, glm::min(b, c)), high = glm::max(a, glm::max(b, c));
        const int x0 = std::max(0, int(std::ceil(low.x - .5f))),
                  x1 = std::min(n - 1, int(high.x - .5f));
        const int y0 = std::max(0, int(std::ceil(low.y - .5f))),
                  y1 = std::min(n - 1, int(high.y - .5f));
        for (int y = y0; y <= y1; ++y)
            for (int x = x0; x <= x1; ++x) {
                const vec2 ap = vec2(x + .5f, y + .5f) - vec2(a);
                const float u = Cross(ap, ac) / det, v = Cross(ab, ap) / det, w = 1 - u - v;
                if (u < 0 || v < 0 || w < 0)
                    continue;
                const float depth = a.z * w + b.z * u + c.z * v;
                auto& dst = pixels[size_t(y) * n + x];
                if (depth <= dst.depth)
                    continue;
                dst = {depth,
                       uint32_t(i / 3),
                       soup.vertices[t[0]].uv * w + soup.vertices[t[1]].uv * u +
                           soup.vertices[t[2]].uv * v};
            }
    }
    return pixels;
}

// Spread nearest surface color into empty texels before mip generation.
// Dilation stays inside one view and never admits additional geometry.
void FillHoles(std::vector<Pixel>& tile, int n) {
    std::vector<int> queue;
    for (int i = 0; i < n * n; ++i)
        if (tile[i][3])
            queue.push_back(i);
    for (size_t k = 0; k < queue.size(); ++k) {
        const int i = queue[k];
        for (int j : {i - n, i + n, i % n == 0 ? -1 : i - 1, i % n == n - 1 ? -1 : i + 1}) {
            if (j < 0 || j >= n * n || tile[j][3])
                continue;
            tile[j] = tile[i];
            queue.push_back(j);
        }
    }
}

struct ProxyVertex {
    vec3 p, normal;
    vec2 uv;
};

void WriteProxy(const fs::path& output,
                const std::vector<ProxyVertex>& mesh,
                const std::vector<uint32_t>& triangles,
                const std::vector<Pixel>& atlas,
                int n) {
    using json = nlohmann::json;
    const auto parent = output.parent_path();
    const auto name = output.stem().string();
    auto png = parent / (name + ".png"), bin = parent / (name + ".bin");
    if (mesh.empty())
        throw std::runtime_error("No exterior triangles survived");
    if (!parent.empty())
        fs::create_directories(parent);
    if (fs::exists(png) || fs::exists(bin) || fs::exists(output))
        throw std::runtime_error("Use a fresh output stem");
    vec3 lo = mesh[0].p, hi = lo;
    for (const auto& v : mesh) {
        lo = glm::min(lo, v.p);
        hi = glm::max(hi, v.p);
    }
    const size_t bytes = mesh.size() * sizeof(ProxyVertex);
    const size_t indexBytes = triangles.size() * sizeof(uint32_t);
    std::ofstream data(bin, std::ios::binary);
    data.write(reinterpret_cast<const char*>(mesh.data()), bytes);
    data.write(reinterpret_cast<const char*>(triangles.data()), indexBytes);
    data.close();
    if (!data || !tour::LutWritePng(png.string().c_str(), 3 * n, 2 * n, atlas.front().data()))
        throw std::runtime_error("Cannot write proxy geometry or atlas");
    json g;
    g["asset"] = {{"version", "2.0"}, {"generator", "Tourmaline HlodBake"}};
    g["buffers"] = {{{"byteLength", bytes + indexBytes}, {"uri", bin.filename().string()}}};
    g["bufferViews"] = {
        {{"buffer", 0},
         {"byteLength", bytes},
         {"byteStride", sizeof(ProxyVertex)},
         {"target", 34962}},
        {{"buffer", 0}, {"byteOffset", bytes}, {"byteLength", indexBytes}, {"target", 34963}}};
    for (size_t offset :
         {offsetof(ProxyVertex, p), offsetof(ProxyVertex, normal), offsetof(ProxyVertex, uv)}) {
        g["accessors"].push_back({{"bufferView", 0},
                                  {"byteOffset", offset},
                                  {"componentType", 5126},
                                  {"count", mesh.size()},
                                  {"type", offset == offsetof(ProxyVertex, uv) ? "VEC2" : "VEC3"}});
    }
    g["accessors"][0]["min"] = {lo.x, lo.y, lo.z};
    g["accessors"][0]["max"] = {hi.x, hi.y, hi.z};
    g["accessors"].push_back({{"bufferView", 1},
                              {"componentType", 5125},
                              {"count", triangles.size()},
                              {"type", "SCALAR"}});
    g["images"] = {{{"uri", png.filename().string()}}};
    g["textures"] = {{{"source", 0}}};
    g["materials"] = {{{"name", "Exterior"},
                       {"doubleSided", true},
                       {"pbrMetallicRoughness",
                        {{"baseColorTexture", {{"index", 0}}},
                         {"metallicFactor", 0},
                         {"roughnessFactor", 0.85}}}}};
    json primitive = {{"attributes", {{"POSITION", 0}, {"NORMAL", 1}, {"TEXCOORD_0", 2}}},
                      {"indices", 3},
                      {"material", 0},
                      {"mode", 4}};
    g["meshes"] = {{{"name", name}, {"primitives", json::array({primitive})}}};
    g["nodes"] = {{{"name", name}, {"mesh", 0}}};
    g["scenes"] = {{{"nodes", json::array({0})}}};
    g["scene"] = 0;
    std::ofstream text(output);
    text << g.dump(2) << '\n';
    text.close();
    if (!text)
        throw std::runtime_error("Cannot write glTF");
}

void Bake(const fs::path& input, const fs::path& output, int target, int n) {
    tinygltf::Model model;
    smvk::source::Scene scene;
    std::string err;
    if (!LoadModelFromSourceFile(model, input.string().c_str()) ||
        !DecodeGltfSourceScene(model, scene, &err))
        throw std::runtime_error("Source import failed: " + err);
    if (!scene.animations.empty())
        throw std::runtime_error("Use a static scene");
    Soup soup;
    for (auto root : scene.activeRoots.empty() ? scene.roots : scene.activeRoots)
        Gather(scene, root, glm::mat4(1), soup);
    if (soup.indices.empty())
        throw std::runtime_error("No opaque indexed geometry");
    const auto inv = 1.f / glm::max(soup.hi - soup.lo, vec3(1e-5f));
    std::array<View, 6> views{};
    std::vector<Pixel> atlas(size_t(n) * n * 6);
    std::vector<uint8_t> visible(soup.materials.size());
    std::map<int, Paint> paints;
    for (int face = 0; face < 6; ++face) {
        views[face] = {face / 2, face % 2 ? -1.f : 1.f, soup.lo, inv, n};
        const auto depth = Raster(soup, views[face]);
        std::vector<Pixel> tile(depth.size());
        for (size_t i = 0; i < depth.size(); ++i) {
            const auto& t = depth[i];
            if (t.triangle == Empty)
                continue;
            visible[t.triangle] = 1;
            const auto mat = soup.materials[t.triangle];
            if (!paints.contains(mat))
                paints.emplace(mat, LoadPaint(scene, input.parent_path(), mat));
            tile[i] = paints.at(mat).Sample(t.uv);
        }
        FillHoles(tile, n);
        for (int y = 0; y < n; ++y)
            std::copy_n(
                tile.begin() + y * n, n, atlas.begin() + ((face / 3 * n + y) * 3 + face % 3) * n);
    }
    std::vector<uint32_t> exterior;
    for (size_t i = 0; i < visible.size(); ++i)
        if (visible[i])
            exterior.insert(
                exterior.end(), soup.indices.begin() + i * 3, soup.indices.begin() + i * 3 + 3);
    if (exterior.empty())
        throw std::runtime_error("Empty visibility samples");
    const size_t visibleCount = exterior.size() / 3;
    std::vector<uint32_t> indices;
    float error = 0;
    if (visibleCount <= size_t(target)) {
        indices = std::move(exterior);
    } else {
        indices.resize(exterior.size());
        const size_t count = meshopt_simplifySloppy(indices.data(),
                                                    exterior.data(),
                                                    exterior.size(),
                                                    &soup.vertices[0].p.x,
                                                    soup.vertices.size(),
                                                    sizeof(Vertex),
                                                    nullptr,
                                                    size_t(target) * 3,
                                                    1.f,
                                                    &error);
        indices.resize(count);
    }
    std::vector<ProxyVertex> proxy;
    std::vector<uint32_t> triangles;
    // Keep connectivity for the importer and its meshlet/LOD passes. Only
    // split a shared vertex where the projection changes atlas tile.
    std::map<std::pair<uint32_t, int>, uint32_t> corners;
    for (size_t i = 0; i < indices.size(); i += 3) {
        const auto* t = &indices[i];
        const vec3 a = soup.vertices[t[0]].p, b = soup.vertices[t[1]].p, c = soup.vertices[t[2]].p;
        const vec3 cross = glm::cross(b - a, c - a);
        if (glm::dot(cross, cross) < 1e-14f)
            continue;
        const vec3 normal = glm::normalize(cross);
        int axis = 0;
        for (int j = 1; j < 3; ++j)
            if (std::abs(normal[j]) > std::abs(normal[axis]))
                axis = j;
        const int face = 2 * axis + (normal[axis] < 0);
        const vec2 tile(face % 3, face / 3);
        for (int j = 0; j < 3; ++j) {
            const auto [it, added] = corners.try_emplace({t[j], face}, uint32_t(proxy.size()));
            if (added) {
                const vec3 p = soup.vertices[t[j]].p;
                proxy.push_back(
                    {p, vec3(0), (tile + vec2(views[face].Project(p)) / float(n)) / vec2(3, 2)});
            }
            proxy[it->second].normal += cross;
            triangles.push_back(it->second);
        }
    }
    for (auto& vertex : proxy)
        vertex.normal = glm::normalize(vertex.normal);
    WriteProxy(output, proxy, triangles, atlas, n);
    std::cout << "opaque=" << soup.materials.size() << " visible=" << visibleCount
              << " proxy=" << triangles.size() / 3 << " relativeError=" << error
              << " atlas=" << n * 3 << "x" << n * 2 << " materials=" << paints.size() << "\n";
}
int Number(std::string_view value, int lo, int hi) {
    int n = 0;
    const auto r = std::from_chars(value.data(), value.data() + value.size(), n);
    if (r.ec != std::errc{} || r.ptr != value.data() + value.size() || n < lo || n > hi)
        throw std::runtime_error("Invalid budget or resolution");
    return n;
}
} // namespace

int main(int argc, char** argv) {
    if (argc < 3 || argc > 5 || fs::path(argv[2]).extension() != ".gltf") {
        std::cerr << "Usage: HlodBake input.gltf output.gltf [triangles 12..1000000] [face size "
                     "32..2048]\n";
        return 64;
    }
    try {
        Bake(argv[1],
             argv[2],
             argc > 3 ? Number(argv[3], 12, 1000000) : 8000,
             argc > 4 ? Number(argv[4], 32, 2048) : 512);
    } catch (const std::exception& e) {
        std::cerr << "HlodBake: " << e.what() << '\n';
        return 1;
    }
    return 0;
}
