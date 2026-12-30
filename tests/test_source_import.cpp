// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier-Identifier: MIT

// source-import tests: the multi-format mesh-import lane
// (LoadModelFromSourceFile + ImportMeshSource) — the format adapters
// behind the shared gate, GPU-free (offline-mode derivations into temp
// dirs). What this pins:
//
//   1. the format gate itself (source_formats.h): .gltf/.glb/.obj are
//      mesh sources, everything else is not; the meta sidecar of every
//      source format is the ledger sidecar.
//   2. GLB loads (the old loader routed GLB through the ASCII JSON
//      parse — every binary .glb failed; the fix sniffs the magic).
//   3. EMBEDDED textures work: GLB bufferView images and glTF data:
//      URIs EXTRACT to <stem>_<srcext>_img<N>.<ext> sidecar files that
//      the material artifact references, the dependency enumeration
//      stages, and the digest covers (idempotently — a re-import of an
//      unchanged source is NOT stale).
//   4. OBJ imports end-to-end: geometry derives, the .material assets
//      carry the MTL map refs, the .mtl is a DIGEST dependency (an
//      .mtl edit re-derives, the family identity carries), and a
//      MISSING material library fails loudly.

#include <ktx.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <vector>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <Engine/App/world_page.h>
#include <Engine/Placement/canopy_indices.h>
#include <source_import/asset_export.h>
#include <source_import/gltf.h>
#include <source_import/source_formats.h>
#ifdef TOURMALINE_WITH_USD
#include <source_import/usd_adapter.h>
#endif

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const char* name) {
    ++g_checks;
    std::cout << (cond ? "PASS " : "FAIL ") << name << "\n";
    if (!cond)
        ++g_failures;
}

namespace fs = std::filesystem;

void TestCanopyIndices() {
    tour::MeshData mesh;
    const auto triangle = [&](float u, int blue, int alpha) {
        for (int j = 0; j < 3; ++j) {
            tour::MeshVertex v{};
            v.pos = glm::vec3(float(j == 1), float(j == 2), float(mesh.indices.size() / 3));
            v.color = glm::vec4(0.f, 0.f, blue / 255.f, alpha / 255.f);
            v.texCoord = glm::vec2(u, 0.f);
            mesh.indices.push_back(uint32_t(mesh.vertices.size()));
            mesh.vertices.push_back(v);
        }
    };
    triangle(.1f, 29, 128);    // litter
    triangle(-16.f, 127, 0);   // exposed
    triangle(.1f, 17, 128);    // needle carrier, permanent
    triangle(-16.f, 128, 0);   // sheltered
    triangle(-8.001f, 129, 0); // half rounds to -8, permanent
    triangle(-24.f, 255, 0);   // open lower bound, permanent
    triangle(-17.f, 240, 0);   // sheltered
    mesh.surfaces.push_back({0, uint32_t(mesh.indices.size()), 0});
    const auto original = mesh.indices;
    auto skipped = mesh;
    skipped.skin.resize(mesh.vertices.size());
    tour::canopy::Partition(skipped);
    Check(skipped.indices == original, "canopy.preserve-skinned");
    skipped.skin.clear();
    skipped.surfaces.push_back({});
    tour::canopy::Partition(skipped);
    Check(skipped.indices == original, "canopy.preserve-submeshes");
    skipped.surfaces.clear();
    std::swap(skipped.indices[1], skipped.indices[4]);
    const auto mixed = skipped.indices;
    tour::canopy::Partition(skipped);
    Check(skipped.indices == mixed, "canopy.preserve-mixed-triangle");

    tour::canopy::Partition(mesh);
    Check(mesh.indices == std::vector<uint32_t>{6,  7,  8,  12, 13, 14, 15, 16, 17, 9, 10,
                                                11, 18, 19, 20, 3,  4,  5,  0,  1,  2} &&
              mesh.surfaces.size() == 1 && mesh.surfaces[0].indexCount == original.size(),
          "canopy.stable-partition-packed-tags");

    // Both spans start at odd addresses, as in a packed variable-size entry.
    std::vector<uint8_t> bytes(1 + mesh.vertices.size() * sizeof(tour::PackedVertexShading));
    for (size_t i = 0; i < mesh.vertices.size(); ++i) {
        tour::PackedVertexShading v{};
        v.color = smvk::vertexpack::PackColorUnorm8(mesh.vertices[i].color);
        v.uv = smvk::vertexpack::PackUvHalf(mesh.vertices[i].texCoord);
        std::memcpy(bytes.data() + 1 + i * sizeof(v), &v, sizeof(v));
    }
    const auto read = [&](const std::vector<uint32_t>& indices) {
        std::vector<uint8_t> ib(1 + indices.size() * sizeof(uint32_t));
        std::memcpy(ib.data() + 1, indices.data(), ib.size() - 1);
        return tour::canopy::ReadRanges(std::span(bytes).subspan(1), std::span(ib).subspan(1));
    };
    const auto ranges = read(mesh.indices);
    Check(ranges.permanent == 9 && ranges.sheltered == 15 && ranges.winter == 18,
          "canopy.unaligned-prefix-lengths");
    smvk::CookedMeshlets cooked;
    smvk::MeshletStats stats;
    smvk::MeshletConfig config;
    config.enabled = true;
    Check(smvk::BuildMeshletsForUpload(mesh, config, &cooked, &stats) &&
              stats.totalTriangles == 7 && stats.meshletCount == cooked.meshlets.size(),
          "canopy.cook-all-layers");
    const auto tiers = tour::canopy::ReadRanges(mesh, &cooked);
    Check(tiers.meshletEnds[0] && tiers.meshletEnds[0] < tiers.meshletEnds[1] &&
              tiers.meshletEnds[1] < tiers.meshletEnds[2] &&
              tiers.meshletEnds[2] < cooked.meshlets.size(),
          "canopy.disjoint-cluster-windows");
    if (cooked.meshlets.size() > 1) {
        std::swap(cooked.meshlets.front(), cooked.meshlets.back());
        const auto mixedTiers = tour::canopy::ReadRanges(mesh, &cooked);
        Check(!mixedTiers.meshletEnds[0] && mixedTiers.permanent == 9,
              "canopy.mixed-clusters-keep-indexed-prefix");
        std::swap(cooked.meshlets.front(), cooked.meshlets.back());
    }
    // The same pair of opposing faces should stay together only for a
    // verified seasonal canopy. Ordinary geometry still gets facing repair.
    auto pair = mesh;
    pair.surfaces.clear();
    pair.indices = {6, 7, 8, 8, 7, 6, 9, 10, 11};
    smvk::CookedMeshlets leaf;
    smvk::MeshletStats leafStats;
    Check(smvk::BuildMeshletsForUpload(pair, config, &leaf, &leafStats) &&
              leafStats.splitMeshlets == 0 && leaf.meshlets.size() == 2 &&
              leaf.meshlets.front().triangleCount == 2 && leafStats.degenerateCones == 1 &&
              tour::canopy::ReadRanges(pair, &leaf).meshletEnds[0] == 1,
          "canopy.paired-faces-stay-local");
    bool enclosed = !leaf.meshlets.empty();
    for (const auto& cluster : leaf.meshlets)
        for (uint32_t j = 0; j < cluster.vertexCount; ++j) {
            const auto v = leaf.vertices[cluster.vertexOffset + j];
            enclosed &= glm::distance(pair.vertices[v].pos, cluster.boundCenter) <=
                        cluster.boundRadius + 1e-5f;
        }
    Check(enclosed, "canopy.paired-faces-bounds");
    pair.indices.resize(6);
    Check(smvk::BuildMeshletsForUpload(pair, config, &leaf, &leafStats) &&
              leafStats.splitMeshlets != 0 && leafStats.totalTriangles == 2,
          "canopy.ordinary-mesh-keeps-cone-repair");
    Check(!read(original).permanent, "canopy.unsorted-falls-back");
    auto bad = mesh.indices;
    bad[1] = UINT32_MAX;
    Check(!read(bad).permanent, "canopy.reject-oob-before-tail");
    bad = mesh.indices;
    bad.back() = UINT32_MAX;
    Check(!read(bad).permanent, "canopy.reject-oob-tail");
    bad.back() = 3;
    Check(!read(bad).permanent, "canopy.reject-mixed-tail");
    bad = mesh.indices;
    bad[10] = 4;
    Check(!read(bad).permanent, "canopy.reject-mixed-retention");
    bad = mesh.indices;
    bad.resize(9);
    Check(!read(bad).permanent, "canopy.permanent-only");
    bad = mesh.indices;
    bad.resize(18);
    Check(read(bad).winter == 18, "canopy.litter-optional");
    bad.pop_back();
    Check(!read(bad).permanent, "canopy.reject-incomplete-triangle");

    auto page = std::make_unique<tour::WorldPage>(nullptr);
    page->SetOfflineMode(true);
    const auto h = page->UploadMesh(mesh);
    smvk::StaticGeometrySource src{};
    src.vertexCount = uint32_t(mesh.vertices.size());
    src.indexCount = uint32_t(mesh.indices.size());
    src.shadeSrc = 1;
    src.idxSrc = bytes.size();
    bytes.resize(bytes.size() + mesh.indices.size() * sizeof(uint32_t));
    std::memcpy(
        bytes.data() + src.idxSrc, mesh.indices.data(), mesh.indices.size() * sizeof(uint32_t));
    auto absolute = src;
    absolute.shadeSrc += 300;
    absolute.idxSrc += 300;
    page->staticMeshes.get(h)->meshlets = cooked;
    page->RegisterCanopyRanges(h, absolute, bytes, 300);
    Check(page->CanopyRanges(h).meshletEnds == tiers.meshletEnds,
          "canopy.register-cluster-windows");
    Check(page->CanopyRanges(h).permanent == 9, "canopy.absolute-entry");
    page->DestroyMesh(h);
    const auto fresh = page->UploadMesh(mesh);
    Check(fresh.index() == h.index() && fresh.gen() != h.gen() &&
              !page->CanopyRanges(fresh).permanent && !page->CanopyRanges(h).permanent,
          "canopy.no-leak-on-slot-reuse");
    page->RegisterCanopyRanges(fresh, src, bytes);
    page->RegisterCanopyRanges(h, mesh);
    Check(!page->CanopyRanges(fresh).meshletEnds[0], "canopy.no-clusters-on-recycled-handle");
    Check(page->CanopyRanges(fresh).winter == 18 && !page->CanopyRanges(h).permanent,
          "canopy.rebased-promotion");
    page->RegisterCanopyRanges(fresh, src, std::span(bytes).first(bytes.size() - 1));
    Check(!page->CanopyRanges(fresh).permanent, "canopy.truncated-page");
    src.idxSrc = UINT64_MAX;
    page->RegisterCanopyRanges(fresh, src, bytes);
    Check(!page->CanopyRanges(fresh).permanent, "canopy.offset-overflow");
    page.reset();

    // Both loose editor routes must agree with the pak scanner. A non-plant
    // can carry the exact same bytes without opting into seasonal draws.
    const auto loose = [&](bool plant) {
        auto p = std::make_unique<tour::WorldPage>(nullptr);
        p->SetOfflineMode(true);
        tour::addNode(p->m_hierarchy, -1, 0);
        smvk::source::Scene scene;
        scene.nodes.emplace_back().mesh = 0;
        scene.roots = {0};
        auto& m = scene.materials.emplace_back();
        m.vegetation = plant;
        m.alphaMode = smvk::source::AlphaMode::Mask;
        auto& prim = scene.meshes.emplace_back().primitives.emplace_back();
        prim.material = 0;
        prim.hasColors = prim.hasUv0 = prim.hasTangents = prim.hasNormals = true;
        prim.indices = plant ? original : mesh.indices;
        for (const auto& v : mesh.vertices) {
            auto& out = prim.vertices.emplace_back();
            out.position = v.pos;
            out.color = v.color;
            out.uv0 = v.texCoord;
        }
        SourceSceneImporter importer(*p, scene, "fixture.gltf");
        smvk::MeshOptConfig config{};
        config.enabled = false;
        importer.setMeshOptConfig(config);
        importer.import(0);
        const auto h = p->staticMeshes.getHandle(0);
        return p->staticMeshes.numObjects() == 1 &&
               p->CanopyRanges(h).sheltered == (plant ? 15u : 0u);
    };
    Check(loose(true) && loose(false), "canopy.loose-gltf-material-gate");

    // Same four vertices and two triangles. Only a tagged plant gets a
    // placement cluster below the ordinary GPU-driven triangle floor.
    const auto looseCard = [](bool plant, bool enable) {
        auto p = std::make_unique<tour::WorldPage>(nullptr);
        p->SetOfflineMode(true);
        tour::addNode(p->m_hierarchy, -1, 0);
        smvk::source::Scene scene;
        scene.nodes.emplace_back().mesh = 0;
        scene.roots = {0};
        auto& m = scene.materials.emplace_back();
        m.vegetation = plant;
        m.alphaMode = smvk::source::AlphaMode::Mask;
        auto& prim = scene.meshes.emplace_back().primitives.emplace_back();
        prim.material = 0;
        prim.hasColors = prim.hasUv0 = prim.hasTangents = prim.hasNormals = true;
        prim.indices = {0, 1, 2, 1, 3, 2};
        for (int i = 0; i < 4; ++i) {
            auto& v = prim.vertices.emplace_back();
            v.position = glm::vec3(float(i & 1), float(i >> 1), 0.f);
            v.color = glm::vec4(1.f);
            v.uv0 = glm::vec2(v.position) * 2.f - 1.f;
        }
        SourceSceneImporter importer(*p, scene, "card.gltf");
        importer.setModelUriBase("card.gltf");
        smvk::MeshletConfig cfg{};
        cfg.enabled = enable;
        importer.setMeshletConfig(cfg);
        importer.import(0);
        if (p->staticMeshes.numObjects() != 1)
            return false;
        const auto& clusters = p->staticMeshes.get(p->staticMeshes.getHandle(0))->meshlets;
        if (!plant || !enable)
            return !clusters || clusters->empty();
        return clusters && clusters->meshlets.size() == 1 &&
               clusters->meshlets[0].triangleCount == 2 && clusters->meshlets[0].vertexCount == 4;
    };
    Check(looseCard(true, true), "canopy.small-prototype-has-placement-cluster");
    Check(looseCard(true, false), "canopy.small-prototype-opt-out");
    Check(looseCard(false, true), "canopy.small-prop-keeps-ordinary-floor");

    smvk::assets::MeshAsset asset;
    asset.nodes = {{-1, 0}, {0, 1}};
    asset.instances = {{1, 0, "tree"}};
    auto& geo = asset.geometry.emplace_back();
    geo.uriFragment = "mesh.0/prim.0";
    geo.indices = mesh.indices;
    geo.positions.resize(mesh.vertices.size());
    geo.shading.resize(mesh.vertices.size());
    std::memcpy(geo.shading.data(), bytes.data() + 1, geo.shading.size() * sizeof(geo.shading[0]));
    asset.lodChains.emplace_back().emplace_back().geo = geo;
    smvk::assets::AssetManifest manifest;
    manifest.entries.push_back({smvk::assets::AssetKind::Material, "tree.material", "tree"});
    const auto sibling = [](const std::string&) -> std::optional<std::vector<uint8_t>> {
        const std::string text = "guid=tree\nvegetation=1\nalphaMode=mask\n";
        return std::vector<uint8_t>(text.begin(), text.end());
    };
    const auto packed = [&](uint32_t expected) {
        auto p = std::make_unique<tour::WorldPage>(nullptr);
        p->SetOfflineMode(true);
        const int root = tour::addNode(p->m_hierarchy, -1, 0);
        const auto built = BuildFromMeshAsset(
            *p, nullptr, asset, manifest, "fixture.geometry", root, {}, false, nullptr, sibling);
        return built == asset.nodes.size() - 1 && p->staticMeshes.numObjects() == 2 &&
               p->CanopyRanges(p->staticMeshes.getHandle(0)).winter == expected &&
               p->CanopyRanges(p->staticMeshes.getHandle(1)).winter == expected;
    };
    Check(packed(18), "canopy.loose-geometry-with-lod");
    asset.nodes.push_back({0, 1});
    asset.instances.push_back({2, 0, ""});
    Check(packed(0), "canopy.loose-shared-unbound-material");
}

// ---- scratch content builders -------------------------------------------

void WriteBytes(const fs::path& p, const void* data, size_t n) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    f.write(static_cast<const char*>(data), std::streamsize(n));
}

void WriteText(const fs::path& p, const std::string& text) {
    WriteBytes(p, text.data(), text.size());
}

// A small valid PNG (4x4 RGBA), generated in-process through the
// vendored stb_image_write — the import's KTX transcode must accept it.
std::vector<uint8_t> MakePng() {
    unsigned char px[4 * 4 * 4];
    for (int y = 0; y < 4; ++y)
        for (int x = 0; x < 4; ++x) {
            unsigned char* q = px + (size_t(y) * 4 + x) * 4;
            q[0] = static_cast<unsigned char>(40 + x * 50);
            q[1] = static_cast<unsigned char>(40 + y * 50);
            q[2] = 200;
            q[3] = 255;
        }
    int len = 0;
    unsigned char* enc = stbi_write_png_to_mem(px, 4 * 4, 4, 4, 4, &len);
    if (!enc)
        return {};
    std::vector<uint8_t> out(enc, enc + len);
    STBIW_FREE(enc);
    return out;
}

std::string Base64(const std::vector<uint8_t>& bytes) {
    static const char* tab = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::string out;
    for (size_t i = 0; i < bytes.size(); i += 3) {
        const uint32_t b0 = bytes[i];
        const uint32_t b1 = i + 1 < bytes.size() ? bytes[i + 1] : 0;
        const uint32_t b2 = i + 2 < bytes.size() ? bytes[i + 2] : 0;
        const uint32_t v = (b0 << 16) | (b1 << 8) | b2;
        out += tab[(v >> 18) & 63];
        out += tab[(v >> 12) & 63];
        out += (i + 1 < bytes.size()) ? tab[(v >> 6) & 63] : '=';
        out += (i + 2 < bytes.size()) ? tab[v & 63] : '=';
    }
    return out;
}

// The one-triangle BIN payload shared by the glTF/GLB builders:
// positions (3 x float3) then normals (3 x float3) then indices
// (3 x uint16). 78 bytes; the trailing PNG (when present) lands at the
// 4-aligned offset 76 — indices take 6 bytes, 72..78, so the image
// bufferView starts at 80 to keep every offset 4-aligned.
struct TriBin {
    std::vector<uint8_t> bytes;
    size_t imageOffset = 0;

    TriBin(const std::vector<uint8_t>* png) {
        const float pos[9] = {0, 0, 0, 1, 0, 0, 0, 1, 0};
        const float nrm[9] = {0, 0, 1, 0, 0, 1, 0, 0, 1};
        const uint16_t idx[3] = {0, 1, 2};
        auto put = [&](const void* p, size_t n) {
            const uint8_t* b = static_cast<const uint8_t*>(p);
            bytes.insert(bytes.end(), b, b + n);
        };
        put(pos, sizeof(pos));
        put(nrm, sizeof(nrm));
        put(idx, sizeof(idx));
        while (bytes.size() % 4)
            bytes.push_back(0);
        imageOffset = bytes.size();
        if (png) {
            bytes.insert(bytes.end(), png->begin(), png->end());
            while (bytes.size() % 4)
                bytes.push_back(0);
        }
    }
};

std::string TriJson(const TriBin& bin, const std::vector<uint8_t>& png) {
    std::ostringstream j;
    j << "{\"asset\":{\"version\":\"2.0\"},"
         "\"scene\":0,"
         "\"scenes\":[{\"nodes\":[0]}],"
         "\"nodes\":[{\"name\":\"Tri\",\"mesh\":0}],"
         "\"meshes\":[{\"primitives\":[{\"attributes\":"
         "{\"POSITION\":0,\"NORMAL\":1},\"indices\":2,\"material\":0}]}],"
         "\"materials\":[{\"pbrMetallicRoughness\":"
         "{\"baseColorTexture\":{\"index\":0}}}],"
         "\"textures\":[{\"source\":0}],"
         "\"images\":[{\"bufferView\":3,\"mimeType\":\"image/png\"}],"
         "\"accessors\":["
         "{\"bufferView\":0,\"componentType\":5126,\"count\":3,"
         "\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[1,1,0]},"
         "{\"bufferView\":1,\"componentType\":5126,\"count\":3,"
         "\"type\":\"VEC3\",\"min\":[0,0,1],\"max\":[0,0,1]},"
         "{\"bufferView\":2,\"componentType\":5123,\"count\":3,"
         "\"type\":\"SCALAR\",\"min\":[0],\"max\":[2]}],"
         "\"bufferViews\":["
         "{\"buffer\":0,\"byteOffset\":0,\"byteLength\":36},"
         "{\"buffer\":0,\"byteOffset\":36,\"byteLength\":36},"
         "{\"buffer\":0,\"byteOffset\":72,\"byteLength\":6},"
         "{\"buffer\":0,\"byteOffset\":"
      << bin.imageOffset << ",\"byteLength\":" << png.size()
      << "}],"
         "\"buffers\":[{\"byteLength\":"
      << bin.bytes.size() << "}]}";
    return j.str();
}

// A minimal binary GLB: 12-byte header + JSON chunk (space-padded) +
// BIN chunk (zero-padded).
void WriteGlb(const fs::path& p, const std::string& json, const std::vector<uint8_t>& bin) {
    auto push32 = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int i = 0; i < 4; ++i)
            v.push_back(uint8_t(x >> (8 * i)));
    };
    auto chunk = [&](uint32_t type, const void* data, size_t n, uint8_t pad) {
        const size_t padded = (n + 3) & ~size_t(3);
        std::vector<uint8_t> c;
        push32(c, uint32_t(padded));
        push32(c, type);
        const uint8_t* b = static_cast<const uint8_t*>(data);
        c.insert(c.end(), b, b + n);
        c.resize(c.size() + (padded - n), pad);
        return c;
    };
    std::vector<uint8_t> out;
    out.insert(out.end(), {'g', 'l', 'T', 'F'});
    push32(out, 2); // version
    const std::vector<uint8_t> jsonChunk = chunk(0x4E4F534A, json.data(), json.size(), 0x20);
    const std::vector<uint8_t> binChunk = chunk(0x004E4942, bin.data(), bin.size(), 0);
    const uint32_t total = uint32_t(12 + jsonChunk.size() + binChunk.size());
    push32(out, total);
    out.insert(out.end(), jsonChunk.begin(), jsonChunk.end());
    out.insert(out.end(), binChunk.begin(), binChunk.end());
    WriteBytes(p, out.data(), out.size());
}

// ---- 1) the shared format gate ------------------------------------------

void TestFormatGate() {
    using smvk::assets::IsMeshSourceExtension;
    using smvk::assets::IsMeshSourceFile;
    using smvk::assets::IsMeshSourceMetaSidecar;
    Check(IsMeshSourceExtension(".gltf") && IsMeshSourceExtension(".glb") &&
              IsMeshSourceExtension(".obj"),
          "formats.gate.sources");
    Check(IsMeshSourceExtension(".GLB") && IsMeshSourceExtension(".Obj"),
          "formats.gate.case-insensitive");
#ifdef TOURMALINE_WITH_USD
    Check(IsMeshSourceExtension(".usd") && IsMeshSourceExtension(".usda") &&
              IsMeshSourceExtension(".usdc") && IsMeshSourceExtension(".USDZ"),
          "formats.gate.usd");
    Check(IsMeshSourceMetaSidecar("stage.usd.meta"), "formats.gate.usd.meta");
#else
    Check(!IsMeshSourceExtension(".usd"), "formats.gate.usd.disabled");
#endif
    Check(!IsMeshSourceExtension(".fbx") && !IsMeshSourceExtension(".dae") &&
              !IsMeshSourceExtension("") && !IsMeshSourceExtension(".geometry") &&
              !IsMeshSourceExtension(".tour"),
          "formats.gate.non-sources");
    Check(IsMeshSourceFile(fs::path("content/models/a/bistro.GLB")) &&
              !IsMeshSourceFile(fs::path("x.png")),
          "formats.gate.path");
    Check(IsMeshSourceMetaSidecar("knight.gltf.meta") &&
              IsMeshSourceMetaSidecar("bistro.glb.meta") &&
              IsMeshSourceMetaSidecar("statue.obj.meta"),
          "formats.gate.meta-sidecars");
    Check(!IsMeshSourceMetaSidecar("knight.gltf") &&
              !IsMeshSourceMetaSidecar("brick.texture.meta") &&
              !IsMeshSourceMetaSidecar("foo.meta") && !IsMeshSourceMetaSidecar("meta"),
          "formats.gate.meta-sidecars-reject");
}

// ---- 2) GLB (binary) ------------------------------------------------------

void TestGlbBinary() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / "tourmaline_srcimport_glbbinary";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path glb = dir / "tri.glb";
    {
        const TriBin bin(nullptr);
        // A textureless variant of TriJson: same builder minus the
        // material/texture/image rows.
        std::ostringstream j;
        j << "{\"asset\":{\"version\":\"2.0\"},"
             "\"scene\":0,\"scenes\":[{\"nodes\":[0]}],"
             "\"nodes\":[{\"name\":\"Tri\",\"mesh\":0}],"
             "\"meshes\":[{\"primitives\":[{\"attributes\":"
             "{\"POSITION\":0,\"NORMAL\":1},\"indices\":2}]}],"
             "\"accessors\":["
             "{\"bufferView\":0,\"componentType\":5126,\"count\":3,"
             "\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[1,1,0]},"
             "{\"bufferView\":1,\"componentType\":5126,\"count\":3,"
             "\"type\":\"VEC3\",\"min\":[0,0,1],\"max\":[0,0,1]},"
             "{\"bufferView\":2,\"componentType\":5123,\"count\":3,"
             "\"type\":\"SCALAR\",\"min\":[0],\"max\":[2]}],"
             "\"bufferViews\":["
             "{\"buffer\":0,\"byteOffset\":0,\"byteLength\":36},"
             "{\"buffer\":0,\"byteOffset\":36,\"byteLength\":36},"
             "{\"buffer\":0,\"byteOffset\":72,\"byteLength\":6}],"
             "\"buffers\":[{\"byteLength\":"
          << bin.bytes.size() << "}]}";
        WriteGlb(glb, j.str(), bin.bytes);
    }
    // THE BUG this pins: the old single ASCII load path failed every
    // binary GLB outright.
    tinygltf::Model model;
    Check(LoadModelFromSourceFile(model, glb.string().c_str()), "import.glb-binary.parse");
    Check(model.meshes.size() == 1 && model.buffers.size() == 1, "import.glb-binary.model-shape");

    smvk::source::Scene source;
    std::string conversionError;
    Check(DecodeGltfSourceScene(model, source, &conversionError), "import.glb-binary.native-scene");
    Check(conversionError.empty() && source.nodes.size() == 1 && source.meshes.size() == 1 &&
              source.activeRoots == std::vector<uint32_t>{0},
          "import.glb-binary.native-hierarchy");
    Check(source.meshes[0].primitives.size() == 1 &&
              source.meshes[0].primitives[0].vertices.size() == 3 &&
              source.meshes[0].primitives[0].indices.size() == 3,
          "import.glb-binary.native-geometry");

    smvk::assets::AssetManifest man;
    std::string err;
    smvk::assets::DeriveConfig cfg{};
    smvk::assets::DeriveStats stats;
    Check(smvk::assets::ImportMeshSource(glb, "", nullptr, cfg, man, &stats, &err),
          "import.glb-binary.derive");
    Check(err.empty(), "import.glb-binary.no-err");
    smvk::assets::MeshAsset asset;
    std::string aerr;
    Check(smvk::assets::LoadMeshAsset(fs::path(glb).replace_extension(".geometry"), asset, aerr),
          "import.glb-binary.geometry-parses");
    Check(asset.geometry.size() == 1 && asset.geometry[0].indices.size() == 3,
          "import.glb-binary.geometry-triangle");
    Check(!smvk::assets::MeshArtifactStale(glb, cfg), "import.glb-binary.not-stale");
    // A source edit flips the content digest.
    {
        std::ofstream f(glb, std::ios::binary | std::ios::app);
        f.put(0);
    }
    Check(smvk::assets::MeshArtifactStale(glb, cfg), "import.glb-binary.stale-after-edit");
    fs::remove_all(dir, ec);
}

// ---- 3) embedded textures (GLB bufferView + glTF data: URI) --------------

// The shared body: import `source` (which must reference ONE embedded
// PNG image through its baseColorTexture), then verify the extraction
// contract — sidecar file present, the material artifact references
// it, the dependency enumeration stages it, re-import is idempotent.
void TestEmbeddedTexture(const fs::path& source, const char* stemTag) {
    std::error_code ec;
    smvk::assets::DeriveConfig cfg{};
    smvk::assets::AssetManifest man;
    std::string err;
    smvk::assets::DeriveStats stats;
    Check(smvk::assets::ImportMeshSource(source, "", nullptr, cfg, man, &stats, &err),
          (std::string("import.") + stemTag + ".derive").c_str());

    const std::string sidecarName = std::string("packed_") + stemTag + "_img0.png";
    const fs::path sidecar = source.parent_path() / sidecarName;
    Check(fs::is_regular_file(sidecar, ec),
          (std::string("import.") + stemTag + ".sidecar-extracted").c_str());

    // The material artifact binds the EXTRACTED sidecar as its
    // baseColor source (empty path = the old silent drop this fixes).
    std::string matFile;
    for (const auto& e : man.entries)
        if (e.kind == smvk::assets::AssetKind::Material) {
            matFile = e.file;
            break;
        }
    smvk::assets::MaterialAsset mat;
    std::string merr;
    Check(!matFile.empty() &&
              smvk::assets::LoadMaterialAsset(source.parent_path() / matFile, mat, merr),
          (std::string("import.") + stemTag + ".material-parses").c_str());
    Check(mat.info.translucency == (source.extension() == ".gltf" ? 0.32f : 0.0f),
          (std::string("import.") + stemTag + ".thin-backlight").c_str());
    Check(mat.info.keepBackfaceNormals == (source.extension() == ".gltf"),
          (std::string("import.") + stemTag + ".keep-backface-normals").c_str());
    Check(mat.baseColor.path == sidecarName,
          (std::string("import.") + stemTag + ".material-references-extracted").c_str());

    // The project-import dependency enumeration carries the sidecar
    // (it stages exactly this set beside the project copy).
    std::vector<std::string> deps = smvk::assets::GltfExternalDependencies(source);
    Check(std::find(deps.begin(), deps.end(), sidecarName) != deps.end(),
          (std::string("import.") + stemTag + ".dependency-staged").c_str());

    // Idempotence: a re-import of the unchanged source keeps the family
    // identity and is NOT stale (write-if-changed + digest stability).
    smvk::assets::AssetManifest man2;
    std::string err2;
    Check(smvk::assets::ImportMeshSource(source, "", nullptr, cfg, man2, nullptr, &err2),
          (std::string("import.") + stemTag + ".reimport").c_str());
    Check(man2.guid == man.guid, (std::string("import.") + stemTag + ".identity-carries").c_str());
    Check(!smvk::assets::MeshArtifactStale(source, cfg),
          (std::string("import.") + stemTag + ".reimport-not-stale").c_str());
}

void TestGlbEmbeddedTexture() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / "tourmaline_srcimport_glbtext";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::vector<uint8_t> png = MakePng();
    Check(!png.empty(), "import.glb-texture.png-generated");
    const fs::path glb = dir / "packed.glb";
    {
        const TriBin bin(&png);
        WriteGlb(glb, TriJson(bin, png), bin.bytes);
    }
    TestEmbeddedTexture(glb, "glb");

    // Same payload as a data: URI in an ASCII .gltf (the base64
    // embedded-texture lane of the same fix).
    const fs::path gltf = dir / "packed.gltf";
    {
        const TriBin bin(nullptr);
        std::ostringstream j;
        j << "{\"asset\":{\"version\":\"2.0\"},"
             "\"scene\":0,\"scenes\":[{\"nodes\":[0]}],"
             "\"nodes\":[{\"name\":\"Tri\",\"mesh\":0}],"
             "\"meshes\":[{\"primitives\":[{\"attributes\":"
             "{\"POSITION\":0,\"NORMAL\":1},\"indices\":2,\"material\":0}]}],"
             "\"materials\":[{\"extensions\":{\"SMVK_materials_translucency\":{"
             "\"factor\":0.32,\"keepBackfaceNormals\":true}},"
             "\"pbrMetallicRoughness\":"
             "{\"baseColorTexture\":{\"index\":0}}}],"
             "\"textures\":[{\"source\":0}],"
             "\"images\":[{\"uri\":\"data:image/png;base64,"
          << Base64(png)
          << "\"}],"
             "\"accessors\":["
             "{\"bufferView\":0,\"componentType\":5126,\"count\":3,"
             "\"type\":\"VEC3\",\"min\":[0,0,0],\"max\":[1,1,0]},"
             "{\"bufferView\":1,\"componentType\":5126,\"count\":3,"
             "\"type\":\"VEC3\",\"min\":[0,0,1],\"max\":[0,0,1]},"
             "{\"bufferView\":2,\"componentType\":5123,\"count\":3,"
             "\"type\":\"SCALAR\",\"min\":[0],\"max\":[2]}],"
             "\"bufferViews\":["
             "{\"buffer\":0,\"byteOffset\":0,\"byteLength\":36},"
             "{\"buffer\":0,\"byteOffset\":36,\"byteLength\":36},"
             "{\"buffer\":0,\"byteOffset\":72,\"byteLength\":6}],"
             "\"buffers\":[{\"uri\":\"data:application/octet-stream;"
             "base64,AAAAAAAAAAAAAAAAAACAPwAAAAAAAAAAAAAAAAAAgD8AAAAA"
             "AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAAAAAAAAAAAAIA/AAABAAIA\","
             "\"byteLength\":78}]}";
        WriteText(gltf, j.str());
    }
    TestEmbeddedTexture(gltf, "gltf");
    fs::remove_all(dir, ec);
}

// ---- 4) OBJ ---------------------------------------------------------------

void WriteObjFamily(const fs::path& dir) {
    std::error_code ec;
    fs::create_directories(dir, ec);
    // Two shapes, two materials, one map_Kd onto a real PNG (the
    // import's KTX transcode must accept it — a broken ref fails the
    // import loudly, which is exactly what makes this a real test).
    const std::vector<uint8_t> png = MakePng();
    WriteBytes(dir / "check.png", png.data(), png.size());
    WriteText(dir / "shapes.mtl",
              "newmtl Red\n"
              "Kd 1 0 0\n"
              "map_Kd check.png\n"
              "newmtl Green\n"
              "Kd 0 1 0\n"
              "Ke 0.25 0 0\n");
    WriteText(dir / "shapes.obj",
              "mtllib shapes.mtl\n"
              "o TriA\n"
              "v 0 0 0\n"
              "v 1 0 0\n"
              "v 0 1 0\n"
              "vn 0 0 1\n"
              "vt 0 0\n"
              "vt 1 0\n"
              "vt 0 1\n"
              "usemtl Red\n"
              "f 1/1/1 2/2/1 3/3/1\n"
              "o TriB\n"
              "v 2 0 0\n"
              "v 3 0 0\n"
              "v 2 1 0\n"
              "vn 0 0 1\n"
              "vt 0 0\n"
              "vt 1 0\n"
              "vt 0 1\n"
              "usemtl Green\n"
              "f 4/4/2 5/5/2 6/6/2\n");
}

void TestObj() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / "tourmaline_srcimport_obj";
    fs::remove_all(dir, ec);
    WriteObjFamily(dir);
    const fs::path obj = dir / "shapes.obj";
    smvk::assets::DeriveConfig cfg{};

    // The dependency enumeration: the .mtl + the map_Kd image (the
    // project import stages exactly this set beside the source).
    {
        const std::vector<std::string> deps = smvk::assets::GltfExternalDependencies(obj);
        Check(std::find(deps.begin(), deps.end(), "shapes.mtl") != deps.end() &&
                  std::find(deps.begin(), deps.end(), "check.png") != deps.end(),
              "import.obj.dependencies-mtl-and-map");
    }

    smvk::assets::AssetManifest man;
    std::string err;
    smvk::assets::DeriveStats stats;
    Check(smvk::assets::ImportMeshSource(obj, "", nullptr, cfg, man, &stats, &err),
          "import.obj.derive");
    Check(stats.materials == 2, "import.obj.material-count");

    // Geometry: one blob per shape, the shape names survive.
    smvk::assets::MeshAsset asset;
    std::string aerr;
    Check(smvk::assets::LoadMeshAsset(fs::path(obj).replace_extension(".geometry"), asset, aerr),
          "import.obj.geometry-parses");
    Check(asset.geometry.size() == 2, "import.obj.geometry-two-shapes");
    Check(std::find(asset.names.begin(), asset.names.end(), "TriA") != asset.names.end() &&
              std::find(asset.names.begin(), asset.names.end(), "TriB") != asset.names.end(),
          "import.obj.shape-names-survive");

    // The Red material binds the MTL map (POSIX-relative, beside the
    // .obj — the HostTextureSource lane).
    bool redBindsMap = false;
    for (const auto& e : man.entries)
        if (e.kind == smvk::assets::AssetKind::Material) {
            smvk::assets::MaterialAsset m;
            std::string merr;
            if (smvk::assets::LoadMaterialAsset(dir / e.file, m, merr) && m.name == "Red")
                redBindsMap = m.baseColor.path == "check.png";
        }
    Check(redBindsMap, "import.obj.material-binds-map");

    Check(!smvk::assets::MeshArtifactStale(obj, cfg), "import.obj.not-stale");

    // An .mtl EDIT re-derives (the .mtl rides the content digest) and
    // the family identity CARRIES (freshness, not identity).
    {
        std::ofstream f(dir / "shapes.mtl", std::ios::binary | std::ios::app);
        f << "\n# edited\n";
    }
    Check(smvk::assets::MeshArtifactStale(obj, cfg), "import.obj.mtl-edit-rederives");
    smvk::assets::AssetManifest man2;
    std::string err2;
    Check(smvk::assets::ImportMeshSource(obj, "", nullptr, cfg, man2, nullptr, &err2),
          "import.obj.reimport-after-mtl-edit");
    Check(man2.guid == man.guid, "import.obj.identity-carries");
    fs::remove_all(dir, ec);
}

void TestObjMissingMtl() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / "tourmaline_srcimport_objmissing";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    WriteText(dir / "broken.obj",
              "mtllib absent.mtl\n"
              "v 0 0 0\nv 1 0 0\nv 0 1 0\n"
              "f 1 2 3\n");
    smvk::assets::AssetManifest man;
    std::string err;
    smvk::assets::DeriveConfig cfg{};
    Check(!smvk::assets::ImportMeshSource(dir / "broken.obj", "", nullptr, cfg, man, nullptr, &err),
          "import.obj.missing-mtl-fails");
    Check(err.find("parse failed") != std::string::npos, "import.obj.missing-mtl-err-names-parse");
    fs::remove_all(dir, ec);
}

#ifdef TOURMALINE_WITH_USD
void TestUsdNativeConversion() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / "tourmaline_srcimport_usd";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path usd = dir / "triangle.usda";
    WriteText(usd, R"USD(#usda 1.0
(
    defaultPrim = "Root"
    metersPerUnit = 1
    upAxis = "Y"
)
def Xform "Root" {
    def Mesh "Triangle" {
        uniform token subdivisionScheme = "none"
        int[] faceVertexCounts = [3]
        int[] faceVertexIndices = [0, 1, 2]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (0, 1, 0)]
        normal3f[] normals = [(0, 0, 1), (0, 0, 1), (0, 0, 1)] (
            interpolation = "vertex"
        )
        texCoord2f[] primvars:st = [(0, 0), (1, 0), (0, 1)] (
            interpolation = "vertex"
        )
    }
}
)USD");
    tinygltf::Model model;
    std::vector<std::string> dependencies;
    Check(LoadModelFromSourceFile(model, usd.string().c_str(), &dependencies),
          "import.usd.composed-stage");
    Check(model.meshes.size() == 1 && model.meshes[0].primitives.size() == 1, "import.usd.mesh");
    Check(!model.meshes.empty() &&
              model.meshes.front().primitives.front().attributes.count("TEXCOORD_0") == 1,
          "import.usd.uv");
    smvk::assets::AssetManifest manifest;
    smvk::assets::DeriveConfig cfg{};
    std::string err;
    Check(smvk::assets::ImportMeshSource(usd, "", nullptr, cfg, manifest, nullptr, &err),
          "import.usd.derive-native-artifacts");
    Check(fs::exists(dir / "triangle.geometry"), "import.usd.geometry-written");
    Check(!smvk::assets::MeshArtifactStale(usd, cfg), "import.usd.not-stale");
    fs::remove_all(dir, ec);
}

void TestUsdReimportIdentityAndPolygons() {
    std::error_code ec;
    const fs::path dir = fs::temp_directory_path(ec) / "tourmaline_usd_identity";
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const fs::path usd = dir / "scene.usda";
    // Authoring order and prim names change, but authored stableIds should
    // keep imported logical names and material GUIDs the same.
    auto stage = [](bool swapped, bool renamed) {
        std::string one = R"USD(
    def Mesh "PanelA" {
        custom string tourmaline:stableId = "panel-a"
        uniform token subdivisionScheme = "none"
        int[] faceVertexCounts = [5]
        int[] faceVertexIndices = [0, 1, 2, 3, 4]
        point3f[] points = [(0, 0, 0), (2, 0, 0), (2, 2, 0), (1, 1, 0), (0, 2, 0)]
        rel material:binding = </Looks/Red>
    }
)USD";
        std::string two = R"USD(
    def Mesh "PanelB" {
        custom string tourmaline:stableId = "panel-b"
        uniform token subdivisionScheme = "none"
        int[] faceVertexCounts = [4]
        int[] faceVertexIndices = [0, 1, 2, 3]
        point3f[] points = [(0, 0, 0), (1, 0, 0), (1, 1, 0), (0, 1, 0)]
    }
)USD";
        if (renamed) {
            const size_t p = one.find("PanelA");
            one.replace(p, 6, "NewPanel");
        }
        return std::string(R"USD(#usda 1.0
(
    defaultPrim = "Root"
    metersPerUnit = 1
    upAxis = "Y"
)
def Scope "Looks" {
    def Material "Red" {
        custom string tourmaline:stableId = "surface-red"
        token outputs:surface.connect = </Looks/Red/Pbr.outputs:surface>
        def Shader "Pbr" {
            uniform token info:id = "UsdPreviewSurface"
            color3f inputs:diffuseColor = (0.8, 0.1, 0.1)
            float inputs:metallic = 0.2
            float inputs:roughness = 0.6
            token outputs:surface
        }
    }
}
def Xform "Root" {
)USD") + (swapped ? two + one : one + two) +
               "}\n";
    };
    WriteText(usd, stage(false, false));
    tinygltf::Model before;
    std::vector<std::string> deps;
    Check(LoadModelFromSourceFile(before, usd.string().c_str(), &deps),
          "usd.polygons.initial-load");
    Check(before.meshes.size() == 2, "usd.polygons.two-meshes");
    if (before.meshes.size() == 2) {
        const auto& a = before.meshes.front();
        const auto& b = before.meshes.back();
        Check(a.name == "usd-id:panel-a" && b.name == "usd-id:panel-b",
              "usd.identity.sorted-stable-ids");
        Check(a.primitives.size() == 1 && b.primitives.size() == 1,
              "usd.polygons.primitive-counts");
        if (a.primitives.size() == 1 && b.primitives.size() == 1)
            Check(before.accessors[size_t(a.primitives.front().indices)].count == 9 &&
                      before.accessors[size_t(b.primitives.front().indices)].count == 6,
                  "usd.polygons.concave-and-quad-triangulated");
    }
    smvk::assets::DeriveConfig cfg{};
    smvk::assets::AssetManifest previous, updated;
    std::string err;
    Check(smvk::assets::ImportMeshSource(usd, "", nullptr, cfg, previous, nullptr, &err),
          "usd.identity.first-derive");
    WriteText(usd, stage(true, true));
    tinygltf::Model after;
    Check(LoadModelFromSourceFile(after, usd.string().c_str(), &deps),
          "usd.identity.renamed-reordered-load");
    Check(after.meshes.size() == 2 && before.meshes.size() == after.meshes.size() &&
              before.meshes[0].name == after.meshes[0].name &&
              before.meshes[1].name == after.meshes[1].name,
          "usd.identity.renamed-reordered-logical-names");
    Check(smvk::assets::ImportMeshSource(usd, "", nullptr, cfg, updated, nullptr, &err),
          "usd.identity.second-derive");
    Check(!previous.guid.empty() && previous.guid == updated.guid,
          "usd.identity.family-guid-carried");
    auto materialGuid = [](const smvk::assets::AssetManifest& m) {
        for (const auto& entry : m.entries)
            if (entry.kind == smvk::assets::AssetKind::Material)
                return entry.guid;
        return std::string();
    };
    Check(!materialGuid(previous).empty() && materialGuid(previous) == materialGuid(updated),
          "usd.identity.material-guid-carried");

    const std::string duplicate = stage(false, false);
    std::string bad = duplicate;
    const size_t duplicateAt = bad.find("panel-b");
    if (duplicateAt != std::string::npos)
        bad.replace(duplicateAt, 7, "panel-a");
    WriteText(usd, bad);
    tinygltf::Model rejected;
    Check(!LoadModelFromSourceFile(rejected, usd.string().c_str(), &deps),
          "usd.identity.duplicate-id-refused");
    fs::remove_all(dir, ec);
}

#endif

void TestCutoutMips() {
    // A quarter-covered sprite beside an opaque sprite. The graded mip
    // has no survivors with nearest byte testing. Its filtered quartile
    // must be reconstructed independently of the neighbour.
    std::vector<std::vector<uint8_t>> mips;
    for (unsigned w : {8u, 4u, 2u, 1u})
        mips.emplace_back(w * std::max(1u, w / 2) * 4, 255);
    for (unsigned y = 0; y < 4; ++y)
        for (unsigned x = 0; x < 3; ++x)
            mips[0][(y * 8 + x) * 4 + 3] = 0;
    for (unsigned y = 0; y < 2; ++y) {
        mips[1][y * 16 + 3] = 40;
        mips[1][y * 16 + 7] = 116;
    }
    const auto original = mips;
    std::string err;
    tour::CutoutMipSettings cfg;
    std::vector<tour::CutoutMipSample> report;
    cfg.columns = 2;
    cfg.sampleSize = 512;
    cfg.report = &report;
    cfg.minCellSize = 0;
    Check(tour::CorrectCutoutMips(mips, 8, 4, cfg, err) && mips == original && report.empty(),
          "cutout.disabled");
    cfg.minCellSize = 2;
    Check(tour::CorrectCutoutMips(mips, 8, 4, cfg, err) && report.size() == 2,
          "cutout.correct-through-min-cell");
    Check(report.size() == 2 && report[0].target == .25 && report[0].before == 0 &&
              report[0].after >= .25 && report[0].after < .27 && report[1].target == 1 &&
              report[1].scale == 1,
          "cutout.filtered-quantile");
    Check(original[0] == mips[0] && original[2] == mips[2] && original[3] == mips[3],
          "cutout.preserve-base-and-tail");
    bool same = true;
    for (size_t i = 0; i < mips[1].size(); ++i)
        if (i % 4 != 3 || (i / 4) % 4 >= 2)
            same &= mips[1][i] == original[1][i];
    Check(same, "cutout.no-rgb-or-neighbour-edits");
    std::vector<uint8_t> encoded;
    Check(!tour::EncodeRgbaToKtx2(
              {1, 2, 3}, 1, 1, true, "short", encoded, err, KtxEncodeFormat::Rgba8, 0, nullptr),
          "cutout.raw-requires-complete-pixels");
    Check(!tour::EncodeRgbaToKtx2(
              original[0], 8, 4, true, "alpha", encoded, err, KtxEncodeFormat::Bc5, 0, &cfg),
          "cutout.raw-requires-alpha-format");
    std::vector<uint8_t> reference;
    Check(tour::EncodeRgbaToKtx2(
              original[0], 8, 4, true, "rgba", reference, err, KtxEncodeFormat::Rgba8, 0, &cfg),
          "cutout.rgba-reference");
    cfg.alphaMaskMaxSide = 4;
    Check(tour::EncodeRgbaToKtx2(
              original[0], 8, 4, true, "mask", encoded, err, KtxEncodeFormat::Rgba8, 0, &cfg),
          "cutout.r8-tail");
    Check(report.size() == 2 && report.front().level == 0 && report.front().width == 2,
          "cutout.r8-coverage-relative-to-output");
    ktxTexture2 *full = nullptr, *mask = nullptr;
    bool matches =
        ktxTexture2_CreateFromMemory(
            reference.data(), reference.size(), KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT, &full) ==
            KTX_SUCCESS &&
        ktxTexture2_CreateFromMemory(
            encoded.data(), encoded.size(), KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT, &mask) ==
            KTX_SUCCESS;
    matches = matches && mask->vkFormat == 9 && mask->baseWidth == 4 && mask->baseHeight == 2 &&
              mask->numLevels == 3 && full->numLevels == 4 &&
              ktxTexture2_GetTransferFunction_e(mask) == KHR_DF_TRANSFER_LINEAR;
    for (uint32_t level = 0; matches && level < mask->numLevels; ++level) {
        ktx_size_t rgbaOffset{}, maskOffset{};
        matches =
            ktxTexture_GetImageOffset(ktxTexture(full), level + 1, 0, 0, &rgbaOffset) ==
                KTX_SUCCESS &&
            ktxTexture_GetImageOffset(ktxTexture(mask), level, 0, 0, &maskOffset) == KTX_SUCCESS;
        const auto count = ktxTexture_GetImageSize(ktxTexture(mask), level);
        matches =
            matches && count && ktxTexture_GetImageSize(ktxTexture(full), level + 1) == 4 * count;
        for (size_t i = 0; matches && i < count; ++i)
            matches = mask->pData[maskOffset + i] == full->pData[rgbaOffset + 4 * i + 3];
    }
    if (full)
        ktxTexture2_Destroy(full);
    if (mask)
        ktxTexture2_Destroy(mask);
    Check(matches, "cutout.r8-exact-alpha-including-tail");
    Check(!tour::EncodeRgbaToKtx2(
              original[0], 8, 4, true, "mask", encoded, err, KtxEncodeFormat::Rgba8, 1, &cfg),
          "cutout.r8-no-fitting-mip");
    cfg.alphaMaskMaxSide = 0;
    cfg.columns = 3;
    Check(!tour::CorrectCutoutMips(mips, 8, 4, cfg, err), "cutout.reject-misaligned-grid");
    cfg.columns = 2;
    mips[1].pop_back();
    Check(!tour::CorrectCutoutMips(mips, 8, 4, cfg, err), "cutout.reject-truncation");
}

} // namespace

int main() {
    TestCanopyIndices();
    TestCutoutMips();
    TestFormatGate();
    TestGlbBinary();
    TestGlbEmbeddedTexture();
    TestObj();
    TestObjMissingMtl();
#ifdef TOURMALINE_WITH_USD
    // The USD fixtures are compiled in, but the adapter is a lazily-loaded
    // DLL; on a machine without the OpenUSD runtime on PATH the feature is
    // unavailable. Skip the USD assertions then, instead of failing them as
    // if the enabled path were broken.
    {
        source_import::UsdAdapterApi usdApi{};
        std::string usdLoadError;
        if (source_import::LoadUsdAdapter(&usdApi, &usdLoadError)) {
            TestUsdNativeConversion();
            TestUsdReimportIdentityAndPolygons();
        } else {
            std::cout << "SKIP usd tests: " << usdLoadError << "\n";
        }
    }
#endif
    std::cout << "checks=" << g_checks << " failures=" << g_failures << std::endl;
    return g_failures == 0 ? 0 : 1;
}
