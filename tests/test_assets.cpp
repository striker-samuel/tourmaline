// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// asset_tests: headless unit tests for VFS + pak container + asset URIs +
// the meshopt cook pass. No GPU required (nothing here constructs a
// ResourceManager); run via CTest.
//
// Hand-rolled runner (no test framework dependency): each check prints
// PASS/FAIL, the process exits nonzero on any failure.

#include <Engine/Renderer/vertex_layouts.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#ifdef _MSC_VER
#include <crtdbg.h>
#endif

#include <Engine/App/district_load.h>
#include <Engine/App/static_merge.h>
#include <Engine/App/world.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/asset_plan.h>
#include <Engine/Asset/asset_registry.h>
#include <Engine/Asset/candidate_notes.h>
#include <Engine/Asset/cluster_serializer.h>
#include <Engine/Asset/compression.h>
#include <Engine/Asset/mesh_optimizer.h>
#include <Engine/Asset/mesh_preparation_policy.h>
#include <Engine/Asset/meshlet.h>
#include <Engine/Asset/pak.h>
#include <Engine/Asset/pak_pager.h>
#include <Engine/Asset/shape_asset.h>
#include <Engine/Asset/tour.h>
#include <Engine/Renderer/gpu_scene_static.h>
#include <Engine/Renderer/spirv_reflection.h>
#include <Engine/Renderer/vertex_pack.h>
#include <Engine/Scene/node_schema.h>
#include <Engine/Scene/scene.h>
#include <Engine/Utils/shader_library.h> // the unified shader reader (dev trees + engine-shaders.pak)
#include <Engine/Vfs/vfs.h>
#include <Engine/WorldPartition/env_tile_pak.h>
#include <Engine/platform.h> // readFile (exe-relative shader loads)
#include <manifest_inspection.h>
#include <sstream>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const std::string& name) {
    ++g_checks;
    if (cond) {
        std::cout << "PASS " << name << "\n";
    } else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}

void TestSpatialDerivativeWorldSizing() {
    const glm::vec3 mn(0.0f), mx(1.0f);
    const glm::mat4 identity(1.0f);
    Check(!smvk::EligibleForSpatialDerivatives(mn, mx, 6, identity),
          "derivatives.local-unit-small");
    glm::mat4 enlarged(1.0f);
    enlarged[0][0] = 3.0f;
    Check(smvk::EligibleForSpatialDerivatives(mn, mx, 6, enlarged), "derivatives.world-scaled-up");
    glm::mat4 downscaled(1.0f);
    downscaled[0][0] = 0.01f;
    Check(!smvk::EligibleForSpatialDerivatives(
              glm::vec3(0.0f), glm::vec3(100.0f, 1.0f, 1.0f), 6, downscaled),
          "derivatives.world-scaled-down");
    glm::mat4 negativeScale(1.0f);
    negativeScale[2][2] = -3.0f;
    Check(smvk::EligibleForSpatialDerivatives(mn, mx, 6, negativeScale),
          "derivatives.negative-scale");
    glm::mat4 parent(1.0f);
    parent[0][0] = 0.01f;
    glm::mat4 child(1.0f);
    child[0][0] = 300.0f;
    Check(smvk::EligibleForSpatialDerivatives(mn, mx, 6, parent * child),
          "derivatives.parent-child-transform");
    Check(!smvk::EligibleForSpatialDerivatives(mn, mx, 6, enlarged, true),
          "derivatives.skinned-rejected");
    Check(!smvk::EligibleForSpatialDerivatives(mn, mx, 5, enlarged),
          "derivatives.invalid-triangles-rejected");
}

void TestVfsNormalize() {
    using smvk::vfs::Normalize;
    Check(Normalize("models/Sponza/sponza.gltf") == "models/Sponza/sponza.gltf", "vfs.norm.plain");
    Check(Normalize("models\\Sponza\\sponza.gltf") == "models/Sponza/sponza.gltf",
          "vfs.norm.backslash");
    Check(Normalize("./models//Sponza/./sponza.gltf") == "models/Sponza/sponza.gltf",
          "vfs.norm.dots");
    Check(Normalize("models/Sponza/../Sponza/sponza.gltf") == "models/Sponza/sponza.gltf",
          "vfs.norm.dotdot");
    Check(Normalize("") == "", "vfs.norm.empty");
    Check(Normalize("/absolute/path") == "", "vfs.norm.absolute");
    Check(Normalize("C:/win/path") == "", "vfs.norm.drive");
    Check(Normalize("../escape") == "", "vfs.norm.escape");
    Check(Normalize("a/../../escape") == "", "vfs.norm.escape2");
    Check(smvk::vfs::Join("models/Sponza", "sponza.gltf") == "models/Sponza/sponza.gltf",
          "vfs.join");
    Check(smvk::vfs::BaseDir("models/Sponza/sponza.gltf") == "models/Sponza", "vfs.basedir");
    Check(smvk::vfs::FileName("models/Sponza/sponza.gltf") == "sponza.gltf", "vfs.filename");
}

void TestOverlayMem() {
    smvk::OverlayVfs vfs;
    auto base = std::make_shared<smvk::MemBackend>("base");
    auto over = std::make_shared<smvk::MemBackend>("over");
    base->Write("textures/a.ktx2", {1, 2, 3});
    base->Write("textures/b.ktx2", {4, 5});
    over->Write("textures/a.ktx2", {9, 9, 9, 9});
    vfs.Mount(base, 10, "base");
    vfs.Mount(over, 0, "over"); // higher precedence

    auto a = vfs.TryRead("textures/a.ktx2");
    Check(a && a->size() == 4 && (*a)[0] == 9, "vfs.overlay.precedence");
    auto b = vfs.TryRead("textures/b.ktx2");
    Check(b && b->size() == 2, "vfs.overlay.fallthrough");
    Check(!vfs.Exists("textures/missing.ktx2"), "vfs.overlay.miss");
    auto providers = vfs.FindProviders("textures/a.ktx2");
    Check(providers.size() == 2, "vfs.overlay.providers");
    auto dir = vfs.ListDir("textures");
    Check(dir.size() == 2, "vfs.overlay.listdir");
    bool threw = false;
    try {
        vfs.ReadBinary("nope.bin");
    } catch (const std::runtime_error&) {
        threw = true;
    }
    Check(threw, "vfs.overlay.throw");
    Check(vfs.Unmount("over"), "vfs.unmount");
    auto a2 = vfs.TryRead("textures/a.ktx2");
    Check(a2 && a2->size() == 3, "vfs.unmount.fallback");
}

void TestAssetUris() {
    auto [f, frag] = smvk::SplitAssetUri("models/s.gltf#mesh.1/prim.0");
    Check(f == "models/s.gltf" && frag == "mesh.1/prim.0", "uri.split");
    Check(smvk::NormalizeAssetUri("models\\s.gltf#mesh.1") == "models/s.gltf#mesh.1",
          "uri.normalize");
    Check(smvk::NormalizeAssetUri("../evil#x") == "", "uri.escape");
    Check(smvk::MakeSubUri("models/s.gltf", "mat.3") == "models/s.gltf#mat.3", "uri.mksub");
    Check(smvk::AssetFilePart("models/s.gltf#mat.3") == "models/s.gltf", "uri.filepart");
}

void TestStringViewArena() {
    using namespace smvk;
    // StringViewT basics: slicing, search, compare, char* interop.
    StringViewT v = "models/b.gltf#mesh.3";
    Check(v.size() == 19 && !v.empty(), "sv.size");
    Check(v.substr(0, 10) == "models/b.g", "sv.substr");
    Check(v.find('#') == 12, "sv.find");
    Check(v.find("mesh") == 13, "sv.findstr");
    Check(v.starts_with("models") && v.ends_with(".3"), "sv.prefix");
    Check(v.contains('#') && !v.contains('?'), "sv.contains");
    Check(StringViewT("a/b").rfind('/') == 1, "sv.rfind");
    Check(StringViewT("  hi  ").trim() == "hi", "sv.trim");
    Check(StringViewT() == "" && StringViewT("").valid(), "sv.emptyview");
    Check(StringViewT("abc").Str() == std::string("abc"), "sv.str");
    Check(StringViewT("b") > StringViewT("a") && StringViewT("a") < StringViewT("ab"), "sv.order");

    // Arena: bump allocation, string copies, format, reset.
    Arena a(256);
    StringViewT s = a.AllocateString("hello world");
    Check(s == "hello world", "arena.string");
    const uint64_t* big = a.Create<uint64_t>(0xDEADBEEFCAFEull);
    Check(*big == 0xDEADBEEFCAFEull, "arena.create");
    StringViewT f = a.FormatString("%s/%u", "mesh", 7u);
    Check(f == "mesh/7", "arena.format");
    const size_t used = a.UsedBytes();
    Check(used > 0, "arena.used");
    Check(a.BlockCount() >= 1, "arena.blocks");
    // Oversized request gets a dedicated block.
    void* huge = a.Allocate(a.BlockCount() * 1024 * 1024 + 4096);
    Check(huge != nullptr, "arena.huge");
    a.Reset();
    Check(a.UsedBytes() == 0 && a.BlockCount() == 0, "arena.reset");

    // ConcatInto composes without std::string.
    Arena b(256);
    Check(ConcatInto(b, "models", "/q.gltf") == "models/q.gltf", "arena.concat");
    Check(ConcatInto(b, "", "x") == "x" && ConcatInto(b, "x", "") == "x", "arena.concat.empty");

    // UriMap: insert/find/erase/tombstones/growth over string keys.
    UriMap<uint32_t> m;
    Check(m.Find("missing") == nullptr, "umap.find.miss");
    m.Insert("models/a.gltf#mesh.0", 0);
    m.Insert("models/a.gltf#mesh.1", 1);
    m.Insert("models/b.gltf#mesh.0", 2);
    Check(m.Size() == 3, "umap.size");
    Check(m.Find("models/a.gltf#mesh.0") && *m.Find("models/a.gltf#mesh.0") == 0, "umap.find");
    Check(*m.Find("models/b.gltf#mesh.0") == 2, "umap.find2");
    m.Insert("models/a.gltf#mesh.1", 11); // replace keeps one entry
    Check(m.Size() == 3 && *m.Find("models/a.gltf#mesh.1") == 11, "umap.replace");
    Check(m.Erase("models/a.gltf#mesh.0"), "umap.erase");
    Check(!m.Find("models/a.gltf#mesh.0"), "umap.erase.gone");
    // Stress growth + tombstone probing.
    UriMap<int> big2;
    std::vector<StringViewT> keys;
    keys.reserve(500);
    for (int i = 0; i < 500; ++i) {
        keys.push_back(AppArena().FormatString("stress/key.%d", i));
        big2.Insert(keys.back(), i);
        if (i % 3 == 0)
            big2.Erase(keys.back());
    }
    int found = 0, missing = 0;
    for (int i = 0; i < 500; ++i) {
        if (i % 3 == 0) {
            if (!big2.Find(keys[i]))
                ++missing;
        } else if (big2.Find(keys[i]) && *big2.Find(keys[i]) == i)
            ++found;
    }
    Check(found == 334 && missing == 167, "umap.stress");
}

void TestTextureSourceLifetime() {
    // ::tour::TextureStreamer retains a borrowed pointer into ::tour::WorldPage's source
    // bytes. Both the initial stash and UriMap growth must preserve it.
    // HEAP-ALLOCATE the ::tour::WorldPage: sizeof(::tour::WorldPage) is ~6.5 MB (the embedded
    // Scene tables), and a stack instance overflows the default 1 MB
    // Windows thread stack (0xC00000FD) before the first check runs.
    // Linux's larger default stack masked this in the PR's CI lane.
    auto cluster = std::make_unique<tour::WorldPage>(nullptr);
    std::vector<uint8_t> bytes(4096, 0xAB);
    const uint8_t* original = bytes.data();
    cluster->SetTextureSource("textures/pinned.ktx2", std::move(bytes));
    const auto* stored = cluster->GetTextureSource("textures/pinned.ktx2");
    Check(stored && stored->data() == original, "texture.source.stash-moves-backing");

    const uint8_t* pinned = stored ? stored->data() : nullptr;
    for (int i = 0; i < 64; ++i) {
        cluster->SetTextureSource(smvk::AppArena().FormatString("textures/other_%d.ktx2", i),
                                  std::vector<uint8_t>(4096, static_cast<uint8_t>(i)));
    }
    stored = cluster->GetTextureSource("textures/pinned.ktx2");
    Check(stored && stored->data() == pinned && stored->size() == 4096 && (*stored)[0] == 0xAB,
          "texture.source.rehash-preserves-streaming-pointer");
}

void TestCandidateNotes() {
    using namespace tour::notes;
    const List source{{{1, 2, 3}, 1, "Review only"}};
    for (bool candidate : {false, true}) {
        tour::PakWriter writer;
        Check(writer.AddBlob(tour::PakAssetKind::Shape, "a.shape", {1}), "notes.common-asset");
        Check(addCandidateNotes(writer, candidate ? serialize(source) : ""), "notes.write");
        const auto image = writer.Finalize();
        std::string error;
        auto reader = tour::PakReader::Open(std::span<const uint8_t>(image), error);
        Check(reader.has_value(), "notes.open");
        if (!reader)
            continue;
        Check(bool(reader->Find(tour::PakAssetKind::CandidateNotes, candidatePath)) == candidate,
              "notes.candidate-only");
        List loaded = source;
        Check(readCandidateNotes(*reader, loaded), "notes.read");
        Check(candidate ? loaded.size() == 1 && loaded[0].text == "Review only" : loaded.empty(),
              "notes.release-clears-candidate");
    }
}

void TestShapePakBlobs() {
    using namespace smvk;
    const auto cloud = ::tour::DefaultShapeAsset(::tour::ShapeKind::PointCloud);
    const std::string source = ::tour::SerializeShapeAsset(cloud);
    const std::string placements =
        "shapeInstance -name \"Cloud\" -source \"content/shapes/cloud.shape\" "
        "-t 0 1 0 -color 1 0.5 0.2 -enabled on;\n";
    ::tour::PakWriter writer;
    Check(writer.AddBlob(::tour::PakAssetKind::Shape,
                         "content/shapes/cloud.shape",
                         std::vector<uint8_t>(source.begin(), source.end())),
          "shape.pak.write-source");
    Check(writer.AddBlob(::tour::PakAssetKind::ShapePlacements,
                         ::tour::kShapePlacementsPakPath,
                         std::vector<uint8_t>(placements.begin(), placements.end())),
          "shape.pak.write-placement-sidecar");
    const auto image = writer.Finalize();
    std::string error;
    auto reader = ::tour::PakReader::Open(std::span<const uint8_t>(image), error);
    Check(reader.has_value(), "shape.pak.open");
    if (!reader)
        return;
    Check(!::tour::HasIndependentWorlds(*reader), "world.legacy-partition-default");
    {
        ::tour::PakWriter multi;
        using Kind = ::tour::PakAssetKind;
        Check(multi.AddBlob(
                  Kind::IndependentWorlds, ::tour::kIndependentWorldsPath, std::vector<uint8_t>{1}),
              "world.marker");
        for (const char* name : {"Forest", "Castle"})
            Check(multi.AddBlob(Kind::ShapePlacements,
                                ::tour::ScenePlacementPath(name),
                                std::vector<uint8_t>{uint8_t(name[0])}),
                  "world.placement");
        const auto data = multi.Finalize();
        auto worlds = ::tour::PakReader::Open(std::span<const uint8_t>(data), error);
        Check(worlds && ::tour::HasIndependentWorlds(*worlds) &&
                  ::tour::SceneBakeStem("Forest") != ::tour::SceneBakeStem("Castle"),
              "world.namespaces");
        if (worlds)
            for (const char* name : {"Forest", "Castle"}) {
                auto* row = worlds->Find(Kind::ShapePlacements, ::tour::ScenePlacementPath(name));
                Check(row && worlds->Payload(*row)[0] == uint8_t(name[0]), "world.placement-owner");
            }
    }
    const auto* shapeRow = reader->Find(::tour::PakAssetKind::Shape, "content/shapes/cloud.shape");
    Check(shapeRow != nullptr, "shape.pak.source-blob-kind");
    if (shapeRow) {
        const auto bytes = reader->Payload(*shapeRow);
        ::tour::ShapeAsset parsed;
        Check(::tour::ParseShapeAsset(
                  std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()),
                  parsed,
                  error) &&
                  parsed.kind == ::tour::ShapeKind::PointCloud,
              "shape.pak.source-valid");
    }
    const auto* placementRow =
        reader->Find(::tour::PakAssetKind::ShapePlacements, ::tour::kShapePlacementsPakPath);
    Check(placementRow != nullptr, "shape.pak.internal-placement-kind");
    if (placementRow) {
        const auto bytes = reader->Payload(*placementRow);
        ::tour::Doc doc;
        Check(::tour::LoadTourFromString(
                  std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size()),
                  doc,
                  error) &&
                  doc.shapePlacements.size() == 1,
              "shape.pak.placement-parse");
    }
}

void TestPakRoundTrip() {
    tour::PakWriter w;
    Check(!w.AddBlob(tour::PakAssetKind::Texture, "../evil", {1}), "pak.reject.escape");
    Check(w.AddBlob(tour::PakAssetKind::Texture, "textures/a.ktx2", {1, 2, 3, 4}), "pak.add.tex");
    std::vector<uint8_t> scene = {9, 9, 9};
    Check(w.AddBlob(tour::PakAssetKind::Scene, "<cluster-local>#scene", scene), "pak.add.scene");
    std::vector<uint8_t> img = w.Finalize();
    Check(img.size() > 64, "pak.finalize.size");

    std::string err;
    auto r = tour::PakReader::Open(std::span<const uint8_t>(img), err);
    Check(r.has_value(), "pak.open.ok");
    if (!r) {
        std::cout << "  pak error: " << err << "\n";
        return;
    }
    Check(r->EntryCount() == 2, "pak.entry.count");
    const auto* tex = r->Find(tour::PakAssetKind::Texture, "textures/a.ktx2");
    Check(tex != nullptr, "pak.find.tex");
    if (tex) {
        auto payload = r->Payload(*tex);
        Check(payload.size() == 4 && payload[0] == 1, "pak.payload");
        std::atomic<int> failures{};
        auto readPage = [&] {
            for (int i = 0; i < 32; ++i) {
                auto copy = r->PayloadCopyUncached(*tex);
                if (copy.size() != 4 || copy[0] != 1)
                    ++failures;
                if (!copy.empty())
                    copy[0] = 0;
            }
        };
        std::thread a(readPage), b(readPage);
        std::string verifyError;
        Check(r->VerifyAll(verifyError), "pak.parallel-verify");
        a.join();
        b.join();
        Check(failures == 0 && payload[0] == 1, "pak.uncached-concurrent-private-copies");
    }
    Check(r->Find(tour::PakAssetKind::Mesh, "textures/a.ktx2") == nullptr, "pak.find.kindmiss");

    // SMP8 PAGE VERIFICATION: a corrupt PAGE byte passes the small
    // mount (the footer CRC covers the TOC metadata only) and fails
    // AT THE PAGE — Payload() throws + VerifyAll() reports it (the
    // lazy per-page contract; the deployment gate calls VerifyAll).
    {
        std::vector<uint8_t> bad = img;
        bad[32] ^= 0xFF; // the tex blob's first payload byte
        std::string err2;
        auto rBad = tour::PakReader::Open(std::span<const uint8_t>(bad), err2);
        Check(rBad.has_value(), "pak.corrupt.mount-tolerates-page");
        bool threw = false;
        if (rBad) {
            const auto* tex2 = rBad->Find(tour::PakAssetKind::Texture, "textures/a.ktx2");
            if (tex2) {
                bool badCopy = false;
                try {
                    (void)rBad->PayloadCopyUncached(*tex2);
                } catch (const std::runtime_error&) {
                    badCopy = true;
                }
                Check(badCopy, "pak.corrupt.uncached-page-throws");
                try {
                    (void)rBad->Payload(*tex2);
                } catch (const std::runtime_error&) {
                    threw = true;
                }
            }
            std::string verr;
            Check(!rBad->VerifyAll(verr) && !verr.empty(), "pak.corrupt.verifyall-reports");
        }
        Check(threw, "pak.corrupt.page-throws");
        // The untouched scene page still serves (selective integrity:
        // a corrupt page never poisons its neighbors).
        if (rBad) {
            const auto* sc = rBad->Find(tour::PakAssetKind::Scene, "<cluster-local>#scene");
            Check(sc != nullptr && rBad->Payload(*sc).size() == 3,
                  "pak.corrupt.sibling-page-clean");
        }
    }

    // Texture payload helpers.
    auto tp = tour::BuildTexturePayload(
        "textures/a.ktx2", 1, 2, 3, 4, std::span<const uint8_t>(std::vector<uint8_t>{7, 8}));
    tour::PakTexturePayload parsed;
    Check(tour::ParseTexturePayload(tp, parsed), "pak.texpayload.parse");
    Check(parsed.uri == "textures/a.ktx2" && parsed.magFilter == 1 && parsed.minFilter == 2 &&
              parsed.wrapS == 3 && parsed.wrapT == 4 && parsed.ktxBytes.size() == 2 &&
              parsed.ktxBytes[0] == 7,
          "pak.texpayload.fields");
}

// CRC-32 combine (the primitive behind the parallel whole-image verify
// in ::tour::PakReader::Open): linear over GF(2), so the CRC of a concatenation
// rebuilds from part CRCs. Deterministic LCG buffers, no <random> dep.
void TestPakCrcCombine() {
    auto fill = [](std::vector<uint8_t>& v, uint32_t seed) {
        uint32_t s = seed;
        for (auto& b : v) {
            s = s * 1664525u + 1013904223u;
            b = static_cast<uint8_t>(s >> 24);
        }
    };
    std::vector<uint8_t> a(4096), b(2048), c(513);
    fill(a, 1);
    fill(b, 2);
    fill(c, 3);
    Check(tour::PakCrc32(nullptr, 0) == 0, "pak.crc.empty");
    Check(tour::PakCrc32("123456789", 9) == 0xCBF43926u, "pak.crc.ieee");
    // Independent bitwise reference across unaligned starts, blocks and tails.
    for (size_t offset = 0; offset < 16; ++offset) {
        uint32_t ref = 0xFFFFFFFFu;
        for (size_t n = 1; n <= 80; ++n) {
            ref ^= a[offset + n - 1];
            for (int bit = 0; bit < 8; ++bit)
                ref = (ref >> 1) ^ ((ref & 1) ? 0xEDB88320u : 0u);
            Check(tour::PakCrc32(a.data() + offset, n) == ~ref, "pak.crc.unaligned");
        }
    }
    const uint32_t crcA = tour::PakCrc32(a.data(), a.size());
    const uint32_t crcB = tour::PakCrc32(b.data(), b.size());
    const uint32_t crcC = tour::PakCrc32(c.data(), c.size());
    std::vector<uint8_t> ab(a);
    ab.insert(ab.end(), b.begin(), b.end());
    std::vector<uint8_t> abc(ab);
    abc.insert(abc.end(), c.begin(), c.end());
    const uint32_t whole = tour::PakCrc32(abc.data(), abc.size());
    // Two-way combine matches the CRC of the concatenation.
    Check(tour::PakCrc32Combine(crcA, crcB, b.size()) == tour::PakCrc32(ab.data(), ab.size()),
          "pak.crc.combine.two");
    // Right-to-left fold (exactly what ::tour::PakCrc32Parallel does).
    const uint32_t bc = tour::PakCrc32Combine(crcB, crcC, c.size());
    Check(tour::PakCrc32Combine(crcA, bc, b.size() + c.size()) == whole, "pak.crc.combine.three");
    // Empty tail keeps crc1.
    Check(tour::PakCrc32Combine(0xDEADBEEFu, 0x12345678u, 0) == 0xDEADBEEFu,
          "pak.crc.combine.empty");
}

// Chunk-parallel CRC: pool-folded chunks must equal the serial walk.
// Small chunk sizes keep the test light while covering the multi-chunk
// fold path (the 8 MB default only kicks in for real multi-GB paks).
void TestPakCrcParallel() {
    std::vector<uint8_t> data(256 * 1024);
    uint32_t s = 7;
    for (auto& b : data) {
        s = s * 1664525u + 1013904223u;
        b = static_cast<uint8_t>(s >> 24);
    }
    const uint32_t serial = tour::PakCrc32(data.data(), data.size());
    Check(tour::PakCrc32Parallel(std::span<const uint8_t>(data), 100 * 1024) == serial,
          "pak.crc.parallel.fold");
    // Chunk >= size stays serial inside.
    Check(tour::PakCrc32Parallel(std::span<const uint8_t>(data), data.size() + 1) == serial,
          "pak.crc.parallel.singlechunk");
    // Degenerate empty input.
    Check(tour::PakCrc32Parallel({}) == 0u, "pak.crc.parallel.empty");
}

// Tail-upload digest: kind + tailFirstMip round-trip, embedded in a v4
// payload and read back through both payload parsers (V4 finds the
// digest; the legacy parser tolerates the digest-less shape only).
void TestPakTextureDigest() {
    smvk::TextureStreamMeta meta{};
    meta.tailFirstMip = 2;
    std::vector<uint8_t> digestBytes;
    Check(tour::BuildTextureDigest(meta, digestBytes), "pak.digest.build.ok");
    Check(digestBytes.size() == 8, "pak.digest.build.bytes");
    smvk::TextureStreamMeta back{};
    Check(tour::ParseTextureDigest(std::span<const uint8_t>(digestBytes), back),
          "pak.digest.parse.ok");
    Check(back.tailFirstMip == 2, "pak.digest.fields");
    // Garbage is rejected (wrong kind, short/long buffer).
    std::vector<uint8_t> bad = digestBytes;
    bad[0] ^= 0xFF;
    smvk::TextureStreamMeta junk{};
    Check(!tour::ParseTextureDigest(std::span<const uint8_t>(bad), junk), "pak.digest.reject.kind");
    Check(!tour::ParseTextureDigest(std::span<const uint8_t>(digestBytes.data(), 7), junk),
          "pak.digest.reject.short");
    Check(!tour::ParseTextureDigest(std::span<const uint8_t>(digestBytes.data(), 9), junk),
          "pak.digest.reject.long");
    // Payload embedding: V4 parser finds the digest, legacy parser
    // rejects the digested shape but accepts the digest-less shape.
    const std::vector<uint8_t> ktx = {9, 8, 7, 6};
    auto blob = tour::BuildTexturePayloadV4("textures/d.ktx2",
                                            1,
                                            2,
                                            3,
                                            4,
                                            std::span<const uint8_t>(ktx),
                                            std::span<const uint8_t>(digestBytes));
    tour::PakTexturePayload p4;
    Check(tour::ParseTexturePayloadV4(std::span<const uint8_t>(blob), p4),
          "pak.digest.payload.v4.parse");
    smvk::TextureStreamMeta m4{};
    Check(tour::ParseTextureDigest(p4.digest, m4) && m4.tailFirstMip == 2,
          "pak.digest.payload.v4.fields");
    Check(p4.ktxBytes.size() == 4 && p4.ktxBytes[0] == 9 && p4.uri == "textures/d.ktx2",
          "pak.digest.payload.v4.bytes");
    tour::PakTexturePayload legacy;
    Check(!tour::ParseTexturePayload(std::span<const uint8_t>(blob), legacy),
          "pak.digest.payload.legacy.rejects.digest");
    auto blobLegacy =
        tour::BuildTexturePayload("textures/e.ktx2", 1, 2, 3, 4, std::span<const uint8_t>(ktx));
    tour::PakTexturePayload p3;
    Check(tour::ParseTexturePayload(std::span<const uint8_t>(blobLegacy), p3),
          "pak.digest.payload.legacy.parse");
    Check(p3.digest.empty() && p3.ktxBytes.size() == 4, "pak.digest.payload.legacy.fields");
}

// The streaming write path (BeginFile/AddBlob/FinishFile) must be
// byte-identical to the in-memory Finalize() path — same header, blob
// alignment, TOC and footer. Uses a tiny flush threshold to exercise the
// flush/rewind loop without writing half a gigabyte.
void TestPakStreamingWrite() {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "tourmaline_pak_stream";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::string streamPath = (dir / "stream.pak").string();

    // A mix of sizes (exercises 16-byte alignment padding + the LZ4 path).
    auto build = [](tour::PakWriter& w, bool compressed) {
        w.SetCompression(compressed ? smvk::PakCompression::Lz4 : smvk::PakCompression::None);
        std::vector<tour::PakAssetKind> kinds = {
            tour::PakAssetKind::Texture, tour::PakAssetKind::Mesh, tour::PakAssetKind::Scene};
        std::vector<size_t> sizes = {1, 4, 15, 16, 17, 20, 31, 32, 33, 100, 1000, 4000, 20000};
        for (size_t i = 0; i < sizes.size(); ++i) {
            std::vector<uint8_t> blob(sizes[i]);
            for (size_t b = 0; b < blob.size(); ++b)
                blob[b] = static_cast<uint8_t>((b * 31 + i * 7) & 0xFF);
            const std::string path = "blobs/" + std::to_string(i) + ".bin";
            const bool ok = w.AddBlob(kinds[i % kinds.size()],
                                      path,
                                      std::move(blob),
                                      /*storeUncompressed=*/false);
            Check(ok, "pak.stream.add");
        }
    };

    for (const bool compressed : {false, true}) {
        // In-memory reference.
        tour::PakWriter wMem;
        build(wMem, compressed);
        const std::vector<uint8_t> imgMem = wMem.Finalize();

        // Streaming (tiny threshold forces several flush cycles).
        tour::PakWriter wStream(/*flushThresholdBytes=*/64);
        std::string err;
        Check(wStream.BeginFile(streamPath, &err), "pak.stream.begin");
        build(wStream, compressed);
        Check(wStream.FinishFile(&err), "pak.stream.finish");

        std::vector<uint8_t> imgStream;
        {
            std::ifstream f(streamPath, std::ios::binary);
            Check(static_cast<bool>(f), "pak.stream.file.open");
            f.seekg(0, std::ios::end);
            imgStream.resize(size_t(f.tellg()));
            f.seekg(0);
            f.read(reinterpret_cast<char*>(imgStream.data()), std::streamsize(imgStream.size()));
        }
        Check(imgStream == imgMem, "pak.stream.byte-identical");
        // And the streamed pak opens through the real reader.
        std::string openErr;
        auto reader = tour::PakReader::Open(std::span<const uint8_t>(imgStream), openErr);
        Check(reader.has_value() && reader->EntryCount() == 13, "pak.stream.open");
    }
    fs::remove_all(dir, ec);
}

// The WORLD MANIFEST (the scene-list table): blob round-trip + the
// SerializeClusters emission (one "#world" blob carrying the scene AABB,
// hash and counts in scene-index order).
tour::MeshData MakeQuad(); // forward (defined below the pak tests)
void TestWorldManifestBlob() {
    using namespace smvk;
    // Round-trip the FIXED-SIZE blob format directly (offset-indexed rows).
    std::vector<::tour::WorldManifestRow> rows;
    {
        ::tour::WorldManifestRow a;
        a.contentHash = 0xdeadbeefcafe1234ull;
        a.aabbMin = {-10.0f, 0.0f, -20.0f};
        a.aabbMax = {30.0f, 5.0f, 40.0f};
        a.nodes = 4096;
        a.meshes = 4000;
        rows.push_back(a);
        ::tour::WorldManifestRow b;
        b.contentHash = 0x1234cafebeef5678ull;
        b.aabbMin = {-50.0f, 0.0f, -60.0f};
        b.aabbMax = {-20.0f, 8.0f, -30.0f};
        b.nodes = 2048;
        b.meshes = 2000;
        rows.push_back(b);
    }
    const std::vector<uint8_t> blob = ::tour::WriteWorldManifestBlob(rows.data(), rows.size());
    std::string err;
    // 12-byte header + two 40-byte rows, end-exact.
    Check(blob.size() == 12 + 2 * ::tour::WorldManifestView::kRowBytes, "worldman.size");
    {
        uint32_t magic = 0, version = 0, count = 0;
        memcpy(&magic, blob.data(), 4);
        memcpy(&version, blob.data() + 4, 4);
        memcpy(&count, blob.data() + 8, 4);
        Check(magic == 0x4E414D57u /* "WMAN" LE */ && version == 2 && count == 2,
              "worldman.header");
        // The directly-addressable view: O(1) offset arithmetic, no copy.
        ::tour::WorldManifestView view;
        view.bytes = std::span<const uint8_t>(blob);
        view.sceneCount = count;
        Check(view.Valid(), "worldman.view.valid");
        Check(view.ContentHash(0) == rows[0].contentHash &&
                  view.ContentHash(1) == rows[1].contentHash,
              "worldman.view.hash");
        glm::vec3 mn, mx;
        view.Aabb(0, mn, mx);
        Check(mn == rows[0].aabbMin && mx == rows[0].aabbMax, "worldman.view.aabb0");
        view.Aabb(1, mn, mx);
        Check(mn == rows[1].aabbMin && mx == rows[1].aabbMax, "worldman.view.aabb1");
        Check(view.Nodes(0) == 4096 && view.Meshes(0) == 4000, "worldman.view.counts0");
        Check(view.Nodes(1) == 2048 && view.Meshes(1) == 2000, "worldman.view.counts1");
    }
    // A size mismatch (a trailing/truncated byte) must fail closed.
    {
        ::tour::WorldManifestView view;
        view.bytes = std::span<const uint8_t>(blob.data(), blob.size() - 1);
        view.sceneCount = 2;
        Check(!view.Valid(), "worldman.view.truncated");
    }

    // SerializeClusters emits the "#world" blob for a two-scene cook, and
    // ReadWorldManifest reads it back as a fixed-size view (rows in
    // scene-index order, addressed by content hash).
    auto makeScene = [](const char* uri, const char* nodeName) {
        auto c = std::make_unique<::tour::WorldPage>(nullptr);
        c->SetOfflineMode(true);
        const auto mh = c->UploadMesh(MakeQuad());
        c->RegisterMeshUri(uri, mh);
        const int root = addNode(c->m_hierarchy, -1, 0);
        const int n = addNode(c->m_hierarchy, root, 1);
        SetMesh(c->m_hierarchy, uint32_t(n), mh.index());
        ::tour::MarkSubtreeStatic(c->m_hierarchy, n);
        ::tour::setNodeName(c->m_hierarchy, n, nodeName);
        return c;
    };
    auto a = makeScene("m#a", "A");
    auto b = makeScene("m#b", "B");
    ::tour::PakWriter writer;
    WorldPageSerializeStats stats;
    Check(SerializeClusters({a.get(), b.get()}, {"Alpha", "Beta"}, writer, &stats, &err),
          "worldman.serialize");
    std::vector<uint8_t> img = writer.Finalize();
    std::string openErr;
    auto reader = ::tour::PakReader::Open(std::span<const uint8_t>(img), openErr);
    Check(reader.has_value(), "worldman.open");
    if (reader) {
        const uint32_t nodes[] = {1};
        for (const auto style :
             {tool::NodeDetail::Translation, tool::NodeDetail::TransformColumns}) {
            std::ostringstream report;
            tool::DumpManifestFromPak(report, *reader, style, nodes);
            const auto text = report.str();
            Check(text.find("truncated") == std::string::npos &&
                      text.find("mesh m#a verts=4") != std::string::npos &&
                      text.find("mesh m#b verts=4") != std::string::npos,
                  "worldman.dump-current-mesh-layout");
            Check(text.find("Alpha") != std::string::npos &&
                      text.find("Beta") != std::string::npos &&
                      (text.find(" cols=(") != std::string::npos) ==
                          (style == tool::NodeDetail::TransformColumns),
                  "worldman.dump-distinct-node-detail");
        }
        const auto* wm =
            reader->Find(::tour::PakAssetKind::WorldManifest, ::tour::kPakWorldManifestPath);
        Check(wm != nullptr, "worldman.blob-present");
        if (wm) {
            std::string werr;
            const auto view = ::tour::ReadWorldManifest(*reader, &werr);
            Check(view.has_value() && view->sceneCount == 2, "worldman.rows");
            if (view && view->sceneCount == 2) {
                // Rows are content-hash addressed (the scene names were the
                // cook-side hash input); order is scene-index order.
                Check(view->ContentHash(0) == ::tour::PakHashPath("Alpha") &&
                          view->ContentHash(1) == ::tour::PakHashPath("Beta"),
                      "worldman.order");
                glm::vec3 mn, mx;
                view->Aabb(0, mn, mx);
                Check(mn.x >= -1.0f && mx.x <= 2.0f, "worldman.aabb");
            }
        }
    }
}

// Regression: pre-flush before staging runs out of capacity, and write a
// single blob larger than the entire reservation without allocator OOM.
void TestPakStreamingCapacity() {
    namespace fs = std::filesystem;
    const fs::path path = fs::temp_directory_path() / "tourmaline_pak_stream_capacity.pak";
    const std::vector<size_t> sizes = {35, 70, 95, 1024, 3, 180, 1};
    auto populate = [&](tour::PakWriter& writer) {
        for (size_t i = 0; i < sizes.size(); ++i) {
            std::vector<uint8_t> bytes(sizes[i]);
            for (size_t j = 0; j < bytes.size(); ++j)
                bytes[j] = static_cast<uint8_t>((i * 13 + j * 37) & 0xff);
            Check(writer.AddBlob(tour::PakAssetKind::Texture,
                                 "capacity/" + std::to_string(i),
                                 std::move(bytes)),
                  "pak.capacity.add");
        }
    };

    tour::PakWriter reference;
    populate(reference);
    const auto expected = reference.Finalize();

    // 64-byte threshold + 64-byte slack: multiple pre-flushes and
    // direct-write blobs (1024 and 180 bytes) exceed the 128-byte reserve.
    tour::PakWriter streaming(/*flushThresholdBytes=*/64);
    std::string err;
    Check(streaming.BeginFile(path.string(), &err), "pak.capacity.begin");
    populate(streaming);
    Check(streaming.FinishFile(&err), "pak.capacity.finish");

    std::ifstream input(path, std::ios::binary | std::ios::ate);
    Check(static_cast<bool>(input), "pak.capacity.open");
    const auto length = input.tellg();
    Check(length >= 0, "pak.capacity.length");
    std::vector<uint8_t> actual(static_cast<size_t>(length));
    input.seekg(0);
    input.read(reinterpret_cast<char*>(actual.data()), std::streamsize(actual.size()));
    Check(static_cast<bool>(input), "pak.capacity.read");
    Check(actual == expected, "pak.capacity.byte-identical");

    std::string readErr;
    auto reader = tour::PakReader::OpenFile(path.string(), readErr);
    Check(reader.has_value() && reader->EntryCount() == sizes.size(), "pak.capacity.reader");
    input.close();
    std::error_code ec;
    fs::remove(path, ec);
}

void TestPakAppend() {
    namespace fs = std::filesystem;
    const auto dir = fs::temp_directory_path() / "tourmaline_pak_append";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    const std::string pakPath = (dir / "grown.pak").string();

    std::string err;
    std::vector<tour::PakAppendInfo> infos;
    // Fresh file: batch of two, then read back through ::tour::PakReader.
    {
        const std::vector<uint8_t> a = {1, 2, 3, 4, 5};
        const std::vector<uint8_t> b(200, 0x5A);
        std::vector<std::pair<std::string, std::span<const uint8_t>>> blobs = {
            {"textures/a.bin", a}, {"textures/b.bin", b}};
        Check(tour::AppendPakBlobs(pakPath, tour::PakAssetKind::Texture, blobs, infos, err),
              "pak.append.fresh");
        Check(infos.size() == 2 && infos[1].offset > infos[0].offset, "pak.append.info");
    }
    {
        std::vector<uint8_t> img;
        std::ifstream f(pakPath, std::ios::binary);
        f.seekg(0, std::ios::end);
        img.resize(size_t(f.tellg()));
        f.seekg(0);
        f.read(reinterpret_cast<char*>(img.data()), std::streamsize(img.size()));
        auto r = tour::PakReader::Open(std::span<const uint8_t>(img), err);
        Check(r.has_value(), "pak.append.reader.open");
        if (r) {
            Check(r->EntryCount() == 2, "pak.append.entries");
            const auto* eA = r->Find(tour::PakAssetKind::Texture, "textures/a.bin");
            Check(eA != nullptr, "pak.append.find.a");
            if (eA) {
                auto p = r->Payload(*eA);
                Check(p.size() == 5 && p[0] == 1, "pak.append.payload.a");
                // Direct (offset, size) read matches Find (the
                // registry-read contract: uncompressed entries).
                Check(eA->offset == infos[0].offset && eA->size == infos[0].size,
                      "pak.append.direct.addressing");
            }
            const auto* eB = r->Find(tour::PakAssetKind::Texture, "textures/b.bin");
            Check(eB != nullptr && r->Payload(*eB).size() == 200, "pak.append.payload.b");
        }
    }
    // Grow the same file with a third blob + a superseding update: the
    // TOC must stay unique-by-path and Find returns the LATEST payload.
    {
        const std::vector<uint8_t> c = {9, 9};
        const std::vector<uint8_t> a2 = {6, 7, 8};
        std::vector<std::pair<std::string, std::span<const uint8_t>>> blobs = {
            {"textures/c.bin", c}, {"textures/a.bin", a2}};
        Check(tour::AppendPakBlobs(pakPath, tour::PakAssetKind::Texture, blobs, infos, err),
              "pak.append.grow");
    }
    {
        std::vector<uint8_t> img;
        std::ifstream f(pakPath, std::ios::binary);
        f.seekg(0, std::ios::end);
        img.resize(size_t(f.tellg()));
        f.seekg(0);
        f.read(reinterpret_cast<char*>(img.data()), std::streamsize(img.size()));
        auto r = tour::PakReader::Open(std::span<const uint8_t>(img), err);
        Check(r.has_value(), "pak.append.grow.reader.open");
        if (r) {
            Check(r->EntryCount() == 3, "pak.append.grow.unique.toc");
            const auto* eA = r->Find(tour::PakAssetKind::Texture, "textures/a.bin");
            Check(eA != nullptr && eA->size == 3 && r->Payload(*eA)[0] == 6,
                  "pak.append.grow.latest.wins");
            Check(r->Find(tour::PakAssetKind::Texture, "textures/c.bin") != nullptr,
                  "pak.append.grow.find.c");
        }
    }
    // Interop: a ::tour::PakWriter-produced (LZ4) pak still grows + reads.
    {
        tour::PakWriter w;
        w.SetCompression(smvk::PakCompression::Lz4, 1);
        Check(w.AddBlob(
                  tour::PakAssetKind::Texture, "textures/w.ktx2", std::vector<uint8_t>(4096, 0x33)),
              "pak.append.w.add");
        const auto img = w.Finalize();
        const std::string lzPath = (dir / "writer.pak").string();
        {
            std::ofstream f(lzPath, std::ios::binary);
            f.write(reinterpret_cast<const char*>(img.data()), std::streamsize(img.size()));
        }
        const std::vector<uint8_t> n = {4, 4, 4};
        std::vector<std::pair<std::string, std::span<const uint8_t>>> blobs = {
            {"textures/append.ktx2", n}};
        Check(tour::AppendPakBlobs(lzPath, tour::PakAssetKind::Texture, blobs, infos, err),
              "pak.append.into.writer.pak");
        std::vector<uint8_t> img2;
        std::ifstream f(lzPath, std::ios::binary);
        f.seekg(0, std::ios::end);
        img2.resize(size_t(f.tellg()));
        f.seekg(0);
        f.read(reinterpret_cast<char*>(img2.data()), std::streamsize(img2.size()));
        auto r = tour::PakReader::Open(std::span<const uint8_t>(img2), err);
        Check(r.has_value(), "pak.append.writer.reader.open");
        if (r) {
            Check(r->Find(tour::PakAssetKind::Texture, "textures/w.ktx2") &&
                      r->Find(tour::PakAssetKind::Texture, "textures/append.ktx2") != nullptr,
                  "pak.append.writer.both.served");
        }
    }
    fs::remove_all(dir, ec);
}

// ---------------------------------------------------------------------------
// Malformed-range rejection (the bounds-contract regression): every
// case builds a pak whose CRC is RECOMPUTED over the tampered fields -
// a CRC only proves the bytes are as-authored, so these isolate the
// RANGE checks from the corruption detector. The adversarial shapes
// are the unsigned-overflow class: `offset + size` and
// `off + kTocEntryFixed` WRAP and can sail through an additive `>`
// compare (the pre-fix checks did exactly that, and Payload() then
// handed subspan() an out-of-range pair).
// ---------------------------------------------------------------------------

// Hand-rolled minimal pak image (the fuzz corpus needs field-level
// control ::tour::PakWriter does not expose): header | 16B payload | TOC(1
// entry, path "a") | footer, all little-endian, the SMP8 entry layout
// (slot + contentCrc + pathLen after offset/size). Mutators patch
// fields and recompute the TOC CRC so the reader's CRC gate always
// passes.
struct RawPak {
    std::vector<uint8_t> bytes;
    size_t tocOffset = 0;
    size_t entryOff = 0;
    size_t footerOff = 0;

    void Put32(size_t at, uint32_t v) {
        memcpy(&bytes[at], &v, 4);
    }
    void Put64(size_t at, uint64_t v) {
        memcpy(&bytes[at], &v, 8);
    }

    // SMP8 reseat: the footer CRC covers ONLY the TOC bytes
    // [tocOffset, footerOff) (the small mount metadata).
    void Reseat() {
        const uint32_t crc = tour::PakCrc32(bytes.data() + tocOffset, footerOff - tocOffset);
        Put32(footerOff + 16, crc);
    }
};

RawPak BuildRawPak(uint64_t entryOffset, uint64_t entrySize, const std::string& path = "a") {
    RawPak p;
    const size_t payloadOff = 32, payloadLen = 16;
    p.tocOffset = payloadOff + payloadLen; // 48
    p.entryOff = p.tocOffset;
    // SMP8 fixed entry: 44 bytes (hash, kind, flags, offset, size,
    // slot, contentCrc, pathLen) + the path.
    p.footerOff = p.tocOffset + 44 + path.size();
    p.bytes.assign(p.footerOff + 24, 0);
    p.Put32(0, tour::kPakMagic);
    p.Put64(12, p.tocOffset);
    p.Put64(20, 1); // tocCount
    for (size_t i = 0; i < payloadLen; ++i)
        p.bytes[payloadOff + i] = static_cast<uint8_t>(i);
    p.Put64(p.entryOff + 0, tour::PakHashPath(path));
    p.Put32(p.entryOff + 8, static_cast<uint32_t>(tour::PakAssetKind::Texture));
    p.Put32(p.entryOff + 12, 0); // flags
    p.Put64(p.entryOff + 16, entryOffset);
    p.Put64(p.entryOff + 24, entrySize);
    p.Put32(p.entryOff + 32, 0); // slot
    // The page's contentCrc over the payload bytes (the baseline case
    // serves the page; the tampered-offset cases reject at the range
    // checks before any fetch).
    p.Put32(p.entryOff + 36, tour::PakCrc32(p.bytes.data() + payloadOff, payloadLen));
    p.Put32(p.entryOff + 40, static_cast<uint32_t>(path.size()));
    if (!path.empty())
        memcpy(&p.bytes[p.entryOff + 44], path.data(), path.size());
    p.Put64(p.footerOff + 0, p.tocOffset);
    p.Put64(p.footerOff + 8, 1);
    p.Put32(p.footerOff + 20, tour::kPakFooterMagic);
    p.Reseat();
    return p;
}

// Patch tocOffset in header + footer together (the reader requires
// them to agree), then reseat the CRC.
void SetTocOffset(RawPak& p, uint64_t v) {
    p.Put64(12, v);
    p.Put64(p.footerOff + 0, v);
    p.Reseat();
}

bool OpenRaw(const RawPak& p) {
    std::string err;
    return tour::PakReader::Open(std::span<const uint8_t>(p.bytes), err).has_value();
}

void TestPakMalformedBounds() {
    // Baseline: the well-formed shape opens (the rejects below are
    // the SAME image with one field bent).
    {
        RawPak p = BuildRawPak(32, 16);
        Check(OpenRaw(p), "pak.bounds.baseline.opens");
        std::string err;
        auto r = tour::PakReader::Open(std::span<const uint8_t>(p.bytes), err);
        if (r) {
            const auto* e = r->Find(tour::PakAssetKind::Texture, "a");
            Check(e != nullptr && r->Payload(*e).size() == 16, "pak.bounds.baseline.payload");
        }
    }
    // offset = UINT64_MAX, size = 1: the classic wrap - the old
    // additive `offset + size > tocOffset` saw 0 and PASSED, then
    // Payload() subspan(SIZE_MAX, 1) read wild memory.
    {
        RawPak p = BuildRawPak(UINT64_MAX, 1);
        Check(!OpenRaw(p), "pak.bounds.offset.wrap.rejected");
    }
    // offset near the wrap point, size completing it:
    // (UINT64_MAX - 47) + 48 == 0 <= tocOffset under the old check.
    {
        RawPak p = BuildRawPak(UINT64_MAX - 47, 48);
        Check(!OpenRaw(p), "pak.bounds.offset.wrap2.rejected");
    }
    // size = UINT64_MAX from a valid offset: 40 + UINT64_MAX wraps to
    // 39 <= 48 under the old additive check.
    {
        RawPak p = BuildRawPak(40, UINT64_MAX);
        Check(!OpenRaw(p), "pak.bounds.size.wrap.rejected");
    }
    // Nil and unassigned semantic range gaps are never valid TOC entries.
    for (uint32_t kind : {0u, 13u, 255u}) {
        RawPak p = BuildRawPak(32, 16);
        p.Put32(p.entryOff + 8, kind);
        p.Reseat();
        Check(!OpenRaw(p), "pak.bounds.kind-reserved-rejected");
    }
    // Blob pointing INSIDE the header (offset 0, 8 bytes): in-bounds
    // for the image but outside the payload region - rejected.
    {
        RawPak p = BuildRawPak(0, 8);
        Check(!OpenRaw(p), "pak.bounds.offset.below.header.rejected");
    }
    // Blob range ending past the TOC start (unwrapped, plain overrun).
    {
        RawPak p = BuildRawPak(44, 8); // 44 + 8 = 52 > 48
        Check(!OpenRaw(p), "pak.bounds.overrun.rejected");
    }
    // Blob AT the TOC start with nonzero size.
    {
        RawPak p = BuildRawPak(48, 8); // == tocOffset
        Check(!OpenRaw(p), "pak.bounds.at.toc.rejected");
    }
    // tocOffset = UINT64_MAX (header/footer agree, CRC valid): the TOC
    // region gate rejects before any parsing.
    {
        RawPak p = BuildRawPak(32, 16);
        SetTocOffset(p, UINT64_MAX);
        Check(!OpenRaw(p), "pak.bounds.toc.offset.wrap.rejected");
    }
    // tocOffset inside the header (payloads always follow the 32-byte
    // header).
    {
        RawPak p = BuildRawPak(32, 16);
        SetTocOffset(p, 8);
        Check(!OpenRaw(p), "pak.bounds.toc.offset.below.header.rejected");
    }
    // tocOffset so the 36-byte fixed entry cannot fit before the
    // footer (an 8-byte gap): the entry-level subtraction check
    // rejects (the old `off + kTocEntryFixed > image.size()` accepted
    // - the region between fOff and image.size() was parseable).
    {
        RawPak p = BuildRawPak(32, 16);
        SetTocOffset(p, p.footerOff - 8);
        Check(!OpenRaw(p), "pak.bounds.toc.entry.overruns.footer.rejected");
    }
    // tocCount far past what the TOC region can hold (2^40): the
    // parse's first out-of-region entry rejects (bounded work - the
    // loop dies on the first overrun, never on tocCount iterations).
    {
        RawPak p = BuildRawPak(32, 16);
        p.Put64(20, 1ull << 40);
        p.Put64(p.footerOff + 8, 1ull << 40);
        p.Reseat();
        Check(!OpenRaw(p), "pak.bounds.toc.count.oversized.rejected");
    }
    // Zero-length path with its matching hash + an EXACT TOC: accepted
    // (a harmless row - Find() only ever queries normalized non-empty
    // paths). The SMP8 parser TIGHTENED the shape: the TOC must end
    // EXACTLY, so the slack byte the SMP7-era pin tolerated is now a
    // deliberate rejection (pinned right below).
    {
        RawPak p = BuildRawPak(32, 16, "");
        std::string err;
        auto r = tour::PakReader::Open(std::span<const uint8_t>(p.bytes), err);
        Check(r.has_value(), "pak.bounds.zero.pathlen.accepted");
        if (r)
            Check(r->EntryCount() == 1, "pak.bounds.zero.pathlen.entry");
    }
    // The SMP8 tightening itself: a zero-length path with a leftover
    // slack byte after the entry (the old pin's shape) is rejected -
    // the TOC may not carry unaccounted bytes.
    {
        RawPak p = BuildRawPak(32, 16, "a");
        p.Put32(p.entryOff + 40, 0); // pathLen 0, the "a" byte stays
        p.Put64(p.entryOff + 0, tour::PakHashPath(""));
        p.Reseat();
        Check(!OpenRaw(p), "pak.bounds.toc.slack.rejected");
    }
}

// ---------------------------------------------------------------------------
// Concurrent first-use appends (the CRC-table race regression): every
// append streams Crc32FeedFile + Crc32FeedBytes - the OLD mutable
// function-static tables initialized through an unsynchronized
// `static bool init` raced exactly here. Threads append to DISTINCT
// pak files (no cross-file contention) so any failure is the shared
// table, not the files. Registered FIRST in main(): the table's
// first-use window is process-wide, and any earlier pak CRC would
// spend it before the threads arrive. Best-effort as a functional
// test; run a TSan build of this binary to make the race loud.
// ---------------------------------------------------------------------------
void TestPakAppendConcurrentFirstUse() {
    namespace fs = std::filesystem;
    constexpr int kThreads = 8;
    constexpr int kAppendsPerThread = 4;
    const auto dir = fs::temp_directory_path() / "tourmaline_pak_concurrent";
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);

    std::atomic<int> failures = 0;
    std::atomic<bool> go = false;
    std::vector<std::thread> threads;
    threads.reserve(kThreads);
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&, t] {
            // Spin until every thread is parked at the start line so
            // the first appends overlap maximally.
            while (!go.load(std::memory_order_acquire))
                std::this_thread::yield();
            const std::string pakPath = (dir / ("thr" + std::to_string(t) + ".pak")).string();
            for (int a = 0; a < kAppendsPerThread; ++a) {
                const std::vector<uint8_t> payload(64, static_cast<uint8_t>(t * 16 + a));
                std::vector<std::pair<std::string, std::span<const uint8_t>>> blobs = {
                    {"textures/t" + std::to_string(t) + "_" + std::to_string(a) + ".bin", payload}};
                std::vector<tour::PakAppendInfo> infos;
                std::string err;
                if (!tour::AppendPakBlobs(pakPath, tour::PakAssetKind::Texture, blobs, infos, err))
                    ++failures;
            }
        });
    }
    go.store(true, std::memory_order_release);
    for (auto& th : threads)
        th.join();
    Check(failures.load() == 0, "pak.append.concurrent.success");

    // Every thread's pak must be openable with the exact appended
    // entries intact (the CRC the concurrent appends computed must be
    // the true image CRC - a raced table fill would have written a
    // wrong footer CRC).
    int opened = 0, entries = 0;
    for (int t = 0; t < kThreads; ++t) {
        const std::string pakPath = (dir / ("thr" + std::to_string(t) + ".pak")).string();
        std::ifstream f(pakPath, std::ios::binary);
        if (!f)
            continue;
        std::vector<uint8_t> img;
        f.seekg(0, std::ios::end);
        img.resize(size_t(f.tellg()));
        f.seekg(0);
        f.read(reinterpret_cast<char*>(img.data()), std::streamsize(img.size()));
        std::string err;
        auto r = tour::PakReader::Open(std::span<const uint8_t>(img), err);
        if (r) {
            ++opened;
            entries += int(r->EntryCount());
        }
    }
    Check(opened == kThreads, "pak.append.concurrent.all.open");
    Check(entries == kThreads * kAppendsPerThread, "pak.append.concurrent.entry.count");
    fs::remove_all(dir, ec);
}

void TestLz4Codec() {
    // Highly compressible data round-trips.
    std::vector<uint8_t> raw(64 * 1024, 0xAB);
    for (size_t i = 0; i < raw.size(); i += 64)
        raw[i] = static_cast<uint8_t>(i >> 6);
    std::vector<uint8_t> comp;
    Check(smvk::Lz4Compress(std::span<const uint8_t>(raw), comp), "lz4.compress.ok");
    Check(!comp.empty() && comp.size() < raw.size(), "lz4.compress.shrinks");
    std::vector<uint8_t> back;
    Check(smvk::Lz4Decompress(std::span<const uint8_t>(comp), raw.size(), back),
          "lz4.decompress.ok");
    Check(back == raw, "lz4.roundtrip.bytes");
    // Wrong output size fails instead of overrunning.
    std::vector<uint8_t> wrong;
    Check(!smvk::Lz4Decompress(std::span<const uint8_t>(comp), raw.size() + 1, wrong),
          "lz4.decompress.sizemiss");
    // Truncated block fails.
    std::vector<uint8_t> trunc(comp.begin(), comp.end() - 1);
    std::vector<uint8_t> truncOut;
    Check(!smvk::Lz4Decompress(std::span<const uint8_t>(trunc), raw.size(), truncOut),
          "lz4.decompress.trunc");
    // Empty input rejected.
    std::vector<uint8_t> emptyOut;
    Check(!smvk::Lz4Compress(std::span<const uint8_t>{}, emptyOut), "lz4.compress.empty");
    // Blob helpers: tiny payloads stay stored verbatim.
    std::vector<uint8_t> tiny = {1, 2, 3, 4};
    auto [tinyStored, tinyFlag] =
        smvk::CompressPakBlob(std::span<const uint8_t>(tiny), smvk::PakCompression::Lz4);
    Check(!tinyFlag && tinyStored == tiny, "lz4.blob.tiny.raw");
    // None mode never compresses.
    auto [rawStored, rawFlag] =
        smvk::CompressPakBlob(std::span<const uint8_t>(raw), smvk::PakCompression::None);
    Check(!rawFlag && rawStored == raw, "lz4.blob.none.raw");
    // LZ4 mode compresses the big blob with the 8-byte size prefix.
    auto [lz4Stored, lz4Flag] =
        smvk::CompressPakBlob(std::span<const uint8_t>(raw), smvk::PakCompression::Lz4);
    Check(lz4Flag && lz4Stored.size() < raw.size(), "lz4.blob.shrinks");
    std::vector<uint8_t> blobBack;
    Check(smvk::DecompressPakBlob(std::span<const uint8_t>(lz4Stored), true, blobBack),
          "lz4.blob.parse");
    Check(blobBack == raw, "lz4.blob.roundtrip");
}

void TestPakCompressedRoundTrip() {
    tour::PakWriter w;
    w.SetCompression(smvk::PakCompression::Lz4);
    // Compressible mesh-like payload (repeated vertex-ish pattern).
    std::vector<uint8_t> big(32 * 1024, 0);
    for (size_t i = 0; i < big.size(); ++i)
        big[i] = static_cast<uint8_t>((i * 7) & 0xFF);
    Check(w.AddBlob(tour::PakAssetKind::Mesh, "models/big#mesh.0", big), "paklz4.add.big");
    std::vector<uint8_t> scene = {9, 9, 9};
    Check(w.AddBlob(tour::PakAssetKind::Scene, "<cluster-local>#scene", scene), "paklz4.add.scene");
    Check(w.CompressedEntryCount() == 1, "paklz4.compressed.count");
    std::vector<uint8_t> img = w.Finalize();
    Check(img.size() > 64, "paklz4.finalize.size");

    std::string err;
    auto r = tour::PakReader::Open(std::span<const uint8_t>(img), err);
    Check(r.has_value(), "paklz4.open.ok");
    if (!r) {
        std::cout << "  paklz4 error: " << err << "\n";
        return;
    }
    Check(r->CompressedEntryCount() == 1, "paklz4.reader.count");
    const auto* mesh = r->Find(tour::PakAssetKind::Mesh, "models/big#mesh.0");
    Check(mesh != nullptr, "paklz4.find.mesh");
    if (mesh) {
        auto payload = r->Payload(*mesh);
        Check(payload.size() == big.size() && memcmp(payload.data(), big.data(), big.size()) == 0,
              "paklz4.payload.bytes");
    }
    // SMP8 PAGE VERIFICATION: a corrupt byte inside the STORED LZ4
    // block passes the small mount (TOC-only CRC) and fails AT THE
    // PAGE — Payload() throws + VerifyAll() reports.
    {
        std::vector<uint8_t> bad = img;
        if (bad.size() > 80)
            bad[60] ^= 0xFF; // inside the stored (compressed) blob
        std::string err2;
        auto rBad = tour::PakReader::Open(std::span<const uint8_t>(bad), err2);
        Check(rBad.has_value(), "paklz4.corrupt.mount-tolerates-page");
        bool threw = false;
        if (rBad) {
            const auto* m2 = rBad->Find(tour::PakAssetKind::Mesh, "models/big#mesh.0");
            if (m2) {
                try {
                    (void)rBad->Payload(*m2);
                } catch (const std::runtime_error&) {
                    threw = true;
                }
            }
            std::string verr;
            Check(!rBad->VerifyAll(verr), "paklz4.corrupt.verifyall");
        }
        Check(threw, "paklz4.corrupt.page-throws");
    }

    // Compressed textures stay servable through the VFS backend.
    tour::PakWriter w2;
    w2.SetCompression(smvk::PakCompression::Lz4);
    std::vector<uint8_t> ktx(4096, 0x5A);
    auto tp =
        tour::BuildTexturePayload("textures/big.ktx2", 1, 2, 3, 4, std::span<const uint8_t>(ktx));
    w2.AddBlob(tour::PakAssetKind::Texture, "textures/big.ktx2", std::move(tp));
    w2.AddBlob(tour::PakAssetKind::Scene, "<cluster-local>#scene", {1});
    auto img2 = std::make_shared<const std::vector<uint8_t>>(w2.Finalize());
    auto backend = tour::PakBackend::Open(img2, "lz4.pak", err);
    Check(backend != nullptr, "paklz4.backend.open");
    if (backend) {
        smvk::OverlayVfs vfs;
        vfs.Mount(backend, 0, "lz4.pak");
        auto bytes = vfs.TryRead("textures/big.ktx2");
        Check(bytes && bytes->size() == ktx.size() && (*bytes)[0] == 0x5A, "paklz4.backend.serve");
    }
}

// SMP8 (the paged break): the format's new surface pinned directly —
// the mesh-plan codec + join, the stable slots, the FILE-BACKED open
// (positional page reads with no resident image), and the lazy
// per-page verification contract (mount = small TOC metadata; the
// page CRC checks at fetch / VerifyAll - never at boot).
void TestPakSmp8() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "tourmaline_smp8";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    // The plan codec: write/parse round trip + malformed refusals.
    {
        std::vector<tour::PakMeshPlanFamily> fams = {
            {"content/models/tree.geometry",
             {{"content/models/tree.geometry#mesh.0/prim.0", 0},
              {"content/models/tree.geometry#mesh.0/prim.0/lod1", 1},
              {"content/models/tree.geometry#mesh.0/prim.0/lod2", 2}}},
            {"content/models/rock.geometry", {{"content/models/rock.geometry#mesh.0/prim.0", 0}}},
        };
        const std::vector<uint8_t> blob = tour::WriteMeshPlanBlob(fams);
        std::vector<tour::PakMeshPlanFamily> back;
        std::string perr;
        Check(tour::ParseMeshPlanBlob(std::span<const uint8_t>(blob), back, perr) &&
                  back.size() == 2 && back[0].familyPath == fams[0].familyPath &&
                  back[0].members.size() == 3 &&
                  back[0].members[0].tocPath == fams[0].members[0].tocPath &&
                  back[0].members[0].lodIndex == 0 &&
                  back[0].members[1].tocPath == fams[0].members[1].tocPath &&
                  back[0].members[1].lodIndex == 1 && back[0].members[2].lodIndex == 2 &&
                  back[1].familyPath == fams[1].familyPath && back[1].members.size() == 1,
              "smp8.plan.roundtrip");
        // Truncated + trailing junk refuse.
        std::vector<tour::PakMeshPlanFamily> junk;
        Check(!tour::ParseMeshPlanBlob(
                  std::span<const uint8_t>(blob.data(), blob.size() - 3), junk, perr),
              "smp8.plan.truncated-refused");
        std::vector<uint8_t> trailing = blob;
        trailing.push_back(0);
        Check(!tour::ParseMeshPlanBlob(std::span<const uint8_t>(trailing), junk, perr),
              "smp8.plan.trailing-refused");
    }

    // A pak carrying a plan + slots; the join serves through
    // MeshPlanFamily.
    tour::PakWriter w;
    const std::string treeFamily = "content/models/tree.geometry";
    Check(w.AddBlob(tour::PakAssetKind::Mesh, treeFamily + "#mesh.0/prim.0", {1, 2, 3, 4}),
          "smp8.add.base");
    Check(w.AddBlob(tour::PakAssetKind::Mesh, treeFamily + "#mesh.0/prim.0/lod1", {5, 6, 7, 8}),
          "smp8.add.lod");
    Check(w.AddBlob(tour::PakAssetKind::Texture, "textures/a.ktx2", {9, 9, 9}), "smp8.add.tex");
    {
        std::vector<tour::PakMeshPlanFamily> fams = {
            {treeFamily,
             {{treeFamily + "#mesh.0/prim.0", 0}, {treeFamily + "#mesh.0/prim.0/lod1", 1}}},
        };
        Check(w.AddBlob(
                  tour::PakAssetKind::Plan, tour::kPakMeshPlanPath, tour::WriteMeshPlanBlob(fams)),
              "smp8.add.plan");
    }
    const std::vector<uint8_t> img = w.Finalize();
    const fs::path pakPath = tmp / "smp8.pak";
    {
        std::ofstream f(pakPath, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(img.data()), std::streamsize(img.size()));
    }

    // Image-backed: slots + the join.
    {
        std::string err;
        auto r = tour::PakReader::Open(std::span<const uint8_t>(img), err);
        Check(r.has_value(), "smp8.open.ok");
        if (r) {
            // Slots: sequential writer ordinals, FindBySlot resolves.
            Check(r->FindBySlot(0) != nullptr &&
                      r->FindBySlot(0)->path == treeFamily + "#mesh.0/prim.0" &&
                      r->FindBySlot(1)->path == treeFamily + "#mesh.0/prim.0/lod1" &&
                      r->FindBySlot(2)->path == "textures/a.ktx2" &&
                      r->FindBySlot(3)->path == tour::kPakMeshPlanPath &&
                      r->FindBySlot(999) == nullptr,
                  "smp8.slots");
            // The join: base + lod sibling with LOD indices.
            std::vector<tour::PakMeshPlanMember> members;
            std::string jerr;
            Check(r->MeshPlanFamily(treeFamily, members, jerr) && members.size() == 2 &&
                      members[0].lodIndex == 0 && members[1].lodIndex == 1,
                  "smp8.join-family");
            // VerifyAll on a pristine image passes.
            std::string verr;
            Check(r->VerifyAll(verr) && verr.empty(), "smp8.verifyall.ok");
        }
    }

    // FILE-BACKED: the header/footer/TOC-only mount + positional page
    // reads; payload parity with the image-backed form + HasImage
    // false + ImageData null.
    {
        std::string err;
        auto r = tour::PakReader::OpenFile(pakPath.generic_string(), err);
        Check(r.has_value(), "smp8.file.open");
        if (r) {
            Check(!r->HasImage() && r->ImageData() == nullptr, "smp8.file.no-image");
            Check(r->EntryCount() == 4, "smp8.file.entries");
            const auto* base = r->Find(tour::PakAssetKind::Mesh, treeFamily + "#mesh.0/prim.0");
            Check(base != nullptr, "smp8.file.find");
            if (base) {
                const auto payload = r->Payload(*base);
                Check(payload.size() == 4 && payload[0] == 1, "smp8.file.page-parity");
            }
            // The join serves identically from the file-backed reader.
            std::vector<tour::PakMeshPlanMember> members;
            std::string jerr;
            Check(r->MeshPlanFamily(treeFamily, members, jerr) && members.size() == 2,
                  "smp8.file.join");
            // VerifyAll over the file passes.
            std::string verr;
            Check(r->VerifyAll(verr) && verr.empty(), "smp8.file.verifyall");
        }
        // A MISSING file refuses loudly.
        std::string merr;
        Check(!tour::PakReader::OpenFile((tmp / "missing.pak").generic_string(), merr) &&
                  !merr.empty(),
              "smp8.file.missing-refused");
    }

    // FILE-BACKED page corruption: the mount opens (the TOC is fine),
    // the corrupt page's fetch throws, VerifyAll names it, the clean
    // sibling page still serves.
    {
        std::vector<uint8_t> bad = img;
        bad[32] ^= 0xFF; // the base mesh blob's first byte
        const fs::path badPath = tmp / "smp8bad.pak";
        {
            std::ofstream f(badPath, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(bad.data()), std::streamsize(bad.size()));
        }
        std::string err;
        auto r = tour::PakReader::OpenFile(badPath.generic_string(), err);
        Check(r.has_value(), "smp8.file.corrupt.mount-tolerant");
        if (r) {
            const auto* base = r->Find(tour::PakAssetKind::Mesh, treeFamily + "#mesh.0/prim.0");
            bool threw = false;
            if (base) {
                try {
                    (void)r->Payload(*base);
                } catch (const std::runtime_error&) {
                    threw = true;
                }
            }
            Check(threw, "smp8.file.corrupt.page-throws");
            const auto* lod = r->Find(tour::PakAssetKind::Mesh, treeFamily + "#mesh.0/prim.0/lod1");
            Check(lod != nullptr && r->Payload(*lod).size() == 4,
                  "smp8.file.corrupt.sibling-clean");
            std::string verr;
            Check(!r->VerifyAll(verr) && !verr.empty(), "smp8.file.corrupt.verifyall");
        }
    }

    // Dead epochs fail closed: an SMP7 image (forged with a valid
    // shape) is refused at the magic - the format has NO compat
    // reader, content recooks from zero.
    {
        std::vector<uint8_t> smp7 = img;
        const uint32_t oldMagic = 0x39504D53u;  // "SMP9"
        const uint32_t oldFooter = 0x394D504Bu; // "KPM9"
        memcpy(smp7.data(), &oldMagic, 4);
        memcpy(smp7.data() + smp7.size() - 4, &oldFooter, 4);
        std::string err;
        Check(!tour::PakReader::Open(std::span<const uint8_t>(smp7), err) &&
                  err.find("recook") != std::string::npos,
              "smp8.smp7-rejected");
        {
            std::ofstream f(tmp / "smp7.pak", std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(smp7.data()), std::streamsize(smp7.size()));
        }
        std::string ferr2;
        Check(!tour::PakReader::OpenFile((tmp / "smp7.pak").generic_string(), ferr2) &&
                  ferr2.find("recook") != std::string::npos,
              "smp8.smp7-file-rejected");
    }

    fs::remove_all(tmp, ec);
}

// THE ASYNC PAK PAGER (docs/pak_vnext.md): page-granular reads over a
// pak FILE — the demand/prefetch lanes, in-flight dedup, the pinned
// bounded pool, cancellation, the per-page failure surfacing, and the
// parity with the image-backed reader.
void TestPakPager() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "tourmaline_pager";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    // A pak: a compressible mesh payload (LZ4), a plain scene blob, a
    // texture envelope.
    tour::PakWriter w;
    w.SetCompression(smvk::PakCompression::Lz4);
    std::vector<uint8_t> big(64 * 1024);
    for (size_t i = 0; i < big.size(); ++i)
        big[i] = static_cast<uint8_t>((i * 7) & 0xFF);
    Check(w.AddBlob(tour::PakAssetKind::Mesh, "models/big#mesh.0", big), "pager.add.mesh");
    Check(w.AddBlob(tour::PakAssetKind::Scene, "scene/only", {1, 2, 3, 4}), "pager.add.scene");
    const std::vector<uint8_t> ktx = {7, 8, 9, 10};
    w.AddBlob(tour::PakAssetKind::Texture,
              "textures/a.ktx2",
              tour::BuildTexturePayload(
                  "textures/a.ktx2", -1, -1, -1, -1, std::span<const uint8_t>(ktx)));
    const std::vector<uint8_t> img = w.Finalize();
    const fs::path pakPath = tmp / "pager.pak";
    {
        std::ofstream f(pakPath, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(img.data()), std::streamsize(img.size()));
    }
    const std::string pak = pakPath.generic_string();

    // Open + payload parity with the image-backed reader (LZ4 + plain
    // pages both decode identically) + the single disk read.
    {
        smvk::PakPager pager(pak);
        Check(pager.Valid(), "pager.open");
        const auto* mesh = pager.Reader().Find(tour::PakAssetKind::Mesh, "models/big#mesh.0");
        Check(mesh != nullptr, "pager.find.mesh");
        std::string err;
        auto page = pager.Read(*mesh, err);
        Check(bool(page) && err.empty() && page.size() == big.size() &&
                  memcmp(page.data(), big.data(), big.size()) == 0,
              "pager.page-parity-lz4");
        const auto stats = pager.PageStats();
        Check(stats.diskReads == 1 && stats.residentPages == 1, "pager.one-disk-read");
        // DEDUP: concurrent requests for the same page ATTACH — one
        // disk read total, every Acquire succeeds.
        std::vector<smvk::PakPager::Request> reqs;
        for (int i = 0; i < 8; ++i)
            reqs.push_back(pager.ReadAsync(*mesh));
        bool allServed = true;
        for (const auto& r : reqs) {
            std::string aerr;
            auto p = pager.Acquire(r, aerr);
            allServed = allServed && bool(p) && p.size() == big.size();
        }
        Check(allServed && pager.PageStats().diskReads == 1, "pager.dedup-attaches");
        // Prefetch satisfies a later demand read (attach to the
        // queued/in-flight/resident page - still one read).
        const auto* scene = pager.Reader().Find(tour::PakAssetKind::Scene, "scene/only");
        pager.Prefetch(*scene);
        std::string serr;
        auto spage = pager.Read(*scene, serr);
        Check(spage && spage.size() == 4 && pager.PageStats().diskReads == 2,
              "pager.prefetch-satisfies-demand");
        // Cancellation of a RESIDENT page refuses (deterministic side
        // of the cancel contract); unknown requests refuse.
        smvk::PakPager::Request bogus;
        Check(!pager.Cancel(bogus), "pager.cancel-unknown-refused");
        smvk::PakPager::Request live = pager.ReadAsync(*scene);
        Check(!pager.Cancel(live), "pager.cancel-resident-refused");
    }

    // The pinned bounded pool: pins + demand WAITERS survive the
    // budget; unpinned LRU pages evict on trim; a pinned page's bytes
    // stay valid across evictions. (A budget below ONE page is the
    // adversarial case: the install -> pin window must never evict
    // the page out from under its waiter - the livelock the waiters
    // counter exists to break.)
    {
        smvk::PakPager pager(pak);
        pager.SetBudget(1024); // far below any page
        const auto* mesh = pager.Reader().Find(tour::PakAssetKind::Mesh, "models/big#mesh.0");
        const auto* scene = pager.Reader().Find(tour::PakAssetKind::Scene, "scene/only");
        std::string err;
        auto pinned = pager.Read(*mesh, err);
        Check(bool(pinned), "pager.pin-read");
        Check(pager.PageStats().residentPages == 1, "pager.pin-survives-budget");
        {
            std::string serr;
            auto temp = pager.Read(*scene, serr);
            Check(bool(temp), "pager.pin-second-page");
            // Both pages stay: the pinned one + the one being waited
            // on (over budget is the holders' doing, not the pool's).
            Check(pager.PageStats().residentPages == 2, "pager.pin-over-budget-both-resident");
        }
        // temp died: an explicit trim evicts the UNPINNED page; the
        // PINNED one stays + its bytes are untouched.
        pager.SetBudget(1024);
        const auto stats = pager.PageStats();
        Check(stats.evictions == 1 && stats.residentPages == 1, "pager.evict-unpinned-lru");
        Check(pinned.size() == big.size() && memcmp(pinned.data(), big.data(), big.size()) == 0,
              "pager.pinned-bytes-valid");
        // Releasing the pin lets a later trim drop it.
        pinned = {};
        pager.SetBudget(1024);
        Check(pager.PageStats().residentPages == 0, "pager.trim-after-unpin");
    }

    // A CORRUPT PAGE fails AT the page (the SMP8 lazy verification
    // surfaced by the pager) — its neighbors stay servable.
    {
        std::string serr;
        auto imgReader = tour::PakReader::Open(std::span<const uint8_t>(img), serr);
        Check(imgReader.has_value(), "pager.corrupt.source-open");
        if (imgReader) {
            const auto* scene = imgReader->Find(tour::PakAssetKind::Scene, "scene/only");
            Check(scene != nullptr, "pager.corrupt.find-scene");
            if (scene) {
                std::vector<uint8_t> bad = img;
                bad[size_t(scene->offset)] ^= 0xFF;
                const fs::path badPath = tmp / "pagerbad.pak";
                {
                    std::ofstream f(badPath, std::ios::binary | std::ios::trunc);
                    f.write(reinterpret_cast<const char*>(bad.data()), std::streamsize(bad.size()));
                }
                smvk::PakPager pager(badPath.generic_string());
                Check(pager.Valid(), "pager.corrupt.open");
                const auto* scene2 = pager.Reader().Find(tour::PakAssetKind::Scene, "scene/only");
                const auto* mesh2 =
                    pager.Reader().Find(tour::PakAssetKind::Mesh, "models/big#mesh.0");
                std::string perr;
                auto page = pager.Read(*scene2, perr);
                Check(!page && perr.find("corrupt page") != std::string::npos,
                      "pager.corrupt-page-fails-loud");
                std::string merr;
                auto mesh = pager.Read(*mesh2, merr);
                Check(mesh && mesh.size() == big.size(), "pager.corrupt-sibling-serves");
            }
        }
    }

    // Bad inputs: a missing file + a garbage file refuse loudly; reads
    // on an invalid pager never touch anything.
    {
        smvk::PakPager missing((tmp / "missing.pak").generic_string());
        Check(!missing.Valid() && !missing.OpenError().empty(), "pager.missing-refused");
        const fs::path garbagePath = tmp / "garbage.pak";
        {
            std::ofstream f(garbagePath, std::ios::binary | std::ios::trunc);
            const char bytes[64] = {};
            f.write(bytes, sizeof(bytes));
        }
        smvk::PakPager garbage(garbagePath.generic_string());
        Check(!garbage.Valid() && garbage.OpenError().find("magic") != std::string::npos,
              "pager.garbage-refused");
    }
    // Concurrency: threads demanding the same + different pages; every
    // Acquire served, per-page dedup holds (each DISTINCT page read
    // exactly once).
    {
        smvk::PakPager pager(pak);
        const auto* mesh = pager.Reader().Find(tour::PakAssetKind::Mesh, "models/big#mesh.0");
        const auto* scene = pager.Reader().Find(tour::PakAssetKind::Scene, "scene/only");
        std::atomic<int> failures{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 8; ++t) {
            threads.emplace_back([&, t] {
                const tour::PakTocEntry& e = (t % 2) ? *mesh : *scene;
                for (int i = 0; i < 16; ++i) {
                    std::string err;
                    auto page = pager.Read(e, err);
                    if (!page || !err.empty())
                        ++failures;
                }
            });
        }
        for (auto& th : threads)
            th.join();
        Check(failures.load() == 0, "pager.concurrent-all-served");
        Check(pager.PageStats().diskReads == 2, "pager.concurrent-dedup");
    }

    fs::remove_all(tmp, ec);
}

// PROJECT-DEFINED NODE SCHEMAS (Engine/Scene/node_schema.h — the
// custom-node-schema lane): the authored text form, the cooked
// layout, the per-pak registry blob, and the scene blob's v19
// schema-association round trip (through ParseSceneBlob, the
// GPU-less reader).
void TestNodeSchemas() {
    // The authored text form: fields, defaults (scalars, vec3, ref,
    // str, fixed arrays), stable ids.
    smvk::NodeSchema schema;
    {
        const std::string text = "# the stable id never changes; the name may\n"
                                 "schema ZombieSpawner 3001\n"
                                 "  attr respawnTime f32 = 12.0\n"
                                 "  attr maxAlive u32 = 8\n"
                                 "  attr spawnOffset vec3 = 1 2 3\n"
                                 "  attr guardMesh ref = 0x3000\n"
                                 "  attr patrolPoints vec3 2 = 0 0 0  10 0 0\n"
                                 "  attr enabled bool = 1\n"
                                 "  attr label str = \"spawner\"\n";
        std::string perr;
        Check(smvk::ParseNodeSchemaText(text, schema, perr), "schema.parse");
        Check(schema.id == 3001 && schema.name == "ZombieSpawner" && schema.fields.size() == 7,
              "schema.parse.fields");
        // Defaults decode: f32 at its offset, vec3 components, the
        // ref content id (u64 LE), the str (len + bytes).
        const smvk::SchemaField* respawn = schema.Field(0);
        Check(respawn && respawn->offset == 0 && respawn->defaultValue.size() == 4,
              "schema.layout.first");
        float f = 0;
        if (respawn)
            std::memcpy(&f, respawn->defaultValue.data(), 4);
        Check(f == 12.0f, "schema.default.f32");
        const smvk::SchemaField* offset3 = schema.Field(2);
        Check(offset3 && offset3->stride == 12 && offset3->defaultValue.size() == 12,
              "schema.layout.vec3");
        const smvk::SchemaField* ref = schema.Field(3);
        Check(ref && ref->offset == 24 && ref->stride == 8, "schema.layout.ref-align8");
        uint64_t refId = 0;
        if (ref)
            std::memcpy(
                &refId, ref->defaultValue.data(), std::min<size_t>(8, ref->defaultValue.size()));
        Check(refId == 0x3000, "schema.default.ref");
        const smvk::SchemaField* arr = schema.Field(4);
        Check(arr && arr->count == 2 && arr->stride == 12 && arr->defaultValue.size() == 24,
              "schema.layout.array");
        const smvk::SchemaField* str = schema.Field(6);
        Check(str && str->count == 1 && str->defaultValue.size() >= 4 + 7, "schema.layout.str");
        uint32_t strLen = 0;
        if (str && str->defaultValue.size() >= 4) {
            std::memcpy(&strLen, str->defaultValue.data(), 4);
            Check(strLen == 7 && std::memcmp(str->defaultValue.data() + 4, "spawner", 7) == 0,
                  "schema.default.str");
        } else {
            Check(false, "schema.default.str");
        }
        // The full cooked block size: fields in order, NATURALLY
        // aligned (f32@0, u32@4, vec3@8..20, ref@24..32 (align 8),
        // vec3[2]@32..56, bool@56..60, str tail@60: 4+7 padded ->
        // 72).
        Check(schema.valueBytes == 72, "schema.layout.value-bytes");
    }
    // Malformed: unknown type, bad count, wrong literal count, dup
    // names, missing header, str-not-last.
    {
        const char* bads[] = {
            "schema X 1\n attr a quat = 1",
            "schema X 1\n attr a f32 0 = 1",
            "schema X 1\n attr a vec3 = 1 2",
            "schema X 1\n attr a f32 = 1\n attr a f32 = 2",
            "attr a f32 = 1",
            "schema X 0\n attr a f32 = 1",
            // str must be layout-terminal (the variable tail).
            "schema X 1\n attr a str = \"x\"\n attr b f32 = 1",
        };
        for (const char* text : bads) {
            smvk::NodeSchema junk;
            std::string perr;
            Check(!smvk::ParseNodeSchemaText(text, junk, perr), "schema.parse-malformed");
        }
    }
    // The multi-schema file form.
    {
        const std::string file = "schema A 3001\n attr x f32 = 1\n"
                                 "schema B 3002\n attr y u32 = 2\n attr z ref = 0x2000\n";
        std::vector<smvk::NodeSchema> parsed;
        std::string perr;
        Check(smvk::ParseNodeSchemaFile(file, parsed, perr) && parsed.size() == 2 &&
                  parsed[0].id == 3001 && parsed[1].id == 3002 && parsed[1].fields.size() == 2,
              "schema.file-multi");
    }
    // The registry blob codec + the in-pak round trip.
    {
        const std::vector<uint8_t> blob = smvk::WriteSchemaRegistryBlob({schema});
        std::vector<smvk::NodeSchema> back;
        std::string rerr;
        Check(smvk::ParseSchemaRegistryBlob(std::span<const uint8_t>(blob), back, rerr) &&
                  back.size() == 1 && back[0].id == 3001 &&
                  back[0].valueBytes == schema.valueBytes &&
                  back[0].fields.size() == schema.fields.size() &&
                  back[0].Field(3)->offset == schema.Field(3)->offset,
              "schema.registry-roundtrip");
        std::vector<smvk::NodeSchema> junk;
        Check(!smvk::ParseSchemaRegistryBlob(
                  std::span<const uint8_t>(blob.data(), blob.size() - 4), junk, rerr),
              "schema.registry-truncated-refused");

        // Through a pak: the Schema-kind blob at the reserved path.
        tour::PakWriter w;
        Check(w.AddBlob(tour::PakAssetKind::Schema, smvk::kPakSchemaRegistryPath, blob),
              "schema.pak-add");
        const std::vector<uint8_t> img = w.Finalize();
        std::string oerr;
        auto r = tour::PakReader::Open(std::span<const uint8_t>(img), oerr);
        Check(r.has_value(), "schema.pak-open");
        if (r) {
            const auto* e = r->Find(tour::PakAssetKind::Schema, smvk::kPakSchemaRegistryPath);
            Check(e != nullptr, "schema.pak-find");
            std::vector<smvk::NodeSchema> loaded;
            std::string lerr;
            Check(e && smvk::ParseSchemaRegistryBlob(r->Payload(*e), loaded, lerr) &&
                      loaded.size() == 1 && loaded[0].id == 3001,
                  "schema.pak-registry-serves");
        }
    }
    // The scene blob's v19 round trip: an offline cluster carrying a
    // schema association cooks + reads back byte-exact (through
    // ParseSceneBlob, the GPU-less reader).
    {
        auto c = std::make_unique<tour::WorldPage>(nullptr);
        c->SetOfflineMode(true);
        const int root = addNode(c->m_hierarchy, -1, 0);
        const int child = addNode(c->m_hierarchy, root, 1);
        // The cooked value block: the schema's defaults.
        std::vector<uint8_t> values(schema.valueBytes, 0);
        for (const smvk::SchemaField& f : schema.fields)
            std::memcpy(values.data() + f.offset,
                        f.defaultValue.data(),
                        std::min(f.defaultValue.size(), values.size() - f.offset));
        Check(SetSchemaAssoc(c->m_hierarchy, ::tour::NodeId(child), 3001, values),
              "schema.set-assoc");
        tour::PakWriter w;
        std::string serr;
        smvk::WorldPageSerializeStats stats;
        Check(smvk::SerializeCluster(*c, w, &stats, &serr, &schema, 1), "schema.serialize");
        const std::vector<uint8_t> img = w.Finalize();
        std::string oerr;
        auto r = tour::PakReader::Open(std::span<const uint8_t>(img), oerr);
        Check(r.has_value(), "schema.scene-pak-open");
        if (r) {
            const auto* e = r->Find(tour::PakAssetKind::Scene, "<cluster-local>#scene");
            Check(e != nullptr, "schema.scene-find");
            ::tour::TransformHierarchy scene;
            std::string name;
            std::string perr;
            Check(e && smvk::ParseSceneBlob(r->Payload(*e), scene, name, nullptr, perr),
                  "schema.scene-parse");
            Check(scene.tables.schemaAssocs.size() == 1 &&
                      scene.tables.schemaAssocs[0].schemaId == 3001 &&
                      scene.tables.schemaAssocs[0].values == values &&
                      FindSchemaAssoc(scene, scene.tables.schemaAssocs[0].node) != nullptr,
                  "schema.scene-row-roundtrip");
            // The registry blob rides the same pak.
            const auto* reg = r->Find(tour::PakAssetKind::Schema, smvk::kPakSchemaRegistryPath);
            std::vector<smvk::NodeSchema> loaded;
            std::string lerr;
            Check(reg && smvk::ParseSchemaRegistryBlob(r->Payload(*reg), loaded, lerr) &&
                      loaded.size() == 1,
                  "schema.scene-registry-rides");
        }
        // A schema-less cluster: the v19 section is UNIFORM (zero
        // rows) — old-shape blobs still parse.
        {
            auto bare = std::make_unique<tour::WorldPage>(nullptr);
            bare->SetOfflineMode(true);
            addNode(bare->m_hierarchy, -1, 0);
            tour::PakWriter w2;
            Check(smvk::SerializeCluster(*bare, w2, nullptr, &serr), "schema.serialize-bare");
            auto img2 = w2.Finalize();
            auto r2 = tour::PakReader::Open(std::span<const uint8_t>(img2), oerr);
            Check(r2.has_value(), "schema.bare-pak-open");
            if (r2) {
                const auto* e = r2->Find(tour::PakAssetKind::Scene, "<cluster-local>#scene");
                ::tour::TransformHierarchy scene;
                std::string name;
                std::string perr;
                Check(e && smvk::ParseSceneBlob(r2->Payload(*e), scene, name, nullptr, perr) &&
                          scene.tables.schemaAssocs.empty(),
                      "schema.bare-zero-rows");
            }
        }
    }
}

// THE LAYOUT FINGERPRINTS (Engine/Asset/asset_plan.h — the compiled
// static plans' fail-closed contract): determinism, the deliberate
// CONTENT exclusion (a payload-only redeploy keeps the fingerprint —
// no recompile), and the layout sensitivity (slots, lengths, kinds,
// the mesh-plan join all move it).
void TestPakLayoutFingerprint() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "tourmaline_planfp";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);

    const auto writePak = [&](const char* name, const std::vector<uint8_t>& img) {
        std::ofstream f(tmp / name, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(img.data()), std::streamsize(img.size()));
    };
    tour::PakWriter w;
    w.AddBlob(tour::PakAssetKind::Mesh, "content/models/tree.geometry#mesh.0/prim.0", {1, 2, 3, 4});
    w.AddBlob(tour::PakAssetKind::Texture,
              "textures/a.ktx2",
              tour::BuildTexturePayload("textures/a.ktx2",
                                        -1,
                                        -1,
                                        -1,
                                        -1,
                                        std::span<const uint8_t>(std::vector<uint8_t>{9, 9, 9})));
    {
        std::vector<tour::PakMeshPlanFamily> plan = {
            {"content/models/tree.geometry", {{"content/models/tree.geometry#mesh.0/prim.0", 0}}},
        };
        w.AddBlob(tour::PakAssetKind::Plan, tour::kPakMeshPlanPath, tour::WriteMeshPlanBlob(plan));
    }
    const std::vector<uint8_t> img = w.Finalize();
    writePak("a.pak", img);
    // A CONTENT-ONLY variant: the same layout, one payload byte
    // different (the texture's ktx tail).
    std::vector<uint8_t> repixel = img;
    {
        std::string oerr;
        auto r = tour::PakReader::Open(std::span<const uint8_t>(repixel), oerr);
        if (r) {
            if (const auto* e = r->Find(tour::PakAssetKind::Texture, "textures/a.ktx2"))
                repixel[size_t(e->offset + e->size - 1)] ^= 0xFF;
        }
    }
    writePak("repixel.pak", repixel);
    // A LAYOUT variant: one entry's LENGTH changes (a re-cooked
    // payload of a different size).
    {
        tour::PakWriter w2;
        w2.AddBlob(
            tour::PakAssetKind::Mesh, "content/models/tree.geometry#mesh.0/prim.0", {1, 2, 3});
        w2.AddBlob(
            tour::PakAssetKind::Texture,
            "textures/a.ktx2",
            tour::BuildTexturePayload("textures/a.ktx2",
                                      -1,
                                      -1,
                                      -1,
                                      -1,
                                      std::span<const uint8_t>(std::vector<uint8_t>{9, 9, 9})));
        std::vector<tour::PakMeshPlanFamily> plan = {
            {"content/models/tree.geometry", {{"content/models/tree.geometry#mesh.0/prim.0", 0}}},
        };
        w2.AddBlob(tour::PakAssetKind::Plan, tour::kPakMeshPlanPath, tour::WriteMeshPlanBlob(plan));
        writePak("relayout.pak", w2.Finalize());
    }
    // A MESH-PLAN variant: the same entries, the JOIN changes (a new
    // LOD member reference).
    {
        tour::PakWriter w3;
        w3.AddBlob(
            tour::PakAssetKind::Mesh, "content/models/tree.geometry#mesh.0/prim.0", {1, 2, 3, 4});
        w3.AddBlob(
            tour::PakAssetKind::Texture,
            "textures/a.ktx2",
            tour::BuildTexturePayload("textures/a.ktx2",
                                      -1,
                                      -1,
                                      -1,
                                      -1,
                                      std::span<const uint8_t>(std::vector<uint8_t>{9, 9, 9})));
        std::vector<tour::PakMeshPlanFamily> plan = {
            {"content/models/tree.geometry",
             {{"content/models/tree.geometry#mesh.0/prim.0", 0},
              {"content/models/tree.geometry"
               "#mesh.0/prim.0/lod1",
               1}}},
        };
        w3.AddBlob(tour::PakAssetKind::Plan, tour::kPakMeshPlanPath, tour::WriteMeshPlanBlob(plan));
        writePak("replan.pak", w3.Finalize());
    }

    const auto fpOf = [&](const char* name) -> std::string {
        std::string oerr;
        auto r = tour::PakReader::OpenFile((tmp / name).generic_string(), oerr);
        Check(r.has_value(), (std::string("planfp.open.") + name).c_str());
        return r ? tour::PakLayoutFingerprint(*r) : std::string();
    };
    const std::string fpA = fpOf("a.pak");
    // Determinism: the same file folds the same.
    Check(fpOf("a.pak") == fpA, "planfp.deterministic");
    // CONTENT-ONLY change: the SAME fingerprint (the payload-only
    // redeploy needs NO recompile — the acceptance contract; the
    // per-page contentCrc owns runtime integrity, not the layout).
    Check(fpOf("repixel.pak") == fpA, "planfp.content-excluded");
    // LENGTH change: a DIFFERENT fingerprint (lengths are covered).
    Check(fpOf("relayout.pak") != fpA, "planfp.length-covered");
    // The mesh-plan join is covered.
    Check(fpOf("replan.pak") != fpA, "planfp.meshplan-covered");
    // The LIST fold: the pak names + per-pak fingerprints.
    {
        const std::string names[2] = {"one.pak", "two.pak"};
        const std::string fps[2] = {fpA, fpA};
        Check(tour::PakBakeStem("content/sea-rock-abcdef0123456789.pak") == "sea-rock" &&
                  tour::PakBakeStem("C:\\paks\\a-b.pak") == "a-b" &&
                  tour::PakBakeStem("a-1234567Z01234567.pak") == "a-1234567Z01234567" &&
                  tour::PakBakeStem("bare") == "bare",
              "planfp.bake-stem");
        const std::string listA = tour::FoldPakLayouts(names, fps, 2);
        Check(tour::FoldPakLayouts(names, fps, 2) == listA, "planfp.list-deterministic");
        // The order matters (mount order is an assumption).
        const std::string swapped[2] = {"two.pak", "one.pak"};
        Check(tour::FoldPakLayouts(swapped, fps, 2) != listA, "planfp.list-order-covered");
        // A pak's layout change moves the list.
        const std::string fps2[2] = {fpOf("relayout.pak"), fpA};
        Check(tour::FoldPakLayouts(names, fps2, 2) != listA, "planfp.list-pak-covered");
    }
    fs::remove_all(tmp, ec);
}

void TestPakBackendServesTextures() {
    tour::PakWriter w;
    auto tp = tour::BuildTexturePayload("textures/brick.ktx2",
                                        -1,
                                        -1,
                                        -1,
                                        -1,
                                        std::span<const uint8_t>(std::vector<uint8_t>{10, 20, 30}));
    w.AddBlob(tour::PakAssetKind::Texture, "textures/brick.ktx2", std::move(tp));
    std::vector<uint8_t> scene = {1};
    w.AddBlob(tour::PakAssetKind::Scene, "<cluster-local>#scene", scene);
    auto img = std::make_shared<const std::vector<uint8_t>>(w.Finalize());
    std::string err;
    auto backend = tour::PakBackend::Open(img, "test.pak", err);
    Check(backend != nullptr, "pakbackend.open");
    if (!backend) {
        std::cout << "  backend error: " << err << "\n";
        return;
    }
    smvk::OverlayVfs vfs;
    vfs.Mount(backend, 0, "test.pak");
    auto bytes = vfs.TryRead("textures/brick.ktx2");
    Check(bytes && bytes->size() == 3 && (*bytes)[0] == 10, "pakbackend.serve.ktx");
    Check(!vfs.Exists("models/s.gltf"), "pakbackend.nontex.invisible");
    auto dir = vfs.ListDir("textures");
    Check(dir.size() == 1 && dir[0] == "textures/brick.ktx2", "pakbackend.listdir");
}

tour::MeshData MakeQuad() {
    tour::MeshData u;
    for (int i = 0; i < 4; ++i) {
        tour::MeshVertex v{};
        v.pos = {(i & 1) ? 1.0f : 0.0f, (i & 2) ? 1.0f : 0.0f, 0.0f};
        v.color = {1, 1, 1, 1};
        v.texCoord = {v.pos.x, v.pos.y};
        v.normal = {0, 0, 1};
        v.tangent = {1, 0, 0, 1};
        u.vertices.push_back(v);
    }
    u.indices = {0, 1, 2, 0, 2, 3};
    u.aabbMin = {0, 0, 0};
    u.aabbMax = {1, 1, 0};
    return u;
}

// 3x3 vertex grid on z=0 (4 quads, 8 triangles): left quads chart 0,
// right quads chart 1, seam column x=1 duplicated per chart with
// DIFFERENT chart-local uvs (position-identical, like the bake's
// per-corner stamping). Chart uvs are affine in position per chart —
// the exact case where simplified triangles reuse LOD0's
// parameterization without error. chartOf receives one chart id per
// vertex (parallel to the vertices); each vertex also carries its id
// in chartId, like a stamped cook upload.
tour::MeshData MakeTwoChartGrid(std::vector<uint32_t>& chartOf) {
    chartOf.clear();
    tour::MeshData u;
    auto vert = [&](float x, float y, uint32_t chart, float cu, float cv) {
        tour::MeshVertex v{};
        v.pos = {x, y, 0.0f};
        v.color = {1, 1, 1, 1};
        v.texCoord = {x * 0.5f, y * 0.5f};
        v.texCoord2 = {cu, cv};
        v.normal = {0, 0, 1};
        v.tangent = {1, 0, 0, 1};
        v.chartId = chart;
        chartOf.push_back(chart);
        u.vertices.push_back(v);
    };
    // Chart uv extents stay well under kLodCrossChartUvSpan (0.45):
    // within-chart triangles span at most |du|+|dv| = 0.075+0.30 = 0.375,
    // while any cross-chart corner pair spans >= 0.625.
    for (int y = 0; y <= 2; ++y)
        vert(0.0f, float(y), 0, 0.10f, 0.10f + 0.15f * float(y));
    for (int y = 0; y <= 2; ++y)
        vert(1.0f, float(y), 0, 0.175f, 0.10f + 0.15f * float(y));
    for (int y = 0; y <= 2; ++y)
        vert(1.0f, float(y), 1, 0.80f, 0.10f + 0.15f * float(y));
    for (int y = 0; y <= 2; ++y)
        vert(2.0f, float(y), 1, 0.875f, 0.10f + 0.15f * float(y));
    // chart 0: verts 0..5 (x=0: 0,1,2 | x=1: 3,4,5)
    // chart 1: verts 6..11 (x=1: 6,7,8 | x=2: 9,10,11)
    auto id = [](int x, int y, int chart) -> uint32_t {
        return chart == 0 ? (x == 0 ? uint32_t(y) : 3u + uint32_t(y))
                          : (x == 1 ? 6u + uint32_t(y) : 9u + uint32_t(y));
    };
    for (int y = 0; y < 2; ++y) {
        // Left quad (chart 0).
        const uint32_t a = id(0, y, 0), b = id(1, y, 0), c = id(0, y + 1, 0), d = id(1, y + 1, 0);
        u.indices.insert(u.indices.end(), {a, b, c, b, d, c});
        // Right quad (chart 1).
        const uint32_t a2 = id(1, y, 1), b2 = id(2, y, 1), c2 = id(1, y + 1, 1),
                       d2 = id(2, y + 1, 1);
        u.indices.insert(u.indices.end(), {a2, b2, c2, b2, d2, c2});
    }
    u.aabbMin = {0.0f, 0.0f, 0.0f};
    u.aabbMax = {2.0f, 2.0f, 0.0f};
    u.surfaces.push_back({0, uint32_t(u.indices.size()), 0});
    return u;
}

void TestMeshOpt() {
    smvk::MeshOptConfig cfg; // all passes on
    auto quad = MakeQuad();
    smvk::MeshOptStats stats;
    smvk::LodInfo lod;
    Check(smvk::OptimizeMeshData(quad, cfg, 7, &stats, &lod), "meshopt.quad.ok");
    Check(quad.vertices.size() == 4 && quad.indices.size() == 6, "meshopt.quad.topology");
    Check(stats.triangles == 2 && stats.lodGroupId == 7, "meshopt.quad.stats");
    Check(stats.acmrAfter > 0.0f && stats.acmrAfter <= stats.acmrBefore + 1e-5f,
          "meshopt.quad.acmr");
    Check(lod.lodIndex == 0 && lod.screenThreshold < 0.0f, "meshopt.lod.unplugged");
    Check(lod.triCount == 2, "meshopt.lod.tris");

    // Weld merges duplicated vertices.
    auto dup = MakeQuad();
    dup.vertices.push_back(dup.vertices[0]);
    dup.vertices.push_back(dup.vertices[1]);
    dup.vertices.push_back(dup.vertices[2]);
    dup.indices = {4, 5, 6, 0, 2, 3};
    smvk::MeshOptStats ws;
    Check(smvk::OptimizeMeshData(dup, cfg, 0, &ws, nullptr), "meshopt.weld.ok");
    Check(ws.outVertices == 4, "meshopt.weld.merged");

    // Degenerate input fails softly.
    tour::MeshData empty;
    smvk::LodInfo elod;
    Check(!smvk::OptimizeMeshData(empty, cfg, 0, nullptr, &elod), "meshopt.empty.false");
    Check(elod.lodIndex == 0, "meshopt.empty.lodmarker");

    // Disabled config leaves data untouched.
    auto q2 = MakeQuad();
    smvk::MeshOptConfig off;
    off.enabled = false;
    Check(!smvk::OptimizeMeshData(q2, off, 0), "meshopt.disabled.false");
    Check(q2.vertices.size() == 4, "meshopt.disabled.untouched");
}

void TestSmoothNormalRepair() {
    // Thin double-sided card modeled as one triangle wound both ways
    // (shared vertices, opposing faces — the decimated-foliage case that
    // produced the distant-sibling black band): the area-weighted
    // accumulation cancels to exactly zero. Pre-repair this left the
    // (0,1,0) fallback, which disagrees with both faces (dot == 0) and
    // shades black where it interpolates backwards (NdotL <= 0 kills
    // the sun, the GI SH samples the dark lobe).
    tour::MeshData u;
    auto vert = [&](float x, float y, float z) {
        tour::MeshVertex v{};
        v.pos = {x, y, z};
        v.color = {1, 1, 1, 1};
        v.texCoord = {x, y};
        v.normal = {0, 0, 1};
        v.tangent = {1, 0, 0, 1};
        u.vertices.push_back(v);
    };
    vert(0.0f, 0.0f, 0.0f);         // 0
    vert(1.0f, 0.0f, 0.0f);         // 1
    vert(0.0f, 1.0f, 0.0f);         // 2
    vert(5.0f, 5.0f, 5.0f);         // 3: unreferenced (keeps the +Y fallback)
    u.indices = {0, 1, 2, 0, 2, 1}; // +Z then -Z, same verts
    u.aabbMin = {0, 0, 0};
    u.aabbMax = {1, 1, 0};
    smvk::ComputeSmoothNormals(u);
    // Every referenced vertex must end unit-length and agreeing with its
    // dominant face (dot > 0). The dominant face is T0 (+Z: first max on
    // the area tie), so the repaired normals must point +Z here.
    for (int i = 0; i < 3; ++i) {
        const glm::vec3& n = u.vertices[i].normal;
        Check(std::isfinite(n.x + n.y + n.z) && fabsf(glm::length(n) - 1.0f) < 1e-5f,
              "smoothnorm.repair.unit");
        Check(glm::dot(n, glm::vec3(0.0f, 0.0f, 1.0f)) > 0.0f, "smoothnorm.repair.agrees");
    }
    // Unreferenced vertices keep the legacy +Y fallback (no face to
    // agree with, so the repair correctly skips them).
    {
        const glm::vec3& n = u.vertices[3].normal;
        Check(fabsf(n.x) < 1e-6f && fabsf(n.y - 1.0f) < 1e-6f && fabsf(n.z) < 1e-6f,
              "smoothnorm.repair.unreferenced");
    }
    // Clean single-sided quad (consistent CCW winding — note MakeQuad
    // itself mixes windings, so this control builds its own): pure
    // accumulation, repair must not fire (exact +Z preserved).
    tour::MeshData q;
    for (int i = 0; i < 4; ++i) {
        tour::MeshVertex v{};
        v.pos = {(i & 1) ? 1.0f : 0.0f, (i & 2) ? 1.0f : 0.0f, 0.0f};
        v.color = {1, 1, 1, 1};
        v.texCoord = {v.pos.x, v.pos.y};
        v.normal = {0, 0, 1};
        v.tangent = {1, 0, 0, 1};
        q.vertices.push_back(v);
    }
    q.indices = {0, 1, 2, 1, 3, 2}; // both CCW (+Z)
    q.aabbMin = {0, 0, 0};
    q.aabbMax = {1, 1, 0};
    smvk::ComputeSmoothNormals(q);
    for (const auto& v : q.vertices)
        Check(fabsf(v.normal.x) < 1e-6f && fabsf(v.normal.y) < 1e-6f &&
                  fabsf(v.normal.z - 1.0f) < 1e-6f,
              "smoothnorm.repair.clean");
}

tour::MeshData MakeGrid(int n) {
    tour::MeshData u;
    for (int iy = 0; iy <= n; ++iy)
        for (int ix = 0; ix <= n; ++ix) {
            tour::MeshVertex v{};
            v.pos = {(float)ix, (float)iy, 0.1f * sinf((float)ix * 0.7f) * cosf((float)iy * 0.7f)};
            v.color = {1, 1, 1, 1};
            v.texCoord = {(float)ix / n, (float)iy / n};
            v.normal = {0, 0, 1};
            v.tangent = {1, 0, 0, 1};
            u.vertices.push_back(v);
        }
    auto at = [n](int ix, int iy) { return (uint32_t)(iy * (n + 1) + ix); };
    for (int iy = 0; iy < n; ++iy)
        for (int ix = 0; ix < n; ++ix) {
            u.indices.insert(u.indices.end(), {at(ix, iy), at(ix + 1, iy), at(ix, iy + 1)});
            u.indices.insert(u.indices.end(), {at(ix + 1, iy), at(ix + 1, iy + 1), at(ix, iy + 1)});
        }
    u.aabbMin = {0, 0, -1};
    u.aabbMax = {(float)n, (float)n, 1};
    return u;
}

// Flat grid with adversarial checker UVs: geometrically a perfect plane
// (positions-only simplify would nuke it for ~zero error) but every edge
// spans the full texture, so any collapse destroys the parameterization.
tour::MeshData MakeCheckerGrid(int n) {
    tour::MeshData u;
    for (int iy = 0; iy <= n; ++iy)
        for (int ix = 0; ix <= n; ++ix) {
            tour::MeshVertex v{};
            v.pos = {(float)ix, (float)iy, 0.0f};
            v.color = {1, 1, 1, 1};
            const float c = ((ix + iy) & 1) ? 1.0f : 0.0f;
            v.texCoord = {c, c};
            v.normal = {0, 0, 1};
            v.tangent = {1, 0, 0, 1};
            u.vertices.push_back(v);
        }
    auto at = [n](int ix, int iy) { return (uint32_t)(iy * (n + 1) + ix); };
    for (int iy = 0; iy < n; ++iy)
        for (int ix = 0; ix < n; ++ix) {
            u.indices.insert(u.indices.end(), {at(ix, iy), at(ix + 1, iy), at(ix, iy + 1)});
            u.indices.insert(u.indices.end(), {at(ix + 1, iy), at(ix + 1, iy + 1), at(ix, iy + 1)});
        }
    u.aabbMin = {0, 0, 0};
    u.aabbMax = {(float)n, (float)n, 0};
    return u;
}

void TestLodChain() {
    // LOD chain on a tessellated grid: ratios must yield a strictly
    // coarser chain with finite, non-negative local errors.
    smvk::MeshOptConfig cfg;
    cfg.generateLods = true;
    cfg.lodRatios = {0.6f, 0.3f, 0.12f};
    cfg.lodTargetError = 0.05f;
    auto grid = MakeGrid(16);
    for (auto& v : grid.vertices)
        v.normal = {0, 0, -1}; // Incompatible with the grid's +Z winding.
    const size_t baseTris = grid.indices.size() / 3;
    std::vector<smvk::CookedLod> chain;
    Check(smvk::BuildLodChainForUpload(grid, cfg, chain), "lod.grid.valid");
    Check(!chain.empty(), "lod.grid.nonempty");
    bool strictlyCoarser = true;
    size_t prev = baseTris;
    for (const auto& l : chain) {
        if (l.triCount >= prev)
            strictlyCoarser = false;
        prev = l.triCount;
        if (!std::isfinite(l.relativeError) || !std::isfinite(l.localError) ||
            l.relativeError < 0.0f || l.localError < 0.0f)
            strictlyCoarser = false;
        if (l.upload.vertices.empty() || l.upload.indices.empty())
            strictlyCoarser = false;
    }
    Check(strictlyCoarser, "lod.grid.coarser");
    Check(chain.size() <= cfg.lodRatios.size(), "lod.grid.bounded");

    // Backward normals must be re-derived from the decimated topology.
    // Independently re-accumulate area-weighted normals per sibling and
    // compare against what was cooked.
    bool framesRecooked = true;
    for (const auto& l : chain) {
        const auto& up = l.upload;
        std::vector<glm::vec3> acc(up.vertices.size(), glm::vec3(0.0f));
        for (size_t t = 0; t + 2 < up.indices.size(); t += 3) {
            const uint32_t i0 = up.indices[t], i1 = up.indices[t + 1], i2 = up.indices[t + 2];
            const glm::vec3 fn = glm::cross(up.vertices[i1].pos - up.vertices[i0].pos,
                                            up.vertices[i2].pos - up.vertices[i0].pos);
            acc[i0] += fn;
            acc[i1] += fn;
            acc[i2] += fn;
        }
        for (size_t i = 0; i < up.vertices.size(); ++i) {
            const glm::vec3 n = up.vertices[i].normal;
            if (!std::isfinite(n.x) || !std::isfinite(n.y) || !std::isfinite(n.z) ||
                fabsf(glm::length(n) - 1.0f) > 1e-4f) {
                framesRecooked = false;
                break;
            }
            const glm::vec3 expect = (glm::dot(acc[i], acc[i]) > 1e-24f)
                                         ? glm::normalize(acc[i])
                                         : glm::vec3(0.0f, 1.0f, 0.0f);
            if (glm::dot(n, expect) < 0.999f) {
                framesRecooked = false;
                break;
            }
            const glm::vec4 tan = up.vertices[i].tangent;
            if (!std::isfinite(tan.x) || !std::isfinite(tan.y) || !std::isfinite(tan.z) ||
                fabsf(glm::length(glm::vec3(tan)) - 1.0f) > 1e-4f ||
                fabsf(fabsf(tan.w) - 1.0f) > 1e-4f || fabsf(glm::dot(glm::vec3(tan), n)) > 1e-3f) {
                framesRecooked = false;
                break;
            }
        }
        if (!framesRecooked)
            break;
    }
    Check(framesRecooked, "lod.grid.frames.recooked");

    // The projected simplifier error only budgets geometry. Dropping
    // compatible shading normals at the same switch can relight an entire
    // rock. Exercise preservation and repair in the same sibling.
    {
        auto source = MakeGrid(16);
        const glm::vec3 tilted = glm::normalize(glm::vec3(0.5f, 0.0f, 1.0f));
        const glm::vec3 face(0.0f, 0.0f, 1.0f);
        for (auto& v : source.vertices) {
            v.pos.z = 0.0f;
            v.normal = v.pos.x < 8.0f ? tilted : glm::vec3(0.0f);
        }
        for (bool coverage : {false, true}) {
            std::vector<smvk::CookedLod> siblings;
            Check(smvk::BuildLodChainForUpload(source, cfg, siblings, coverage) &&
                      !siblings.empty(),
                  "lod.normals.siblings");
            bool left = false, right = false, framesOk = true;
            for (const auto& sibling : siblings) {
                for (const auto& v : sibling.upload.vertices) {
                    left |= v.pos.x < 8.0f;
                    right |= v.pos.x >= 8.0f;
                    const auto expected = (!coverage && v.pos.x < 8.0f) ? tilted : face;
                    framesOk &= glm::length(v.normal - expected) < 1e-5f &&
                                fabsf(glm::dot(glm::vec3(v.tangent), v.normal)) < 1e-5f;
                }
            }
            Check(left && right && framesOk,
                  coverage ? "lod.normals.cutout.rebuild" : "lod.normals.opaque.preserve");
        }
    }

    // Tiny mesh: 2-tri quad must be fully filtered (min triangles = 8).
    auto quad = MakeQuad();
    std::vector<smvk::CookedLod> tiny;
    Check(smvk::BuildLodChainForUpload(quad, cfg, tiny), "lod.tiny.valid");
    Check(tiny.empty(), "lod.tiny.filtered");

    // Cutout path (preserveCoverage): UV-aware simplify + locked borders.
    // Foliage quads sample coverage from the alpha texture via UVs, so a
    // positions-only decimation that collapses borders / stretches UVs
    // flashes background through the leaves on every LOD switch.
    {
        auto cut = MakeGrid(16);
        std::vector<smvk::CookedLod> cchain;
        Check(smvk::BuildLodChainForUpload(cut, cfg, cchain, true), "lod.cutout.valid");
        Check(!cchain.empty(), "lod.cutout.nonempty");
        // Locked borders: every LOD0 edge vertex must survive bit-exact in
        // each kept sibling (border verts are never moved or removed).
        const int n = 16;
        bool bordersKept = true;
        for (const auto& l : cchain) {
            for (const auto& v : cut.vertices) {
                const bool edge = v.pos.x == 0.0f || v.pos.x == (float)n || v.pos.y == 0.0f ||
                                  v.pos.y == (float)n;
                if (!edge)
                    continue;
                bool found = false;
                for (const auto& kv : l.upload.vertices) {
                    if (kv.pos == v.pos) {
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    bordersKept = false;
                    break;
                }
            }
            if (!bordersKept)
                break;
            if (!std::isfinite(l.relativeError) || !std::isfinite(l.localError) ||
                l.relativeError < 0.0f || l.localError < 0.0f) {
                bordersKept = false;
                break;
            }
        }
        Check(bordersKept, "lod.cutout.borders");
    }

    // Degenerate input fails softly.
    tour::MeshData empty;
    std::vector<smvk::CookedLod> deg;
    Check(!smvk::BuildLodChainForUpload(empty, cfg, deg), "lod.empty.false");

    // Albedo-UV awareness: the default sibling path carries texCoord in
    // the error metric (MeshOptConfig::lodUvAware, on by default). On a
    // flat checker-UV sheet the position error is ~zero either way, but
    // the UV term must inflate the reported error vs positions-only; the
    // flag-off path must reproduce the positions-only result.
    {
        smvk::MeshOptConfig uvCfg;
        uvCfg.generateLods = true;
        uvCfg.lodRatios = {0.6f};
        uvCfg.lodTargetError = 0.05f;
        auto checker = MakeCheckerGrid(8);
        std::vector<smvk::CookedLod> uvChain;
        Check(smvk::BuildLodChainForUpload(checker, uvCfg, uvChain), "lod.uv.valid");
        smvk::MeshOptConfig posCfg = uvCfg;
        posCfg.lodUvAware = false;
        std::vector<smvk::CookedLod> posChain;
        Check(smvk::BuildLodChainForUpload(checker, posCfg, posChain), "lod.uv.posonly.valid");
        Check(!uvChain.empty() && !posChain.empty(), "lod.uv.nonempty");
        if (!uvChain.empty() && !posChain.empty()) {
            Check(uvChain[0].localError > posChain[0].localError * 1.1f, "lod.uv.inflates");
            Check(posChain[0].localError < 1e-3f, "lod.uv.posonly.zeroerr");
        }
    }

    // URI helpers round-trip (views + arenas, no std::string round-trip).
    const std::string base = "models/q.gltf#mesh.0/prim.0";
    const smvk::StringViewT sib = smvk::LodSiblingUri(base, 2);
    Check(sib == base + "/lod2", "lod.uri.sibling");
    Check(smvk::BaseMeshUriForLod(sib) == base, "lod.uri.base");
    Check(smvk::BaseMeshUriForLod(base) == base, "lod.uri.base.passthrough");

    // Node scale: identity 1, max axis wins, translation ignored.
    Check(smvk::MaxScaleOfMatrix(glm::mat4(1.0f)) == 1.0f, "lod.scale.identity");
    {
        glm::mat4 m(1.0f);
        m[0] = glm::vec4(2.0f, 0, 0, 0);
        m[1] = glm::vec4(0, 3.0f, 0, 0);
        m[2] = glm::vec4(0, 0, 4.0f, 0);
        m[3] = glm::vec4(100.0f, 0, 0, 1);
        Check(smvk::MaxScaleOfMatrix(m) == 4.0f, "lod.scale.maxaxis");
    }

    // LOD error storage contract (the FinalizeLodWorldErrors removal):
    // the serialized simplifyError is MESH-LOCAL (scale-free); the pick
    // composes the instance scale at runtime - local error * the
    // instance's MaxScaleOfMatrix * the projection. Baking a scene
    // transform into the artifact compounded per re-cook (CookLodSiblings
    // skips meshes that already carry siblings, so a cook-time scaling
    // pass re-applied the node scale to already-scaled errors every run:
    // Sponza's 0.008 root shrank them 125x per re-cook and the picker
    // served the coarsest LOD centimeters from the camera).
    {
        using namespace smvk;
        glm::mat4 root(1.0f);
        root = glm::scale(root, glm::vec3(0.008f));
        const float localErr = 30.0f; // local units (relErr * extent ~3000)
        const float worldErr = localErr * MaxScaleOfMatrix(root);
        Check(fabsf(worldErr - 0.24f) < 1e-4f, "lod.error.instance-scale");
        // Sponza close-up sanity: 0.24m world error at 2 m, 1080p/45deg
        // projects ~112 px - far over any sane budget, so LOD0 stays
        // near the camera (the compounded 0.008^2 error projected ~1 px
        // and picked the coarsest sibling there).
        const float px = LodProjectedPixelError(worldErr, 2.0f, 1080.0f, 0.7853982f);
        Check(px > 100.0f, "lod.error.closeup-lod0");
        // The compounded error (local * 0.008 * 0.008 - one extra
        // finalize against a loaded world-scaled error) fits the budget
        // at the same distance: the regression this contract forbids.
        const float compounded = localErr * 0.008f * 0.008f;
        const float pxBad = LodProjectedPixelError(compounded, 2.0f, 1080.0f, 0.7853982f);
        Check(pxBad < 1.5f, "lod.error.compounded-fits");
    }
}

void TestLodSelection() {
    // Error-driven transitions share one formula (cook, tests, renderer).
    using namespace smvk;
    const float fov = 0.7853982f; // 45 deg
    const float h = 1080.0f;
    // LOD0 / degenerate inputs never project.
    Check(LodProjectedPixelError(0.0f, 10.0f, h, fov) == 0.0f, "lod.px.zero");
    Check(LodProjectedPixelError(0.02f, 0.0f, h, fov) == 0.0f, "lod.px.nodist");
    // Known value: 0.02m at 1m, 1080p/45deg ~= 26.07px.
    {
        const float px = LodProjectedPixelError(0.02f, 1.0f, h, fov);
        Check(fabsf(px - 26.07f) < 0.05f, "lod.px.value");
    }
    // Switch distance is the inverse: error projects to exactly the budget.
    {
        const float d = LodSwitchDistance(0.02f, h, fov, 1.0f);
        Check(fabsf(d - 26.07f) < 0.05f, "lod.switch.value");
        Check(fabsf(LodProjectedPixelError(0.02f, d, h, fov) - 1.0f) < 1e-3f,
              "lod.switch.roundtrip");
    }
    // Coarsest-in-budget wins; errors grow coarser so the first miss stops.
    {
        const float errors[] = {0.0f, 0.01f, 0.05f};
        // d=5: LOD1 projects ~2.6px > 1px budget -> LOD0.
        Check(SelectLodIndexForDistance(errors, 3, 5.0f, h, fov, 1.0f) == 0, "lod.sel.near");
        // d=50: LOD1 ~0.26px in budget, LOD2 ~1.3px out -> LOD1.
        Check(SelectLodIndexForDistance(errors, 3, 50.0f, h, fov, 1.0f) == 1, "lod.sel.mid");
        // d=500: everything in budget -> coarsest (LOD2).
        Check(SelectLodIndexForDistance(errors, 3, 500.0f, h, fov, 1.0f) == 2, "lod.sel.far");
        // Empty chain -> LOD0.
        Check(SelectLodIndexForDistance(nullptr, 0, 500.0f, h, fov, 1.0f) == 0, "lod.sel.empty");
    }
    // Hysteresis band (currentLod + hysteresis): coarsen needs the tight
    // budget*(1-h), refine needs the loose budget*(1+h); inside the band
    // the current level is sticky.
    {
        const float errors[] = {0.0f, 0.01f, 0.05f};
        constexpr float hys = 0.2f;
        // Distances where LOD1 projects exactly 0.9 / 1.1 / 1.3 px
        // (LOD2 stays far out of budget at all of them).
        const float d09 = LodSwitchDistance(0.01f, h, fov, 0.9f);
        const float d11 = LodSwitchDistance(0.01f, h, fov, 1.1f);
        const float d13 = LodSwitchDistance(0.01f, h, fov, 1.3f);
        // Stateless walk picks LOD1 wherever it is in budget (0.9px);
        // the banded walk needs the 0.8px tight bar to coarsen off LOD0.
        Check(SelectLodIndexForDistance(errors, 3, d09, h, fov, 1.0f) == 1,
              "lod.hyst.stateless.09");
        Check(SelectLodIndexForDistance(errors, 3, d09, h, fov, 1.0f, 0, hys) == 0,
              "lod.hyst.fresh.tightbar");
        Check(SelectLodIndexForDistance(errors, 3, d11, h, fov, 1.0f) == 0,
              "lod.hyst.stateless.11");
        // Already at LOD1: sticky inside the band (0.8 < px <= 1.2), refine
        // only past the loose bar.
        Check(SelectLodIndexForDistance(errors, 3, d09, h, fov, 1.0f, 1, hys) == 1,
              "lod.hyst.sticky");
        Check(SelectLodIndexForDistance(errors, 3, d11, h, fov, 1.0f, 1, hys) == 1,
              "lod.hyst.sticky.loose");
        Check(SelectLodIndexForDistance(errors, 3, d13, h, fov, 1.0f, 1, hys) == 0,
              "lod.hyst.refine");
        // h = 0 is the stateless result for any current level.
        for (uint32_t cur = 0; cur < 3; ++cur) {
            Check(SelectLodIndexForDistance(errors, 3, 50.0f, h, fov, 1.0f, cur, 0.0f) == 1,
                  "lod.hyst.zero.mid");
            Check(SelectLodIndexForDistance(errors, 3, 5.0f, h, fov, 1.0f, cur, 0.0f) == 0,
                  "lod.hyst.zero.near");
            Check(SelectLodIndexForDistance(errors, 3, 500.0f, h, fov, 1.0f, cur, 0.0f) == 2,
                  "lod.hyst.zero.far");
        }
        // Zero-error siblings pass both bars (always safe); a stale level
        // beyond a broken chain refines back to the last good LOD.
        {
            const float ez[] = {0.0f, 0.0f, 0.05f};
            Check(SelectLodIndexForDistance(ez, 3, 5.0f, h, fov, 1.0f, 0, hys) == 1,
                  "lod.hyst.zeroerr");
            const float eb[] = {0.0f, 0.01f, -1.0f};
            Check(SelectLodIndexForDistance(eb, 3, 5000.0f, h, fov, 1.0f, 2, hys) == 1,
                  "lod.hyst.broken.refine");
        }
    }
    // ::tour::World chain resolution over cooked "/lodN" siblings (headless: cook
    // cluster registered with a ::tour::World, no GPU involved).
    {
        auto cluster = std::make_unique<::tour::WorldPage>(nullptr);
        cluster->SetOfflineMode(true);
        auto q = MakeQuad();
        const auto mh = cluster->UploadMesh(q);
        const std::string uri = "models/q.gltf#mesh.4/prim.0";
        cluster->RegisterMeshUri(uri, mh);
        LodInfo lod0;
        lod0.groupId = 4;
        lod0.lodIndex = 0;
        lod0.candidateCount = 2;
        lod0.triCount = 2;
        cluster->RegisterMeshLod(uri, lod0);
        const auto h1 = cluster->UploadMesh(q);
        const smvk::StringViewT uri1 = LodSiblingUri(uri, 1);
        cluster->RegisterMeshUri(uri1, h1);
        LodInfo lod1;
        lod1.groupId = 4;
        lod1.lodIndex = 1;
        lod1.candidateCount = 2;
        lod1.simplifyError = 0.5f; // MESH-LOCAL (scale-free by contract)
        lod1.triCount = 1;
        cluster->RegisterMeshLod(uri1, lod1);
        const int root = addNode(cluster->m_hierarchy, -1, 0);
        const int n1 = addNode(cluster->m_hierarchy, root, 1);
        SetMesh(cluster->m_hierarchy, uint32_t(n1), mh.index());
        // Explicit opt-in: the ::tour::ShaderLodPolicy default is vertex-lit OFF
        // (the derivation only stamps it when DeriveConfig::shaderLods
        // is set), so this test material programs it on by hand.
        ::tour::MaterialCreateInfo shaderLodCi{};
        shaderLodCi.allowFarVertexLit = true;
        const auto shaderLodMatH = cluster->CreateMaterial(shaderLodCi);
        SetMaterial(cluster->m_hierarchy, uint32_t(n1), shaderLodMatH.index());
        cluster->m_hierarchy.localTransform[n1] = glm::scale(glm::mat4(1.0f), glm::vec3(3.0f));
        ::tour::markAsChanged(cluster->m_hierarchy, root);
        ::tour::recalculateGlobalTransforms(cluster->m_hierarchy);
        // (No finalize: the sibling error stays MESH-LOCAL. The node's
        // world scale (3x) turns it into the 1.5 world error AT THE PICK -
        // SelectLodIndex's instanceWorldScale, exactly like
        // ::tour::World::LodIndexForNode composes MaxScaleOfMatrix(globalTransform)
        // per node.)

        ::tour::World world;
        world.RegisterPage(std::move(cluster));
        world.ResolveAndFixup_pages();
        Check(world.meshLocations.size() == 1, "lod.world.meshes");
        Check(world.LodChainLength(0) == 2, "lod.world.chainlen");
        Check(world.CookedLodStats().meshes == 1 && world.CookedLodStats().siblings == 1,
              "lod.world.counts");
        const auto location = world.meshLocations.front();
        world.meshLocations.clear();
        Check(world.CookedLodStats().meshes == 0 && world.CookedLodStats().siblings == 0,
              "lod.world.counts-cleared");
        world.meshLocations.push_back(location);
        world.RebuildLodChains();
        world.RebuildLodChains();
        Check(world.CookedLodStats().meshes == 1 && world.CookedLodStats().siblings == 1,
              "lod.world.counts-rebuilt");
        Check(world.ResolveLodMesh(0, 0).has_value(), "lod.world.lod0");
        Check(world.ResolveLodMesh(0, 1).has_value(), "lod.world.lod1");
        Check(!world.ResolveLodMesh(0, 2).has_value(), "lod.world.lod2.miss");
        // The serialized error is MESH-LOCAL (the instance scale applies
        // at the pick, below).
        Check(fabsf(world.LodErrorAt(0, 1) - 0.5f) < 1e-4f, "lod.world.error");
        // Instance scale 3x -> world error 1.5: err 1.5 projects ~19.5px
        // at 100m (over budget -> LOD0), ~0.39px at 5000m (in budget ->
        // LOD1).
        const float sc = 3.0f;
        Check(world.SelectLodIndex(0, 100.0f, h, fov, 1.0f, 0, sc) == 0, "lod.world.near");
        Check(world.SelectLodIndex(0, 5000.0f, h, fov, 1.0f, 0, sc) == 1, "lod.world.far");
        // The unscaled pick treats 0.5 as world meters: LOD1 fits at
        // ~5000m/3 - the per-instance scale is what makes near views stay
        // on LOD0 for a 3x-scaled instance.
        Check(world.SelectLodIndex(0, 5000.0f, h, fov, 1.0f) == 1, "lod.world.far.unscaled");
        Check(world.GetLodMesh(0, 1) != nullptr, "lod.world.mesh");
        {
            const auto* base = world.GetMesh(0);
            const auto* coarse = world.GetLodMesh(0, 1);
            auto& levels = world.lodChains[0].levels;
            Check(coarse && base && coarse != base, "lod.reflection.distinct");
            auto box = levels.front();
            box.shadowOnly = true;
            levels.push_back(box);
            Check(world.CoarsestRenderableMesh(0) == coarse, "lod.reflection.skip_box");
            levels.back().shadowOnly = false;
            levels.back().resident = false;
            Check(world.CoarsestRenderableMesh(0) == coarse, "lod.reflection.skip_deferred");
            levels[1].resident = false;
            Check(world.CoarsestRenderableMesh(0) == base, "lod.reflection.fallback");
            levels[1].resident = true;
            levels.pop_back();
        }
        // Hysteresis through the ::tour::World (sibling world error 1.5): 1.1 px is
        // inside the loose side of the band but over the plain bar — the
        // stateless pick is LOD0, the band keeps LOD1; 1.3 px refines.
        {
            const float dW11 = LodSwitchDistance(1.5f, h, fov, 1.1f);
            const float dW13 = LodSwitchDistance(1.5f, h, fov, 1.3f);
            Check(world.SelectLodIndex(0, dW11, h, fov, 1.0f, 0, sc) == 0,
                  "lod.world.hyst.stateless");
            // The sticky band is opt-in via the hysteresis selector (the
            // default 0 is the stateless threshold walk the GPU scene uses),
            // so the band checks pass kLodSelectHysteresis explicitly.
            Check(world.SelectLodIndex(0, dW11, h, fov, 1.0f, 1, sc, kLodSelectHysteresis) == 1,
                  "lod.world.hyst.sticky");
            Check(world.SelectLodIndex(0, dW13, h, fov, 1.0f, 1, sc, kLodSelectHysteresis) == 0,
                  "lod.world.hyst.refine");
        }

        // ---- Shader LODs (per-material far-level shading) -----------
        // Vertex-lit whole-program substitution is KILLED: the farthest
        // level of a cooked chain stays on the lit program (with the
        // material's quality specialization when declared) and never
        // swaps to the cheap per-vertex program. Every other level,
        // out-of-range probes and invalid materials resolve default
        // (full-lit, no spec). World node ids are re-based on merge (the
        // world reserves its own root), so the material is located by
        // (cluster, handle) in materialLocations, not by the cluster-
        // scene node id.
        uint32_t shaderLodMat = UINT32_MAX;
        for (uint32_t i = 0; i < (uint32_t)world.materialLocations.size(); ++i) {
            const auto& loc = world.materialLocations[i];
            if (loc.cluster == world.pages.front().get() && loc.handle == shaderLodMatH)
                shaderLodMat = i;
        }
        Check(shaderLodMat != UINT32_MAX, "lod.shader.matwired");
        {
            const auto fs0 = world.FarShadingAt(0, 0, shaderLodMat);
            Check(fs0.isDefault() && !fs0.vertexLit, "lod.shader.l0");
            const auto fs1 = world.FarShadingAt(0, 1, shaderLodMat);
            // allowFarVertexLit is ignored: the farthest level stays
            // full-lit (default quality) instead of demoting.
            Check(fs1.isDefault() && !fs1.vertexLit, "lod.shader.farthest-stays-lit");
            const auto fs2 = world.FarShadingAt(0, 2, shaderLodMat);
            Check(fs2.isDefault(), "lod.shader.oob");
            const auto fsBad = world.FarShadingAt(0, 1, UINT32_MAX);
            Check(fsBad.isDefault(), "lod.shader.badmat");
        }
        Check(world.LodChainLength(0) == 2, "lod.shader.chainlen");
        // The farthest level stays on lit: default quality = default
        // shading, and a non-default quality resolves specialized (and
        // back). allowFarVertexLit is dead — it never demotes.
        if (tour::Material* m = world.GetMaterial(shaderLodMat)) {
            m->shaderLod.allowFarVertexLit = false;
            const auto fsOpt = world.FarShadingAt(0, 1, shaderLodMat);
            Check(fsOpt.isDefault() && !fsOpt.vertexLit, "lod.shader.optout");
            m->shaderLod.farQuality.specular = false;
            const auto fsSpec = world.FarShadingAt(0, 1, shaderLodMat);
            Check(!fsSpec.isDefault() && !fsSpec.vertexLit && !fsSpec.quality.specular &&
                      fsSpec.quality.normalMap,
                  "lod.shader.specquality");
            m->shaderLod.farQuality.specular = true;
            m->shaderLod.allowFarVertexLit = true;
            const auto fsBack = world.FarShadingAt(0, 1, shaderLodMat);
            Check(fsBack.isDefault() && !fsBack.vertexLit, "lod.shader.optin-stays-lit");
        } else {
            Check(false, "lod.shader.matfetch");
        }

        // ---- Decision cache cadence ------------------------------------
        // Node n1 sits at the origin scaled 3x; drive the eye instead of
        // the node: far eye (5000m) -> LOD1 in budget, near eye (100m)
        // -> LOD0 (err 1.5 projects ~19.5px).
        ::tour::NodeId rn = 0;
        for (const ::tour::MeshRow& row : world.m_hierarchy.tables.meshes)
            rn = row.node; // the single renderable node
        ::tour::LodFrameInputs in{};
        in.viewportHeight = h;
        in.fovY = fov;
        in.pixelBudget = 1.0f;
        // Full rate (DEFAULT): every node recomputes every frame.
        in.frameId = 1;
        in.eye = glm::vec3(0.0f, 5000.0f, 0.0f);
        Check(world.LodIndexForNode(rn, 0, in) == 1, "lod.fullrate.bootstrap");
        in.frameId = 2;
        in.eye = glm::vec3(0.0f, 100.0f, 0.0f);
        Check(world.LodIndexForNode(rn, 0, in) == 0, "lod.fullrate.refresh");
        // Frame 3 recomputes too (the halfrate mode below serves the
        // stale LOD0 here): the far eye wins immediately.
        in.frameId = 3;
        in.eye = glm::vec3(0.0f, 5000.0f, 0.0f);
        Check(world.LodIndexForNode(rn, 0, in) == 1, "lod.fullrate.everyframe");
        // Same frame, different eye: the stamped decision is served to
        // every consumer (filter/prepass/main consistency within a frame).
        in.eye = glm::vec3(0.0f, 100.0f, 0.0f);
        Check(world.LodIndexForNode(rn, 0, in) == 1, "lod.fullrate.sameframe");
        // Invalidate forces a recompute on the very next call.
        world.InvalidateLodCache();
        in.frameId = 4;
        in.eye = glm::vec3(0.0f, 100.0f, 0.0f);
        Check(world.LodIndexForNode(rn, 0, in) == 0, "lod.fullrate.invalidate");
        // Halfrate opt-out (SetLodFullRate(false), the pre-fullrate
        // behavior): parity split serves 1-frame-stale decisions on
        // off-parity frames. Same eye swings as above — far/near errors
        // (0.39px / 19.5px) sit far outside the hysteresis band, so the
        // band never changes these outcomes.
        world.SetLodFullRate(false);
        world.InvalidateLodCache();
        // The halfrate parity split is PER-NODE: node n recomputes on
        // ticks where (tick & 1) == (n & 1). The merged id's PARITY
        // depends on the world layout (the single-cluster identity copy
        // keeps source ids, the legacy multi-cluster shift moves them
        // +1), so the cadence checks drive rn's OWN parity instead of
        // assuming an even merged id.
        const bool rnOdd = (rn & 1u) != 0u;
        // Frame 1 (tick 1): rn not due yet on its off-parity tick, but
        // the empty-cache bootstrap computes anyway - far inputs select
        // LOD1. (On rn's own parity tick the recompute is immediate -
        // same outcome.)
        in.frameId = 1;
        in.eye = glm::vec3(0.0f, 5000.0f, 0.0f);
        Check(world.LodIndexForNode(rn, 0, in) == 1, "lod.halfrate.bootstrap");
        // Frame 2 (tick 2): rn due only when even - near inputs
        // recompute to LOD0 then; odd rn serves the stale LOD1 (this is
        // the halfrate serving 1-frame-stale decisions).
        in.frameId = 2;
        in.eye = glm::vec3(0.0f, 100.0f, 0.0f);
        Check(world.LodIndexForNode(rn, 0, in) == (rnOdd ? 1 : 0), "lod.halfrate.refresh");
        // Frame 3 (tick 3): the mirrored tick - even rn serves its
        // cached LOD0 (the staleness pin), odd rn recomputes on its due
        // tick with the far inputs and lands on LOD1.
        in.frameId = 3;
        in.eye = glm::vec3(0.0f, 5000.0f, 0.0f);
        Check(world.LodIndexForNode(rn, 0, in) == (rnOdd ? 1 : 0), "lod.halfrate.stale");
        // Frame 4 (tick 4): far inputs win for both parities - even rn
        // recomputes (due) to LOD1, odd rn serves its tick-3 LOD1.
        in.frameId = 4;
        Check(world.LodIndexForNode(rn, 0, in) == 1, "lod.halfrate.nextrefresh");
        // Same frame, different eye: the stamped decision is served to
        // every consumer (filter/prepass/main consistency within a frame).
        in.eye = glm::vec3(0.0f, 100.0f, 0.0f);
        Check(world.LodIndexForNode(rn, 0, in) == 1, "lod.halfrate.sameframe");
        // Invalidate forces a recompute on the very next call (the
        // cleared stamps bootstrap regardless of parity).
        world.InvalidateLodCache();
        in.frameId = 5;
        in.eye = glm::vec3(0.0f, 100.0f, 0.0f);
        Check(world.LodIndexForNode(rn, 0, in) == 0, "lod.halfrate.invalidate");
        world.SetLodFullRate(true);

        // Closest-approach distance (Sponza regression): node n1 sits at
        // the origin scaled 3x over a 2x2 quad, so the LOD0 world sphere
        // is center (3,3,0) radius ~4.24 — not the node origin.
        {
            const float d = world.LodDistanceForNode(rn, 0, glm::vec3(0.0f, 100.0f, 0.0f));
            Check(d > 90.0f && d < 100.0f, "lod.dist.sphere");
            Check(world.LodDistanceForNode(rn, 0, glm::vec3(3.0f, 3.0f, 0.0f)) == 0.0f,
                  "lod.dist.inside");
            // Unknown mesh falls back to the origin distance (100m).
            Check(world.LodDistanceForNode(rn, 999, glm::vec3(0.0f, 100.0f, 0.0f)) == 100.0f,
                  "lod.dist.fallback");
        }

        // Uncooked chains (LOD0 alone, no "/lodN" siblings) never downgrade
        // shading: level 0 is the only level and stays full-lit. A fresh
        // resolve must also re-stamp the cooked chain's farthest level.
        // (::tour::World mesh indices follow unordered_map iteration order after
        // the re-resolve, so look the two meshes up by URI.)
        {
            ::tour::WorldPage& c = *world.pages.front();
            const auto h2 = c.UploadMesh(q);
            const std::string uri2 = "models/q.gltf#mesh.5/prim.0";
            c.RegisterMeshUri(uri2, h2);
            const int n2 = addNode(c.m_hierarchy, 0, 2);
            SetMesh(c.m_hierarchy, uint32_t(n2), h2.index());
            ::tour::markAsChanged(c.m_hierarchy, 0);
            ::tour::recalculateGlobalTransforms(c.m_hierarchy);
            world.ResolveAndFixup_pages();
            Check(world.meshLocations.size() == 2, "lod.shader.meshes2");
            uint32_t cookedMesh = UINT32_MAX, uncookedMesh = UINT32_MAX;
            for (uint32_t i = 0; i < (uint32_t)world.meshLocations.size(); ++i) {
                const auto& loc = world.meshLocations[i];
                const std::string u(loc.cluster->GetMeshUri(loc.handle).Str());
                if (u == uri2)
                    uncookedMesh = i;
                else if (u == uri)
                    cookedMesh = i;
            }
            Check(uncookedMesh != UINT32_MAX && cookedMesh != UINT32_MAX, "lod.shader.uris");
            uint32_t shaderLodMat2 = UINT32_MAX;
            for (uint32_t i = 0; i < (uint32_t)world.materialLocations.size(); ++i) {
                const auto& loc = world.materialLocations[i];
                if (loc.cluster == world.pages.front().get() && loc.handle == shaderLodMatH)
                    shaderLodMat2 = i;
            }
            Check(shaderLodMat2 != UINT32_MAX, "lod.shader.matwired2");
            Check(world.LodChainLength(uncookedMesh) == 1, "lod.shader.uncooked.len");
            Check(world.FarShadingAt(uncookedMesh, 0, shaderLodMat2).isDefault(),
                  "lod.shader.uncooked.lit");
            Check(world.FarShadingAt(uncookedMesh, 3, shaderLodMat2).isDefault(),
                  "lod.shader.uncooked.oob");
            {
                const auto fsRe = world.FarShadingAt(cookedMesh, 1, shaderLodMat2);
                // allowFarVertexLit is dead: the re-stamped farthest level
                // stays full-lit instead of demoting to vertex-lit.
                Check(fsRe.isDefault() && !fsRe.vertexLit, "lod.shader.restamp-stays-lit");
            }
        }
    }
}

void TestLodLightmapAudit() {
    using namespace smvk;
    std::vector<uint32_t> chartOf;
    auto grid = MakeTwoChartGrid(chartOf);

    // Chart-aware chain: one level from the two-chart grid.
    MeshOptConfig cfg;
    cfg.generateLods = true;
    cfg.lodRatios = {0.5f};
    cfg.lodTargetError = 0.1f;
    cfg.lodMinTriangles = 2;
    cfg.lodMinReduction = 0.1f;
    std::vector<CookedLod> chain;
    Check(BuildLodChainForUpload(grid, cfg, chain, false, chartOf.data()), "lmlod.chain.ok");
    Check(chain.size() == 1, "lmlod.chain.kept");
    // Identity chart transforms (chart-local == atlas) for the audit:
    // one entry per chart of the grid.
    const std::vector<glm::vec4> gridXforms = {{1.0f, 1.0f, 0.0f, 0.0f}, {1.0f, 1.0f, 0.0f, 0.0f}};
    if (!chain.empty()) {
        // Affine-in-position chart uvs within one chart: the simplified
        // triangles reuse LOD0's parameterization exactly, so the
        // projection audit reports ~0 texel drift and no cross-chart
        // triangle can exist (chart attributes blocked the seam twins).
        Check(chain[0].triCount < 8, "lmlod.chain.reduced");
        LodLightmapAuditReport rep;
        Check(AuditLodLightmap(grid,
                               chain[0].upload,
                               glm::mat4(1.0f),
                               gridXforms,
                               512,
                               512,
                               8.0f,
                               0.5f,
                               1024,
                               rep),
              "lmlod.audit.ran");
        Check(rep.samples > 0, "lmlod.audit.samples");
        Check(rep.unresolved == 0, "lmlod.audit.resolved");
        Check(rep.crossChartTris == 0, "lmlod.audit.nocross");
        Check(rep.maxTexels < 1.0f, "lmlod.audit.affine");
    }

    // Wrong parameterization: same geometry, v-flipped chart uvs — the
    // audit must see large texel drift (this is the regression detector
    // for "siblings with garbage chart uvs").
    {
        auto bad = grid;
        for (auto& v : bad.vertices)
            v.texCoord2.y = 0.95f - v.texCoord2.y;
        LodLightmapAuditReport rep;
        Check(AuditLodLightmap(
                  grid, bad, glm::mat4(1.0f), gridXforms, 512, 512, 8.0f, 0.5f, 1024, rep),
              "lmlod.audit.bad.ran");
        Check(rep.samples > 0 && rep.maxTexels > 100.0f, "lmlod.audit.detects.drift");
    }

    // Cross-chart triangle: one quad mixing both charts (the
    // catastrophic atlas-smear shape) — counted on every triangle, no
    // projection needed (chart-id mismatch flags it).
    {
        tour::MeshData mix;
        mix.vertices = {grid.vertices[0],
                        grid.vertices[9],
                        grid.vertices[11],
                        grid.vertices[2]}; // c0,c1,c1,c0 corners
        mix.indices = {0, 1, 2, 0, 2, 3};
        mix.aabbMin = {0.0f, 0.0f, 0.0f};
        mix.aabbMax = {2.0f, 2.0f, 0.0f};
        mix.surfaces.push_back({0, 6, 0});
        LodLightmapAuditReport rep;
        Check(AuditLodLightmap(
                  grid, mix, glm::mat4(1.0f), gridXforms, 512, 512, 8.0f, 0.5f, 1024, rep),
              "lmlod.audit.mix.ran");
        Check(rep.crossChartTris == 2, "lmlod.audit.crosschart");
    }
}

void TestCookLodSiblingsLightmap() {
    using namespace smvk;
    auto cluster = std::make_unique<::tour::WorldPage>(nullptr);
    cluster->SetOfflineMode(true);
    std::vector<uint32_t> chartOf;
    auto grid = MakeTwoChartGrid(chartOf);
    const auto mh = cluster->UploadMesh(grid);
    const std::string uri = "models/lm.gltf#mesh.0/prim.0";
    cluster->RegisterMeshUri(uri, mh);
    {
        LodInfo lod0;
        lod0.groupId = 5;
        lod0.triCount = 8;
        cluster->RegisterMeshLod(uri, lod0);
    }
    // Fake a stamped bake: lobe count + chart transforms on the mesh.
    cluster->staticMeshes.get(mh)->lmChunk = 9;
    cluster->staticMeshes.get(mh)->lmChartXforms = {{1.0f, 1.0f, 0.0f, 0.0f},
                                                    {1.0f, 1.0f, 0.0f, 0.0f}};
    // Node + opaque material (Blend/MASK would divert to the coverage
    // path, which is never lightmapped).
    ::tour::MaterialCreateInfo ci{};
    const auto matH = cluster->CreateMaterial(ci);
    const int root = addNode(cluster->m_hierarchy, -1, 0);
    const int n1 = addNode(cluster->m_hierarchy, root, 1);
    SetMesh(cluster->m_hierarchy, uint32_t(n1), mh.index());
    SetMaterial(cluster->m_hierarchy, uint32_t(n1), matH.index());
    ::tour::markAsChanged(cluster->m_hierarchy, root);
    ::tour::recalculateGlobalTransforms(cluster->m_hierarchy);

    std::unordered_map<uint32_t, std::vector<uint32_t>> charts;
    charts.emplace(mh.index(), chartOf);
    MeshOptConfig cfg;
    cfg.generateLods = true;
    cfg.lodRatios = {0.5f};
    cfg.lodTargetError = 0.1f;
    cfg.lodMinTriangles = 2;
    cfg.lodMinReduction = 0.1f;
    MeshletConfig mcfg; // off
    CookLodSiblingsOptions so;
    so.vertexCharts = &charts;
    so.audit = true;
    so.atlasWidth = 512;
    so.atlasHeight = 512;
    so.auditThresholdTexels = 8.0f;
    Check(CookLodSiblings(*cluster, cfg, mcfg, so), "lmlod.cook.ok");

    const std::string uri1 = uri + "/lod1";
    auto sibInfo = cluster->GetMeshLod(uri1);
    Check(sibInfo && sibInfo->lodIndex == 1, "lmlod.sib.lodinfo");
    Check(sibInfo && sibInfo->candidateCount == 2, "lmlod.sib.candidates");
    auto sibH = cluster->FindMeshByUri(uri1);
    Check(sibH && sibH->valid(), "lmlod.sib.handle");
    if (sibH) {
        const ::tour::StaticMesh* sib = cluster->staticMeshes.get(*sibH);
        Check(sib && sib->lmChunk == 9, "lmlod.sib.lmchunk");
        Check(sib && sib->lmChartXforms.size() == 2, "lmlod.sib.xforms");
        const ::tour::MeshData* up = cluster->GetRetainedUpload(*sibH);
        Check(up && !up->indices.empty(), "lmlod.sib.retained");
        bool spansOk = true;
        bool chartsOk = true;
        bool anyUv = false;
        if (up) {
            for (size_t t = 0; t + 2 < up->indices.size() / 3; ++t) {
                const ::tour::MeshVertex& va = up->vertices[up->indices[t * 3 + 0]];
                const ::tour::MeshVertex& vb = up->vertices[up->indices[t * 3 + 1]];
                const ::tour::MeshVertex& vc = up->vertices[up->indices[t * 3 + 2]];
                // Core invariant: no sibling triangle mixes charts.
                if (va.chartId != vb.chartId || va.chartId != vc.chartId) {
                    chartsOk = false;
                    break;
                }
                const glm::vec2& a = va.texCoord2;
                const glm::vec2& b = vb.texCoord2;
                const glm::vec2& c = vc.texCoord2;
                const float span = std::max({std::abs(a.x - b.x) + std::abs(a.y - b.y),
                                             std::abs(a.x - c.x) + std::abs(a.y - c.y),
                                             std::abs(b.x - c.x) + std::abs(b.y - c.y)});
                if (span > kLodCrossChartUvSpan) {
                    spansOk = false;
                    break;
                }
            }
            for (const auto& v : up->vertices) {
                if (v.texCoord2.x != 0.0f || v.texCoord2.y != 0.0f) {
                    anyUv = true;
                    break;
                }
            }
        }
        Check(chartsOk, "lmlod.sib.nochartmix");
        Check(spansOk, "lmlod.sib.nocrosschart");
        Check(anyUv, "lmlod.sib.uv2carried");
    }
    auto baseInfo = cluster->GetMeshLod(uri);
    Check(baseInfo && baseInfo->candidateCount == 2, "lmlod.base.candidates");
    Check(baseInfo && baseInfo->simplifyError == 0.0f, "lmlod.base.zeroerr");
    Check(sibInfo && sibInfo->simplifyError > 0.0f, "lmlod.sib.error");

    // Unlightmapped mesh (no charts entry, no lmChunk): siblings still
    // cook (positions-only path) and carry no lightmap chunk.
    std::vector<uint32_t> chartOf2;
    auto grid2 = MakeTwoChartGrid(chartOf2);
    const auto mh2 = cluster->UploadMesh(grid2);
    const std::string uri2 = "models/lm.gltf#mesh.1/prim.0";
    cluster->RegisterMeshUri(uri2, mh2);
    const int n2 = addNode(cluster->m_hierarchy, root, 1);
    SetMesh(cluster->m_hierarchy, uint32_t(n2), mh2.index());
    SetMaterial(cluster->m_hierarchy, uint32_t(n2), matH.index());
    ::tour::markAsChanged(cluster->m_hierarchy, root);
    ::tour::recalculateGlobalTransforms(cluster->m_hierarchy);
    Check(CookLodSiblings(*cluster, cfg, mcfg, so), "lmlod.cook2.ok");
    auto sib2H = cluster->FindMeshByUri(uri2 + "/lod1");
    Check(sib2H && sib2H->valid(), "lmlod.unlit.sib");
    if (sib2H) {
        const ::tour::StaticMesh* sib2 = cluster->staticMeshes.get(*sib2H);
        Check(sib2 && sib2->lmChunk == 0xFFFFFFFFu, "lmlod.unlit.nolmchunk");
    }
}

void TestLightmapChartTable() {
    using namespace smvk;
    // Scene-wide chart transform table (headless: offline cluster
    // registered with a ::tour::World, no GPU involved). Mesh A carries 2
    // charts, mesh B 1 chart, mesh C is unbaked (contributes nothing).
    auto cluster = std::make_unique<::tour::WorldPage>(nullptr);
    cluster->SetOfflineMode(true);
    std::vector<uint32_t> chartOf;
    auto gridA = MakeTwoChartGrid(chartOf);
    const auto mhA = cluster->UploadMesh(gridA);
    cluster->RegisterMeshUri("models/lm.gltf#mesh.0/prim.0", mhA);
    cluster->staticMeshes.get(mhA)->lmChunk = 9;
    const std::vector<glm::vec4> xformsA = {{0.5f, 0.5f, 0.0f, 0.0f}, {0.5f, 0.5f, 0.5f, 0.0f}};
    cluster->staticMeshes.get(mhA)->lmChartXforms = xformsA;
    auto gridB = MakeQuad();
    const auto mhB = cluster->UploadMesh(gridB);
    cluster->RegisterMeshUri("models/lm.gltf#mesh.1/prim.0", mhB);
    cluster->staticMeshes.get(mhB)->lmChunk = 5;
    const std::vector<glm::vec4> xformsB = {{0.25f, 0.25f, 0.25f, 0.5f}};
    cluster->staticMeshes.get(mhB)->lmChartXforms = xformsB;
    auto gridC = MakeQuad();
    const auto mhC = cluster->UploadMesh(gridC);
    cluster->RegisterMeshUri("models/lm.gltf#mesh.2/prim.0", mhC);
    ::tour::MaterialCreateInfo ci{};
    const auto matH = cluster->CreateMaterial(ci);
    const int root = addNode(cluster->m_hierarchy, -1, 0);
    const int nA = addNode(cluster->m_hierarchy, root, 1);
    const int nB = addNode(cluster->m_hierarchy, root, 1);
    const int nC = addNode(cluster->m_hierarchy, root, 1);
    SetMesh(cluster->m_hierarchy, uint32_t(nA), mhA.index());
    SetMesh(cluster->m_hierarchy, uint32_t(nB), mhB.index());
    SetMesh(cluster->m_hierarchy, uint32_t(nC), mhC.index());
    SetMaterial(cluster->m_hierarchy, uint32_t(nA), matH.index());
    SetMaterial(cluster->m_hierarchy, uint32_t(nB), matH.index());
    SetMaterial(cluster->m_hierarchy, uint32_t(nC), matH.index());
    ::tour::markAsChanged(cluster->m_hierarchy, root);
    ::tour::recalculateGlobalTransforms(cluster->m_hierarchy);

    ::tour::World world;
    world.RegisterPage(std::move(cluster));
    world.ResolveAndFixup_pages();
    Check(world.meshLocations.size() == 3, "lmchart.meshes");
    // ::tour::World mesh indices follow table row order — look them up by pool
    // handle.
    auto worldIndexOf = [&](uint32_t poolIdx) -> uint32_t {
        for (uint32_t i = 0; i < (uint32_t)world.meshLocations.size(); ++i)
            if (world.meshLocations[i].handle.index() == poolIdx)
                return i;
        return 0xFFFFFFFFu;
    };
    const uint32_t wiA = worldIndexOf(mhA.index());
    const uint32_t wiB = worldIndexOf(mhB.index());
    const uint32_t wiC = worldIndexOf(mhC.index());
    Check(wiA != 0xFFFFFFFFu && wiB != 0xFFFFFFFFu && wiC != 0xFFFFFFFFu, "lmchart.lookup");
    if (wiA == 0xFFFFFFFFu || wiB == 0xFFFFFFFFu || wiC == 0xFFFFFFFFu)
        return;
    // Table holds exactly the baked charts (2 + 1), each mesh's entries
    // in chart order at its own base.
    Check(world.lmChartTable.size() == 3, "lmchart.count");
    const uint32_t baseA = world.ChartOffsetFor(wiA, 0);
    const uint32_t baseB = world.ChartOffsetFor(wiB, 0);
    const uint32_t baseC = world.ChartOffsetFor(wiC, 0);
    Check(baseC == 0, "lmchart.unlit.zero");
    Check(baseA + 2 <= 3 && baseB + 1 <= 3, "lmchart.bounds");
    Check(baseA != baseB, "lmchart.distinct");
    bool tableOk = world.lmChartTable.size() == 3;
    for (size_t i = 0; tableOk && i < xformsA.size(); ++i)
        tableOk = tableOk && world.lmChartTable[baseA + i] == xformsA[i];
    for (size_t i = 0; tableOk && i < xformsB.size(); ++i)
        tableOk = tableOk && world.lmChartTable[baseB + i] == xformsB[i];
    Check(tableOk, "lmchart.layout");
    // CPU mirror of the VS unpack (atlasUv = chartUv * xy + zw) lands
    // inside the owning chart's rect for a stamped vertex.
    {
        const ::tour::MeshVertex& v = gridA.vertices[6]; // chart 1 corner
        const glm::vec4& xf = world.lmChartTable[baseA + v.chartId];
        const glm::vec2 atlas = v.texCoord2 * glm::vec2(xf.x, xf.y) + glm::vec2(xf.z, xf.w);
        Check(v.chartId == 1, "lmchart.vert.chart");
        Check(atlas.x >= 0.5f && atlas.x <= 1.0f && atlas.y >= 0.0f && atlas.y <= 0.5f,
              "lmchart.vert.rect");
    }
    // Out-of-range probes resolve 0; a re-resolve bumps the version.
    Check(world.ChartOffsetFor(wiA, 7) == baseA, "lmchart.lod.oob");
    Check(world.ChartOffsetFor(9999, 0) == 0, "lmchart.mesh.oob");
    const uint64_t v0 = world.lmChartVersion;
    world.ResolveAndFixup_pages();
    Check(world.lmChartVersion != v0, "lmchart.version");
    Check(world.ChartOffsetFor(wiA, 0) == baseA, "lmchart.stable");
}

// The scene blob's tail pin, post the static-cull BVH section: the
// section (u32 payloadLen + payload + u64 stateHash - ALWAYS written)
// trails the physics rows, and its size is framing-derived (a populated
// tree for scenes with static mesh rows), so the byte pin ends BEFORE it
// while the section itself is validated exactly: the parsed tree must
// re-serialize byte-identical inside the framing. Returns false with
// diag filled on any mismatch.
bool SceneTailMatchesWithBvhSection(std::span<const uint8_t> p,
                                    const std::vector<uint8_t>& expect,
                                    std::string& diag) {
    ::tour::TransformHierarchy probe;
    std::string nameOut, perr;
    smvk::CookedStaticBvhOut cooked;
    if (!smvk::ParseSceneBlob(p, probe, nameOut, nullptr, perr, nullptr, nullptr, true, &cooked) ||
        !perr.empty() || !cooked.present) {
        diag = "bvh section missing or unparsable: " + perr;
        return false;
    }
    std::vector<uint8_t> bvhBytes;
    if (!::tour::SerializeBvh(cooked.tree, bvhBytes)) {
        diag = "bvh re-serialize failed";
        return false;
    }
    // The section tail (post the #270 light-linking rework): payload +
    // bakedNodeCount + stateHash + the dense receiver-mask block
    // (u32 maskCount + maskCount masks). maskCount == the parsed scene's
    // node count by the reader's framing check.
    const size_t bvhTotal = 4 + bvhBytes.size() + 12 + 4 + size_t(probe.hierarchy.size()) * 4;
    if (p.size() < bvhTotal + expect.size()) {
        diag = "payload shorter than the pinned tail + bvh section";
        return false;
    }
    const size_t at = p.size() - expect.size() - bvhTotal;
    for (size_t i = 0; i < expect.size(); ++i)
        if (p[at + i] != expect[i]) {
            diag = "pinned section bytes differ at " + std::to_string(i);
            return false;
        }
    const size_t sec = p.size() - bvhTotal;
    for (size_t i = 0; i < 4; ++i)
        if (p[sec + i] != uint8_t((bvhBytes.size() >> (8 * i)) & 0xFF)) {
            diag = "bvh framing length mismatch";
            return false;
        }
    for (size_t i = 0; i < bvhBytes.size(); ++i)
        if (p[sec + 4 + i] != bvhBytes[i]) {
            diag = "bvh payload differs from the re-serialized tree";
            return false;
        }
    return true;
}

void TestClusterSerializeCook() {
    using namespace smvk;
    // GPU-free offline cluster: CPU geometry + minted texture ids only.
    auto cluster = std::make_unique<::tour::WorldPage>(nullptr);
    cluster->SetOfflineMode(true);
    Check(cluster->IsOfflineMode(), "offline.mode.on");

    // Mesh (cook path retains uploads for serialization).
    auto quad = MakeQuad();
    const ::tour::WorldPageStaticMeshHandle mh = cluster->UploadMesh(quad);
    Check(mh.valid(), "cook.mesh.handle");
    Check(cluster->GetRetainedUpload(mh) != nullptr, "cook.mesh.retained");
    Check(cluster->GetRetainedUpload(mh)->vertices.size() == 4, "cook.mesh.retained.verts");
    const std::string meshUri = "models/q.gltf#mesh.0/prim.0";
    Check(cluster->RegisterMeshUri(meshUri, mh), "cook.mesh.uri");
    {
        LodInfo lod;
        lod.triCount = 2;
        cluster->RegisterMeshLod(meshUri, lod);
    }

    // Texture: minted handle (no RHI pool), validated payload stashed.
    const TextureHandle th = TextureHandle::Mint(cluster->AllocOfflineTextureId());
    const std::string texUri = "textures/fake.ktx2";
    Check(th.valid() && th.index() == 0, "cook.tex.mint");
    Check(cluster->RegisterTextureUri(texUri, th), "cook.tex.uri");
    cluster->RegisterTextureSampler(texUri, TextureSamplerDesc{9729, 9987, 10497, 10497});
    // Minimal fake KTX2 payload (magic + pad) — serializer embeds verbatim.
    std::vector<uint8_t> fakeKtx = {
        0xAB, 0x4B, 0x54, 0x58, 0x20, 0x32, 0x30, 0xBB, 0x0D, 0x0A, 0x1A, 0x0A, 1, 2, 3, 4};
    cluster->SetTextureSource(texUri, fakeKtx);
    Check(cluster->GetTextureSource(texUri) != nullptr, "cook.tex.src");

    // ::tour::Material referencing the minted texture slot.
    ::tour::MaterialCreateInfo ci{};
    ci.baseColorTexture = th;
    ci.metallicFactor = 0.25f;
    ci.roughnessFactor = 0.75f;
    ci.shadingModel = ::tour::ShadingModel::Masked;
    ci.alphaMode = ::tour::AlphaMode::Mask;
    ci.alphaCutoff = 0.33f;
    ci.doubleSided = true;
    const ::tour::WorldPageMaterialHandle math = cluster->CreateMaterial(ci);
    Check(math.valid(), "cook.mat.handle");
    Check(cluster->RegisterMaterialUri("models/q.gltf#mat.0", math), "cook.mat.uri");
    Check(cluster->FindMaterialByUri("models/q.gltf#mat.0") == math, "cook.mat.find");
    {
        const ::tour::Material* m = cluster->materials.get(math);
        Check(m && m->values.textures[0] == 0 && m->doubleSided &&
                  m->alphaMode == ::tour::AlphaMode::Mask,
              "cook.mat.values");
    }

    // Scene: root + one renderable node.
    const int root = addNode(cluster->m_hierarchy, -1, 0);
    const int child = addNode(cluster->m_hierarchy, root, 1);
    SetMesh(cluster->m_hierarchy, uint32_t(child), mh.index());
    SetMaterial(cluster->m_hierarchy, uint32_t(child), math.index());
    ::tour::setNodeName(cluster->m_hierarchy, child, "QuadNode");
    // Explicit animation references (the scene blob's trailing v16
    // section — the self-contained anim pipeline): the cooked asset
    // records its .tourAnim clip paths; the tail-layout assertions below
    // pin the wire format (the section is the LAST thing in the blob).
    cluster->m_hierarchy.animClipRefs = {
        "demo/knight.anim0_rig.anim",
        "demo/knight.anim1_walk.anim",
    };
    // A cooked static mark alongside (the trailing v2 section): authored
    // marks serialize verbatim for the runtime to honor.
    ::tour::MarkSubtreeStatic(cluster->m_hierarchy, root);

    // Cooked punctual light carrying the static flag (bake source —
    // lightmap/probe harvest + runtime forward+ exclusion; see
    // ::tour::SceneLight::kSceneLightFlag_Static). Links from its own node like
    // the glTF importer's group nodes.
    ::tour::SceneLight lightDef;
    lightDef.type = ::tour::SceneLight::Type::Spot;
    lightDef.color = glm::vec3(1.0f, 0.5f, 0.25f);
    lightDef.intensity = 64.0f;
    lightDef.range = 12.0f;
    lightDef.innerConeAngle = glm::radians(15.0f);
    lightDef.outerConeAngle = glm::radians(30.0f);
    lightDef.flags = ::tour::SceneLight::kSceneLightFlag_Static;
    lightDef.name = "STATIC_LampA";
    const ::tour::WorldPageLightHandle lh = cluster->CreateLight(lightDef);
    Check(lh.valid(), "cook.light.handle");
    Check(cluster->RegisterLightUri("models/q.gltf#light.0", lh), "cook.light.uri");
    const int lightNode = addNode(cluster->m_hierarchy, root, 1);
    SetLight(cluster->m_hierarchy, ::tour::NodeId(lightNode), lh.index());
    ::tour::setNodeName(cluster->m_hierarchy, lightNode, "LampNode");

    tour::SceneCamera shot;
    shot.name = "Portrait";
    shot.lens.enabled = true;
    shot.lens.focalLengthMm = 85;
    shot.lens.aperture = 1.4f;
    shot.lens.focusDistance = 2;
    const auto camera = cluster->CreateCamera(shot);
    Check(camera.valid() && cluster->RegisterCameraUri("q#camera", camera), "cook.camera.create");
    SetCamera(cluster->m_hierarchy, tour::NodeId(root), camera.index());

    ::tour::PakWriter writer;
    WorldPageSerializeStats stats;
    std::string err;
    Check(SerializeCluster(*cluster, writer, &stats, &err), "cook.serialize.ok");
    if (!err.empty())
        std::cout << "  serialize err: " << err << "\n";
    Check(stats.meshes == 1 && stats.materials == 1 && stats.textures == 1 && stats.nodes == 3,
          "cook.serialize.stats");
    Check(stats.lights == 1, "cook.serialize.stats.lights");

    std::vector<uint8_t> img = writer.Finalize();
    std::string openErr;
    auto reader = ::tour::PakReader::Open(std::span<const uint8_t>(img), openErr);
    Check(reader.has_value(), "cook.pak.open");
    if (!reader)
        return;
    Check(reader->BlobsOfKind(::tour::PakAssetKind::Mesh).size() == 1, "cook.pak.mesh1");
    Check(reader->BlobsOfKind(::tour::PakAssetKind::Material).size() == 1, "cook.pak.mat1");
    Check(reader->BlobsOfKind(::tour::PakAssetKind::Texture).size() == 1, "cook.pak.tex1");
    Check(reader->BlobsOfKind(::tour::PakAssetKind::Scene).size() == 1, "cook.pak.scene1");
    // SMP8: the cook emits the MESH PLAN (the family -> member join)
    // alongside the mesh blobs — the runtime join reads it, never a
    // TOC string scan. A static scene also carries the per-scene
    // leaf-bake Plan (gpu_scene_leaf_bake.h), so the kind holds >= 1 blob;
    // the MeshPlanFamily check below verifies the mesh plan specifically.
    Check(reader->BlobsOfKind(::tour::PakAssetKind::Plan).size() >= 1, "cook.pak.plan1");
    {
        std::vector<::tour::PakMeshPlanMember> planMembers;
        std::string planErr;
        Check(reader->MeshPlanFamily("models/q.gltf", planMembers, planErr) &&
                  planMembers.size() == 1 &&
                  planMembers[0].tocPath == "models/q.gltf#mesh.0/prim.0" &&
                  planMembers[0].lodIndex == 0,
              "cook.pak.plan-family");
        // A family the plan does not carry refuses loudly (a version
        // skew - recook, never a silent empty join).
        std::vector<::tour::PakMeshPlanMember> none;
        std::string noneErr;
        Check(!reader->MeshPlanFamily("models/ghost.geometry", none, noneErr) &&
                  noneErr.find("recook") != std::string::npos,
              "cook.pak.plan-unknown-refused");
    }

    // Scene blob's trailing v16 ANIMATION-REFS section (the last thing
    // the writer emits): u32 count + PutStr per ref. The blob tail must
    // be exactly those bytes — the reader (ParseSceneBlob's mirror parse)
    // consumes them and the trailing-bytes check demands an exact end.
    {
        const auto sceneBlobs = reader->BlobsOfKind(::tour::PakAssetKind::Scene);
        if (sceneBlobs.size() == 1) {
            const std::span<const uint8_t> p = reader->Payload(*sceneBlobs[0]);
            // Expected tail: u32(2) + u32(len)+"a" + u32(len)+"b".
            std::vector<uint8_t> expect;
            auto putU32 = [&](uint32_t v) {
                for (int i = 0; i < 4; ++i)
                    expect.push_back(uint8_t((v >> (8 * i)) & 0xFF));
            };
            putU32(2);
            putU32(uint32_t(cluster->m_hierarchy.animClipRefs[0].size()));
            expect.insert(expect.end(),
                          cluster->m_hierarchy.animClipRefs[0].begin(),
                          cluster->m_hierarchy.animClipRefs[0].end());
            putU32(uint32_t(cluster->m_hierarchy.animClipRefs[1].size()));
            expect.insert(expect.end(),
                          cluster->m_hierarchy.animClipRefs[1].begin(),
                          cluster->m_hierarchy.animClipRefs[1].end());
            // The v17 per-node volumetric-shadow caster section trails
            // the anim refs (u32 nodeCount + nodeCount flag bytes; this
            // scene never marks a caster, so the writer emits the
            // all-zero fallback). The tail pin USED to end at the anim
            // refs - v16's "last section" contract - and has failed
            // every FRESH build since v17 appended the caster bytes
            // (811b461f): unnoticed locally because the stale
            // AssetTests.exe kept passing (the targeted ::tour::App-only
            // rebuilds never relinked it), loud in CI where every build
            // is fresh.
            putU32(uint32_t(cluster->m_hierarchy.hierarchy.size()));
            expect.insert(expect.end(), cluster->m_hierarchy.hierarchy.size(), uint8_t(0));
            // The v18 audio-source section trails the caster bytes
            // (u32 rowCount — this scene carries no audio sources, so
            // the writer emits the zero-row form; see the dedicated
            // TestAudioSceneSection for the populated encoding).
            putU32(0);
            // The v19 schema-association section trails the audio
            // sources (u32 rowCount — this scene carries no schema
            // associations, so the writer emits the uniform zero-row
            // form).
            putU32(0);
            // The v20 audio-room section trails the schema
            // associations (u32 rowCount — this scene carries no audio
            // rooms, so the writer emits the uniform zero-row form;
            // see TestAudioRoomSection for the populated encoding).
            putU32(0);
            // The v21 trigger section trails the audio rooms (u32
            // rowCount — no triggers in this scene, uniform zero-row
            // form; see TestTriggerVolume in test_trigger_volume.cpp
            // for the populated encoding).
            putU32(0);
            // The v22 physics-body section trails the triggers (u32
            // rowCount — no authored bodies in this scene, uniform
            // zero-row form).
            putU32(0);
            // The static-cull BVH section trails the physics rows (always
            // written; validated through SceneTailMatchesWithBvhSection —
            // this scene has one static mesh row, so the section carries a
            // populated tree).
            std::string tailDiag;
            Check(SceneTailMatchesWithBvhSection(p, expect, tailDiag),
                  "cook.pak.scene.animrefs-tail");
            if (!tailDiag.empty())
                std::cout << "  DIAG: " << tailDiag << "\n";
            // (The authored static mark's serialization is covered by the
            // real-pak stamptest flow — the pak cooker stamps + the ::tour::App
            // honors the marks; the manual light-blob parse above pins
            // the section pattern style.)
        }
    }

    {
        const auto* entry = reader->Find(tour::PakAssetKind::Camera, "q#camera");
        Check(entry != nullptr, "cook.camera.blob");
        if (entry) {
            const auto payload = reader->Payload(*entry);
            // URI, projection tag, 4 standard floats, name, 7 lens floats.
            const size_t tag = 4 + std::strlen("q#camera");
            const size_t start = tag + 4 + 16 + 4 + shot.name.size();
            float values[7]{};
            const bool exact = payload.size() == start + sizeof(values);
            if (exact)
                std::memcpy(values, payload.data() + start, sizeof(values));
            Check(exact && payload[tag] == 2 && values[0] == 85 && values[1] == 24 &&
                      values[2] == 1.4f && values[3] == 2 && values[4] == 60 && values[5] == 100 &&
                      values[6] == 0,
                  "cook.camera.physical-fields-and-size");
        }
    }

    // Light blob round-trip: definition fields + the trailing flags
    // section (kSceneLightFlag_Static) the bake harvest reads back.
    {
        const auto lightBlobs = reader->BlobsOfKind(::tour::PakAssetKind::Light);
        Check(lightBlobs.size() == 1, "cook.pak.light1");
        if (lightBlobs.size() == 1) {
            const std::span<const uint8_t> p = reader->Payload(*lightBlobs[0]);
            size_t off = 0;
            bool ok = p.size() >= 4;
            auto u32 = [&]() {
                uint32_t v = 0;
                if (off + 4 <= p.size())
                    memcpy(&v, p.data() + off, 4);
                else
                    ok = false;
                off += 4;
                return v;
            };
            auto f32 = [&]() {
                float v = 0.0f;
                if (off + 4 <= p.size())
                    memcpy(&v, p.data() + off, 4);
                else
                    ok = false;
                off += 4;
                return v;
            };
            auto str = [&]() {
                const uint32_t n = u32();
                std::string s;
                if (ok && off + n <= p.size()) {
                    s.assign(reinterpret_cast<const char*>(p.data() + off), n);
                    off += n;
                } else {
                    ok = false;
                }
                return s;
            };
            const std::string uri = str();
            const uint32_t type = u32();
            const float cr = f32(), cg = f32(), cb = f32();
            const float intensity = f32();
            const float range = f32();
            const float inner = f32();
            const float outer = f32();
            const std::string name = str();
            const uint32_t flags = u32();
            Check(ok, "cook.pak.light.parse");
            Check(uri == "models/q.gltf#light.0", "cook.pak.light.uri");
            Check(type == 2 /* Spot */, "cook.pak.light.type");
            Check(std::abs(cr - 1.0f) < 1e-6f && std::abs(cg - 0.5f) < 1e-6f &&
                      std::abs(cb - 0.25f) < 1e-6f,
                  "cook.pak.light.color");
            Check(std::abs(intensity - 64.0f) < 1e-6f && std::abs(range - 12.0f) < 1e-6f,
                  "cook.pak.light.ir");
            Check(std::abs(inner - glm::radians(15.0f)) < 1e-6f &&
                      std::abs(outer - glm::radians(30.0f)) < 1e-6f,
                  "cook.pak.light.cones");
            Check(name == "STATIC_LampA", "cook.pak.light.name");
            Check(flags == ::tour::SceneLight::kSceneLightFlag_Static,
                  "cook.pak.light.flags.static");
            // v6 gobo/function section (the test light carries no cookie:
            // empty URI + the function defaults).
            const std::string cookie = str();
            const uint32_t fn = u32();
            const float fnSpeed = f32();
            const float fnScale = f32();
            Check(ok, "cook.pak.light.gobo.parse");
            Check(cookie.empty() && fn == 0 && std::abs(fnSpeed - 1.0f) < 1e-6f &&
                      std::abs(fnScale - 0.5f) < 1e-6f,
                  "cook.pak.light.gobo.defaults");
            // v7 light-linking section (#270): the 32-bit EMIT channel
            // mask trails the function block. This test light never sets
            // it - the default is all channels.
            const uint32_t layerMask = u32();
            Check(ok && layerMask == 0xffffffffu, "cook.pak.light.layermask.default");
            Check(off == p.size(), "cook.pak.light.exactend");
        }
    }

    // Texture payload round-trip (bytes + sampler).
    const ::tour::PakTocEntry* tex = reader->Find(::tour::PakAssetKind::Texture, texUri);
    Check(tex != nullptr, "cook.pak.tex.find");
    if (tex) {
        ::tour::PakTexturePayload p;
        Check(::tour::ParseTexturePayload(reader->Payload(*tex), p), "cook.pak.tex.parse");
        Check(p.uri == texUri && p.magFilter == 9729 && p.minFilter == 9987 && p.wrapS == 10497 &&
                  p.wrapT == 10497,
              "cook.pak.tex.sampler");
        Check(p.ktxBytes.size() == fakeKtx.size() &&
                  memcmp(p.ktxBytes.data(), fakeKtx.data(), fakeKtx.size()) == 0,
              "cook.pak.tex.bytes");
    }

    // Mesh blob carries the v5 fast-load payload: packed-SoA streams (the
    // exact GPU heap layout) addressed by recorded blob-relative offsets.
    // Chart data rides the SEPARATE lightmap stream (the uncharted quad is
    // lmOff = 0 here).
    const auto meshes = reader->BlobsOfKind(::tour::PakAssetKind::Mesh);
    Check(!meshes.empty(), "cook.pak.mesh.find");
    if (!meshes.empty()) {
        const std::span<const uint8_t> pay = reader->Payload(*meshes[0]);
        // Header: uri len+bytes, counts(3), surfaces(0 entries), aabb(24),
        // sphere, topology, lod(8 fields incl. shadowOnly), lmChunk,
        // lmXformCount(0 here).
        const size_t header = 4 + meshUri.size() + 12 + 24 + 4 + 4 + 32 + 8;
        Check(pay.size() > header + 36, "cook.pak.mesh.v4.section");
        uint32_t marker = 0;
        memcpy(&marker, pay.data() + header, 4);
        Check(marker == 2u, "cook.pak.mesh.v4.marker");
        uint64_t posOff = 0, shadeOff = 0, lmOff = 0, idxOff = 0;
        memcpy(&posOff, pay.data() + header + 4, 8);
        memcpy(&shadeOff, pay.data() + header + 12, 8);
        memcpy(&lmOff, pay.data() + header + 20, 8);
        memcpy(&idxOff, pay.data() + header + 28, 8);
        const size_t posBytes = 4 * sizeof(::tour::PackedVertexPosition);
        const size_t shadeBytes = 4 * sizeof(::tour::PackedVertexShading);
        const size_t idxBytes = 6 * sizeof(uint32_t);
        // Stream starts: marker section end aligned up to 16, then the
        // streams back-to-back (the uncharted quad skips the lightmap
        // stream entirely), then the meshlet trailer (count 0).
        Check(posOff == ((header + 36 + 15) & ~size_t(15)), "cook.pak.mesh.v4.posoff");
        Check(lmOff == 0 && shadeOff == posOff + posBytes && idxOff == shadeOff + shadeBytes,
              "cook.pak.mesh.v4.streamoffs");
        Check(posOff + posBytes + shadeBytes + idxBytes + 16 + 4 == pay.size(),
              "cook.pak.mesh.v4.exactend");
        // The trailing skin-stream section (the Northlight data path):
        // the meshlet trailer (16 bytes at count 0: meshlet count +
        // vertex count + triangle count + maxLocalVertex, the SMP9 layout)
        // + the skin count (4 bytes, count 0 here - the quad is static).
        // A present skin section must end the blob exactly (see the loader).
        // Stream content: the shared pack helper's output for the quad's
        // vertices + the raw index buffer.
        bool streamsOk = true;
        for (uint32_t v = 0; v < 4; ++v) {
            ::tour::PackedVertexPosition pos{};
            ::tour::PackedVertexShading shade{};
            ::tour::PackedVertexLightmap lm{};
            ::tour::PackMeshVertex(quad.vertices[v], pos, shade, lm);
            streamsOk = streamsOk &&
                        memcmp(pay.data() + posOff + v * sizeof(::tour::PackedVertexPosition),
                               &pos,
                               sizeof(::tour::PackedVertexPosition)) == 0 &&
                        memcmp(pay.data() + shadeOff + v * sizeof(::tour::PackedVertexShading),
                               &shade,
                               sizeof(::tour::PackedVertexShading)) == 0;
        }
        for (uint32_t i = 0; i < 6; ++i) {
            uint32_t idx = 0;
            memcpy(&idx, pay.data() + idxOff + i * 4, 4);
            streamsOk = streamsOk && idx == quad.indices[i];
        }
        Check(streamsOk, "cook.pak.mesh.v4.streams");
    }
}

void TestStaticSubtrees() {
    ::tour::TransformHierarchy scene;
    const int root = addNode(scene, -1, 0);
    const int a = addNode(scene, root, 1);
    const int b = addNode(scene, a, 2);
    const int c = addNode(scene, root, 1);
    Check(!::tour::IsStaticNode(scene, a), "static.init.dynamic");
    ::tour::MarkSubtreeStatic(scene, a);
    Check(::tour::IsStaticSubtreeRoot(scene, a), "static.root");
    Check(::tour::IsStaticNode(scene, a) && ::tour::IsStaticNode(scene, b), "static.cache.desc");
    Check(!::tour::IsStaticNode(scene, root) && !::tour::IsStaticNode(scene, c),
          "static.cache.sibling");
    // Dynamic dirty path skips frozen nodes.
    ::tour::markAsChangedDynamic(scene, root);
    bool sawStatic = false;
    for (int l = 0; l < ::tour::MAX_NODE_LEVEL; ++l)
        for (int n : scene.changedAtThisFrame[l])
            if (n == a || n == b)
                sawStatic = true;
    Check(!sawStatic, "static.dirty.skip");
    for (int l = 0; l < ::tour::MAX_NODE_LEVEL; ++l)
        scene.changedAtThisFrame[l].clear();
    // Dynamic recalc leaves baked globals alone.
    scene.globalTransform[b] = glm::mat4(2.0f);
    ::tour::markAsChanged(scene, root);
    Check(::tour::recalculateGlobalTransformsDynamic(scene), "static.recalc.dynamic");
    Check(scene.globalTransform[b] == glm::mat4(2.0f), "static.recalc.baked");
    ::tour::ClearSubtreeStatic(scene, a);
    Check(!::tour::IsStaticNode(scene, a) && !::tour::IsStaticNode(scene, b), "static.clear");
}

void TestMeshlets() {
    smvk::MeshletConfig cfg;
    cfg.enabled = true;
    cfg.maxVertices = 64;
    cfg.maxTriangles = 124;
    auto quad = MakeQuad();
    smvk::CookedMeshlets cooked;
    smvk::MeshletStats st;
    Check(smvk::BuildMeshletsForUpload(quad, cfg, &cooked, &st, nullptr), "meshlet.quad.ok");
    Check(!cooked.empty() && st.meshletCount >= 1, "meshlet.quad.count");
    Check(st.totalTriangles == 2, "meshlet.quad.tris");
    bool windowsOk = true;
    for (const auto& m : cooked.meshlets) {
        if (m.vertexCount == 0 || m.vertexCount > 64 || m.triangleCount == 0 ||
            m.triangleCount > 124 || m.boundRadius <= 0.0f)
            windowsOk = false;
        if ((size_t)m.vertexOffset + m.vertexCount > cooked.vertices.size() ||
            (size_t)m.triangleOffset + (size_t)m.triangleCount * 3 > cooked.triangles.size())
            windowsOk = false;
    }
    Check(windowsOk, "meshlet.quad.windows");
    // Indirect staging expands to the same triangle soup.
    std::vector<uint32_t> idx;
    std::vector<smvk::MeshletDrawCommand> cmds;
    smvk::BuildMeshletIndirectCommands(cooked, idx, cmds);
    Check(cmds.size() == cooked.meshlets.size() && idx.size() == 6, "meshlet.indirect.count");
    // Disabled config fails softly with empty output.
    smvk::MeshletConfig off;
    smvk::CookedMeshlets empty;
    Check(!smvk::BuildMeshletsForUpload(quad, off, &empty, nullptr, nullptr),
          "meshlet.disabled.false");
    Check(empty.empty(), "meshlet.disabled.empty");
    // Degenerate input fails softly.
    tour::MeshData deg;
    Check(!smvk::BuildMeshletsForUpload(deg, cfg, &empty, nullptr, nullptr), "meshlet.empty.false");

    // Containment invariant: every cooked bound sphere must contain its
    // meshlet's triangles (the HZB occlusion + cone tests rely on it; a
    // violation false-culls visible meshlets). Grid + one long sliver
    // forces disparate verts into shared meshlets (cf. sponza prim.49).
    {
        tour::MeshData u;
        const int N = 8;
        for (int iy = 0; iy <= N; ++iy)
            for (int ix = 0; ix <= N; ++ix) {
                tour::MeshVertex v{};
                v.pos = {(float)ix, (float)iy, 0.0f};
                u.vertices.push_back(v);
            }
        auto at = [N](int ix, int iy) { return (uint32_t)(iy * (N + 1) + ix); };
        for (int iy = 0; iy < N; ++iy)
            for (int ix = 0; ix < N; ++ix) {
                u.indices.insert(u.indices.end(), {at(ix, iy), at(ix + 1, iy), at(ix, iy + 1)});
                u.indices.insert(u.indices.end(),
                                 {at(ix + 1, iy), at(ix + 1, iy + 1), at(ix, iy + 1)});
            }
        // Long sliver: two verts in the grid, one 60 units away.
        uint32_t s0 = (uint32_t)u.vertices.size();
        tour::MeshVertex a{};
        a.pos = {0.0f, 0.0f, 0.0f};
        tour::MeshVertex b{};
        b.pos = {0.5f, 0.0f, 0.0f};
        tour::MeshVertex c{};
        c.pos = {60.0f, 0.5f, 0.0f};
        u.vertices.push_back(a);
        u.vertices.push_back(b);
        u.vertices.push_back(c);
        u.indices.insert(u.indices.end(), {s0, s0 + 1, s0 + 2});
        smvk::MeshletConfig sc = cfg;
        sc.maxVertices = 64;
        sc.maxTriangles = 32;
        smvk::CookedMeshlets sliv;
        Check(smvk::BuildMeshletsForUpload(u, sc, &sliv, nullptr, nullptr), "meshlet.sliver.ok");
        bool contained = !sliv.empty();
        for (const auto& m : sliv.meshlets) {
            for (uint32_t t = 0; t < m.triangleCount && contained; ++t) {
                for (uint32_t k = 0; k < 3 && contained; ++k) {
                    uint32_t local = sliv.triangles[m.triangleOffset + t * 3 + k];
                    if (local >= m.vertexCount) {
                        contained = false;
                        break;
                    }
                    uint32_t vid = sliv.vertices[m.vertexOffset + local];
                    if (vid >= u.vertices.size()) {
                        contained = false;
                        break;
                    }
                    const auto& p = u.vertices[vid].pos;
                    float dx = p.x - m.boundCenter.x;
                    float dy = p.y - m.boundCenter.y;
                    float dz = p.z - m.boundCenter.z;
                    float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (d > m.boundRadius + 1e-3f * std::max(1.0f, m.boundRadius))
                        contained = false;
                }
            }
        }
        Check(contained, "meshlet.sliver.contained");
    }
}

void TestVertexPack() {
    using namespace smvk;
    using namespace smvk::vertexpack;

    // Packed shading stream: 16 bytes + the separate OPTIONAL lightmap
    // stream (8 bytes, chart data only), fixed member offsets (the Vulkan
    // attribute tables in mesh.h mirror these:
    // ::tour::Static/::tour::Skinned bind color at 0/uv at 4/normal
    // at 8/tangent at 12; the lightmapped layout's binding 2 fetches chartUv as RG16_UNorm and
    // chart as R32_UInt from its own stream).
    Check(sizeof(::tour::PackedVertexShading) == 16, "vpack.sizeof");
    Check(offsetof(::tour::PackedVertexShading, color) == 0 &&
              offsetof(::tour::PackedVertexShading, uv) == 4 &&
              offsetof(::tour::PackedVertexShading, normal) == 8 &&
              offsetof(::tour::PackedVertexShading, tangent) == 12,
          "vpack.offsets");
    Check(sizeof(::tour::PackedVertexLightmap) == 8, "vpack.lm.sizeof");
    Check(offsetof(::tour::PackedVertexLightmap, chartUv) == 0 &&
              offsetof(::tour::PackedVertexLightmap, chartId) == 4,
          "vpack.lm.offsets");
    // Default record = the uncharted sentinel (never carves a stream).
    Check(::tour::PackedVertexLightmap{}.chartId == 0xFFFFFFFFu, "vpack.lm.uncharted");

    // Normal oct round-trip: axes, diagonals, skewed, degenerate zero.
    const glm::vec3 normalCases[] = {
        {1.0f, 0.0f, 0.0f},
        {-1.0f, 0.0f, 0.0f},
        {0.0f, 1.0f, 0.0f},
        {0.0f, -1.0f, 0.0f},
        {0.0f, 0.0f, 1.0f},
        {0.0f, 0.0f, -1.0f},
        {1.0f, 1.0f, 1.0f},
        {-1.0f, 1.0f, -1.0f},
        {0.3f, -0.7f, 0.648f},
        {0.0f, 0.0f, 0.0f}, // degenerate -> +Z fallback
    };
    bool normalsOk = true;
    for (const auto& n : normalCases) {
        const glm::vec3 out = UnpackNormalOct(PackNormalOct(n));
        const glm::vec3 ref =
            (glm::dot(n, n) > 1e-24f) ? glm::normalize(n) : glm::vec3(0.0f, 0.0f, 1.0f);
        if (glm::dot(out, ref) < 0.9999f)
            normalsOk = false;
    }
    Check(normalsOk, "vpack.normal.roundtrip");

    // Tangent oct round-trip incl. handedness bit; w==0 packs as +1
    // (matches the fragment-shader placeholder fallback).
    bool tangentsOk = true;
    const glm::vec4 tangentCases[] = {
        {1.0f, 0.0f, 0.0f, 1.0f},
        {1.0f, 0.0f, 0.0f, -1.0f},
        {0.0f, 0.0f, 1.0f, 0.0f},
        {0.577f, 0.577f, 0.577f, -1.0f},
        {0.0f, 0.0f, 0.0f, 1.0f}, // degenerate -> +X fallback
    };
    for (const auto& t : tangentCases) {
        const glm::vec4 out = UnpackTangentOct(PackTangentOct(glm::vec3(t), t.w));
        // The degenerate input's expectation is the DOCUMENTED +X
        // fallback (vertex_pack.h / vertex_pack.hlsli), never
        // glm::normalize of the zero vector — normalize(0) is NaN, and
        // NaN < threshold is false, so the old form passed the
        // degenerate case vacuously without ever checking the
        // fallback (the normal loop above already had the right shape).
        const glm::vec3 ref = (glm::dot(glm::vec3(t), glm::vec3(t)) > 1e-24f)
                                  ? glm::normalize(glm::vec3(t))
                                  : glm::vec3(1.0f, 0.0f, 0.0f);
        const float refW = (t.w < 0.0f) ? -1.0f : 1.0f;
        if (glm::dot(glm::vec3(out), ref) < 0.999f)
            tangentsOk = false;
        if (out.w != refW)
            tangentsOk = false;
    }
    Check(tangentsOk, "vpack.tangent.roundtrip");

    // uv half round-trip over typical glTF ranges.
    bool uvOk = true;
    const glm::vec2 uvCases[] = {
        {0.0f, 0.0f},
        {0.25f, 0.75f},
        {3.5f, -1.25f},
        {17.0f, 0.5f},
    };
    for (const auto& uv : uvCases) {
        const uint32_t packed = PackUvHalf(uv);
        glm::vec2 unpacked = glm::unpackHalf2x16(packed);
        const glm::vec2 err = glm::abs(unpacked - uv);
        if (!(err.x < 0.01f && err.y < 0.01f))
            uvOk = false;
    }
    Check(uvOk, "vpack.uv.roundtrip");
}

// ---------------------------------------------------------------------------
// The vertex-layout <-> shader ABI (the explicit-location contract):
// every CONSUMED vertex-shader input (reflected off the COMPILED
// SPIR-V — not the HLSL text) must find a matching attribute in the
// pipeline's layout at the SAME location with ENOUGH components; and
// every registered layout must satisfy the structural validator
// (unique locations, formats inside their binding strides). This is
// the CPU-side twin of the pipeline builder's build-time check — a
// reorder of either side fails HERE first.
// ---------------------------------------------------------------------------
void TestVertexLayoutShaderAbi() {
    using namespace smvk;

    // ---- 1) every registered layout passes the structural validator.
    {
        const std::pair<const VertexLayoutDesc*, const char*> layouts[] = {
            {&::tour::Static, "Static"},
            {&::tour::StaticLightmapped, "StaticLightmapped"},
            {&::tour::Skinned, "Skinned"},
            {&::tour::DebugLineLayout, "DebugLine"},
            {&::tour::TerrainFull, "TerrainFull"},
            {&::tour::TerrainReduced, "TerrainLow"},
        };
        bool allValid = true;
        for (const auto& [desc, name] : layouts) {
            std::string err;
            if (!ValidateVertexLayout(*desc, &err)) {
                allValid = false;
                std::cout << "  layout '" << name << "': " << err << "\n";
            }
        }
        Check(allValid, "vabi.layouts.structural");
    }

    // Application-defined layouts need no enum registration. Independently
    // constructed descriptions compare by contents, including shader locations.
    {
        VertexLayoutDesc custom{
            .bindings = {
                {.binding = 0,
                 .stride = 20,
                 .attributes = {{.location = 0, .format = Format::RGB32_Float, .offset = 0},
                                {.location = 1, .format = Format::RG32_Float, .offset = 12}}}}};
        Check(ValidateVertexLayout(custom), "vabi.custom-layout.valid");
        VertexLayoutDesc equal = custom;
        Check(equal == custom, "vabi.custom-layout.value-equality");
        equal.bindings[0].attributes[1].location = 2;
        Check(!(equal == custom), "vabi.custom-layout.location-identity");
        Check(ValidateVertexLayout(VertexLayoutDesc{}), "vabi.empty-layout.valid");
    }

    // ---- 2) the validator REJECTS the bad shapes (not vacuously
    // passing): duplicate locations, attribute overruns, unaligned
    // offsets, unusable formats.
    {
        VertexLayoutDesc d{};
        d.bindings.push_back({.binding = 0,
                              .stride = 12,
                              .attributes = {{.semantic = VertexSemantic::Position,
                                              .location = 0,
                                              .format = Format::RGB32_Float,
                                              .offset = 0},
                                             {.semantic = VertexSemantic::Normal,
                                              .location = 0,
                                              .format = Format::R32_UInt,
                                              .offset = 12}}});
        std::string err;
        Check(!ValidateVertexLayout(d, &err) && err.find("duplicate") != std::string::npos,
              "vabi.reject.duplicate-location");
        d.bindings[0].attributes[1].location = 1;
        err.clear();
        Check(!ValidateVertexLayout(d, &err) && err.find("stride") != std::string::npos,
              "vabi.reject.stride-overrun");
        d.bindings[0].attributes[1].offset = 9; // unaligned to R32
        d.bindings[0].stride = 24;
        err.clear();
        Check(!ValidateVertexLayout(d, &err) && err.find("align") != std::string::npos,
              "vabi.reject.offset-align");
    }

    // ---- 3) the compiled-SPIR-V pairing: every consumed VS input has
    // a same-location attribute with enough components.
    {
        const std::pair<const char*, const VertexLayoutDesc*> pairs[] = {
            {"content/shaders/default.vert.hlsl.spv", &::tour::Static},
            {"content/shaders/shadow.vert.hlsl.spv", &::tour::Static},
            {"content/shaders/motionvector.vert.hlsl.spv", &::tour::Static},
            {"content/shaders/meshdebug.vert.hlsl.spv", &::tour::Static},
            {"content/shaders/meshparticles_draw.vert.hlsl.spv", &::tour::Static},
            {"content/shaders/placement_instanced.vert.hlsl.spv", &::tour::Static},
            // The Skinned layout must also cover the direct VS's 0..4
            // inputs (the binding-2 skin stream is an additive tail;
            // skinning now rides the deformed heap, not VS locations 5/6).
            {"content/shaders/default.vert.hlsl.spv", &::tour::Skinned},
            {"content/shaders/terrain.vert.hlsl.spv", &::tour::Empty},
            {"content/shaders/terrainfar.vert.hlsl.spv", &::tour::Empty},
            {"content/shaders/terrain_grass.vert.hlsl.spv", &::tour::Empty},
            {"content/shaders/debugline.vert.hlsl.spv", &::tour::DebugLineLayout},
        };
        bool abiOk = true;
        int reflected = 0;
        for (const auto& [spvPath, layout] : pairs) {
            const std::vector<char> code = tour::Read(spvPath);
            if (code.empty()) {
                std::cout << "  missing shader: " << spvPath << "\n";
                abiOk = false;
                continue;
            }
            const SpirvReflection refl = ReflectSpirvBytes(std::span<const char>(code));
            if (!refl.valid) {
                std::cout << "  reflection failed: " << spvPath << "\n";
                abiOk = false;
                continue;
            }
            for (const SpirvStageInput& in : refl.stageInputs) {
                ++reflected;
                const VertexAttribute* match = nullptr;
                for (const VertexBinding& b : layout->bindings)
                    for (const VertexAttribute& a : b.attributes)
                        if (a.location == in.location) {
                            match = &a;
                            break;
                        }
                if (!match) {
                    std::cout << "  " << spvPath << ": input location " << in.location << " ('"
                              << in.name << "') has no attribute in the layout\n";
                    abiOk = false;
                    continue;
                }
                if (in.componentCount > GetFormatComponentCount(match->format)) {
                    std::cout << "  " << spvPath << ": input location " << in.location << " ('"
                              << in.name << "') wants " << in.componentCount
                              << " components, the format"
                              << " provides " << GetFormatComponentCount(match->format) << "\n";
                    abiOk = false;
                }
            }
        }
        Check(abiOk, "vabi.spirv.pairing");
        // The pairs actually exercised the ABI (the reflection saw
        // real inputs — guards against a silently-empty spv glob).
        Check(reflected > 20, "vabi.spirv.inputs-seen");
    }
}

void TestStaticCollapse() {
    using namespace smvk;
    auto cluster = std::make_unique<::tour::WorldPage>(nullptr);
    cluster->SetOfflineMode(true);

    // Two quads sharing one material; second translated +1 on X.
    auto q1 = MakeQuad();
    auto q2 = MakeQuad();
    ::tour::MaterialCreateInfo ci{};
    const ::tour::WorldPageMaterialHandle math = cluster->CreateMaterial(ci);
    const uint32_t matIdx = math.index();

    const int root = addNode(cluster->m_hierarchy, -1, 0);
    const int n1 = addNode(cluster->m_hierarchy, root, 1);
    const int n2 = addNode(cluster->m_hierarchy, root, 1);
    const ::tour::WorldPageStaticMeshHandle h1 = cluster->UploadMesh(q1);
    const ::tour::WorldPageStaticMeshHandle h2 = cluster->UploadMesh(q2);
    SetMesh(cluster->m_hierarchy, uint32_t(n1), h1.index());
    SetMesh(cluster->m_hierarchy, uint32_t(n2), h2.index());
    SetMaterial(cluster->m_hierarchy, uint32_t(n1), matIdx);
    SetMaterial(cluster->m_hierarchy, uint32_t(n2), matIdx);
    cluster->m_hierarchy.localTransform[n2] =
        glm::translate(glm::mat4(1.0f), glm::vec3(1.0f, 0.0f, 0.0f));
    ::tour::MarkSubtreeStatic(cluster->m_hierarchy, n1);
    ::tour::MarkSubtreeStatic(cluster->m_hierarchy, n2);
    ::tour::markAsChanged(cluster->m_hierarchy, root);
    ::tour::recalculateGlobalTransforms(cluster->m_hierarchy);

    StaticMergeOptions opts;
    opts.deleteSources = true;
    StaticMergeResult mr = CollapseStaticSubtrees(*cluster, opts);
    Check(mr.ok, "collapse.ok");
    Check(mr.srcNodesConsumed == 2, "collapse.consumed");
    Check(mr.blocks.size() == 1, "collapse.singleblock");
    if (!mr.blocks.empty()) {
        const auto h = cluster->staticMeshes.getHandle(mr.blocks[0].meshPoolIndex);
        const ::tour::MeshData* up = cluster->GetRetainedUpload(h);
        Check(up && up->vertices.size() == 8 && up->indices.size() == 12, "collapse.baked.size");
        if (up && up->vertices.size() == 8) {
            // Second quad baked at +1 X: its min.x must be 1, first quad 0.
            float minAll = up->vertices[0].pos.x;
            float maxAll = up->vertices[0].pos.x;
            for (const auto& v : up->vertices) {
                minAll = std::min(minAll, v.pos.x);
                maxAll = std::max(maxAll, v.pos.x);
            }
            Check(minAll == 0.0f && maxAll == 2.0f, "collapse.baked.transform");
        }
        Check(::tour::IsStaticNode(cluster->m_hierarchy, mr.blocks[0].node),
              "collapse.block.static");
    }
}

void TestMultiSceneSerialize() {
    using namespace smvk;
    // Two offline clusters sharing one mesh URI: the shared blob must land
    // once, both scenes reference it, discovery lists both in order.
    auto makeScene = [](const char* meshUri, const char* matUri, const char* nodeName) {
        auto cluster = std::make_unique<::tour::WorldPage>(nullptr);
        cluster->SetOfflineMode(true);
        auto quad = MakeQuad();
        const ::tour::WorldPageStaticMeshHandle mh = cluster->UploadMesh(quad);
        cluster->RegisterMeshUri(meshUri, mh);
        ::tour::MaterialCreateInfo ci{};
        const ::tour::WorldPageMaterialHandle math = cluster->CreateMaterial(ci);
        cluster->RegisterMaterialUri(matUri, math);
        const int root = addNode(cluster->m_hierarchy, -1, 0);
        const int n = addNode(cluster->m_hierarchy, root, 1);
        SetMesh(cluster->m_hierarchy, uint32_t(n), mh.index());
        SetMaterial(cluster->m_hierarchy, uint32_t(n), math.index());
        ::tour::setNodeName(cluster->m_hierarchy, n, nodeName);
        return cluster;
    };
    {
        auto first = makeScene("tree", "green", "First");
        auto second = makeScene("stone", "grey", "Second");
        Check(first->lifetimeId != second->lifetimeId, "stream.distinct-page-identities");
        tour::StaticGeometry data;
        data.streaming = true;
        tour::World world;
        world.meshLocations.push_back({first.get(), *first->FindMeshByUri("tree")});
        tour::RegisterWorldMeshes(data, world);
        const auto initial = data.counts();
        const auto prefix = data.filterIndices;
        Check(initial.meshes == 1 && initial.indices > 0, "stream.register-first");
        world.meshLocations.push_back({second.get(), *second->FindMeshByUri("stone")});
        tour::RegisterWorldMeshes(data, world);
        Check(data.meshes.size() == 2 && !data.counts().fits(initial) &&
                  data.filterIndices.size() >= prefix.size() &&
                  std::equal(prefix.begin(), prefix.end(), data.filterIndices.begin()),
              "stream.immutable-prefix");
        world.meshLocations.erase(world.meshLocations.begin());
        tour::RegisterWorldMeshes(data, world);
        Check(data.worldMeshMap.size() == 1 && data.worldMeshMap[0] == 1 && data.meshes.size() == 2,
              "stream.drop-does-not-overwrite");
        world.meshLocations.push_back({first.get(), *first->FindMeshByUri("tree")});
        tour::RegisterWorldMeshes(data, world);
        Check(data.meshes.size() == 2 && data.worldMeshMap[1] == 0, "stream.parked-page-reuse");
        tour::ResetStaticRegistrations(data);
        Check(data.registrations.empty() && !data.streaming, "stream.reset");
    }
    // Two instances share one geometry slot, even across streamed page
    // activation and retirement. Their node and material ids remain distinct.
    {
        auto cluster = makeScene("fern", "fern#a", "First");
        const auto extra = addNode(cluster->m_hierarchy, 0, 1);
        auto mesh = *cluster->FindMeshByUri("fern");
        auto material = cluster->CreateMaterial(tour::MaterialCreateInfo{});
        SetMesh(cluster->m_hierarchy, extra, mesh.index());
        SetMaterial(cluster->m_hierarchy, extra, material.index());
        tour::World world;
        world.RegisterPage(std::move(cluster));
        world.ResolveAndFixup_pages();
        auto sharedPair = [&]() {
            return world.drawItems.size() == 2 &&
                   world.drawItems[0].mesh == world.drawItems[1].mesh &&
                   world.drawItems[0].node != world.drawItems[1].node &&
                   world.drawItems[0].material != world.drawItems[1].material;
        };
        Check(world.meshLocations.size() == 1 && sharedPair(), "stream.shared-geometry");
        auto other = makeScene("rock", "rock#a", "Stone");
        auto* raw = other.get();
        raw->streamedDistrict = true;
        world.RegisterPage(std::move(other));
        world.MergePage(*raw, 1, false);
        world.RebuildDerivedCaches(true);
        Check(world.drawItems.size() == 3 && world.meshLocations.size() == 2,
              "stream.distinct-page-geometry");
        auto parked = world.DetachStreamedPage(*raw);
        world.RebuildDerivedCaches(true);
        Check(parked && sharedPair(), "stream.shared-geometry-survives-drop");
    }
    // Distinct imports often both start at LOD group zero. Loading the
    // first district must read its sibling and leave the other one alone.
    {
        auto first = makeScene("a#mesh", "a#mat", "First");
        auto second = makeScene("b#mesh", "b#mat", "Second");
        auto addSibling = [](tour::WorldPage& page, const std::string& base) {
            LodInfo lod{};
            lod.candidateCount = 2;
            page.RegisterMeshLod(base, lod);
            auto mesh = MakeQuad();
            auto sibling = page.UploadMesh(mesh);
            page.RegisterMeshUri(base + "/lod1", sibling);
            lod.lodIndex = 1;
            page.RegisterMeshLod(base + "/lod1", lod);
        };
        addSibling(*first, "a#mesh");
        addSibling(*second, "b#mesh");
        tour::PakWriter w;
        std::string error;
        Check(
            SerializeClusters({first.get(), second.get()}, {"First", "Second"}, w, nullptr, &error),
            "multiscene.lod.serialize");
        auto bytes = std::make_shared<std::vector<uint8_t>>(w.Finalize());
        auto pak = tour::PakReader::Open(std::span<const uint8_t>(*bytes), error);
        const auto* foreign = pak ? pak->Find(tour::PakAssetKind::Mesh, "b#mesh/lod1") : nullptr;
        Check(foreign && foreign->size, "multiscene.lod.sibling");
        if (foreign && foreign->size) {
            (*bytes)[foreign->offset] ^= 1;
            auto backend = tour::PakBackend::Open(bytes, "district", error);
            auto decode = [&](uint32_t scene) {
                try {
                    return backend &&
                           bool(tour::DecodeDistrict(*backend, scene, false, false, {}, {}));
                } catch (const std::exception&) {
                    return false;
                }
            };
            Check(decode(0), "multiscene.lod.skip-unrelated");
            Check(!decode(1), "multiscene.lod.validate-own");
            Check(backend && !backend->Reader().VerifyAll(error), "multiscene.lod.bad-crc");
        }
    }
    auto a = makeScene("m#shared", "m#matA", "NodeA");
    auto b = makeScene("m#shared", "m#matB", "NodeB");
    ::tour::PakWriter writer;
    WorldPageSerializeStats stats;
    std::string err;
    const std::vector<const ::tour::WorldPage*> clusters{a.get(), b.get()};
    Check(SerializeClusters(clusters, {"Alpha", "Beta"}, writer, &stats, &err),
          "multiscene.serialize.ok");
    Check(stats.meshes == 1 && stats.materials == 2, "multiscene.stats.shared");
    Check(stats.nodes == 4, "multiscene.stats.nodes");
    // A worker must never fetch the entry world's bake. Corrupt just that
    // payload and exercise a real district decode with lazy CRCs.
    const std::string sharedBake = "gi/island.ddgipage";
    Check(writer.AddBlob(tour::PakAssetKind::Texture, sharedBake, std::vector<uint8_t>{1, 2, 3}),
          "multiscene.shared-bake");
    std::vector<uint8_t> img = writer.Finalize();
    std::string openErr;
    auto reader = ::tour::PakReader::Open(std::span<const uint8_t>(img), openErr);
    Check(reader.has_value(), "multiscene.pak.open");
    if (!reader)
        return;
    const auto* bake = reader->Find(tour::PakAssetKind::Texture, sharedBake);
    Check(bake && bake->size, "multiscene.bake-entry");
    if (bake && bake->size) {
        auto bytes = std::make_shared<std::vector<uint8_t>>(img);
        (*bytes)[bake->offset] ^= 1;
        auto backend = tour::PakBackend::Open(bytes, "district", openErr);
        bool decoded = false;
        try {
            decoded = backend && bool(tour::DecodeDistrict(*backend, 1, false, false, {}, {}));
        } catch (const std::exception&) {
        }
        Check(decoded, "multiscene.district-skips-entry-bake");
        Check(backend && !backend->Reader().VerifyAll(openErr), "multiscene.bake-still-invalid");
    }
    Check(reader->BlobsOfKind(::tour::PakAssetKind::Mesh).size() == 1, "multiscene.mesh.dedup");
    Check(reader->BlobsOfKind(::tour::PakAssetKind::Scene).size() == 2, "multiscene.scene2");
    std::string lerr;
    auto scenes = ListPakScenes(*reader, &lerr);
    Check(scenes.size() == 2, "multiscene.list.count");
    if (scenes.size() == 2) {
        Check(scenes[0].name == "Alpha" && scenes[1].name == "Beta", "multiscene.list.names");
        Check(scenes[0].nodes == 2 && scenes[1].nodes == 2, "multiscene.list.nodes");
        Check(scenes[0].tocPath == "<cluster-local>#scene", "multiscene.list.toc0");
        Check(scenes[1].tocPath == "<cluster-local>#scene.1", "multiscene.list.toc1");
    }
    // Two variants of the same material URI must follow their scene even
    // when the recipe order changes. The third world has no bake bindings.
    for (bool reverse : {false, true}) {
        auto red = makeScene("m#shared", "m#sharedMat", "Red");
        auto blue = makeScene("m#shared", "m#sharedMat", "Blue");
        auto empty = makeScene("m#shared", "m#sharedMat", "Empty");
        empty->independentWorldStem = tour::SceneBakeStem("Empty");
        const auto prepare = [](tour::WorldPage& page, std::string name, float r, int count) {
            page.independentWorldStem = tour::SceneBakeStem(name);
            page.materials.get(page.materials.getHandle(0))->values.diffuse.r = r;
            page.RegisterGiBinding(tour::GiBinding::Kind::Cubemap, name);
            for (int i = 0; i < count; ++i)
                page.RegisterGiBinding(tour::GiBinding::Kind::GiVolume,
                                       "gi/" + name + std::to_string(i) + ".givolume");
        };
        prepare(*red, "Red", 1.f, 8);
        prepare(*blue, "Blue", 0.f, 1);
        std::vector<const tour::WorldPage*> pages{red.get(), blue.get(), empty.get()};
        std::vector<std::string> names{"Red", "Blue", "Empty"};
        if (reverse) {
            std::swap(pages[0], pages[1]);
            std::swap(names[0], names[1]);
        }
        tour::PakWriter w;
        w.AddBlob(tour::PakAssetKind::IndependentWorlds,
                  tour::kIndependentWorldsPath,
                  std::vector<uint8_t>{1});
        // A shared capture endpoint belongs to both worlds. A foreign
        // volume and a foreign DDGI page must never reach the selected page.
        const std::string shared = "gi/cubemaps/shared.ktx2";
        const std::vector<uint8_t> bytes{1, 2, 3};
        const auto addBake = [&](const std::string& path) {
            Check(w.AddBlob(tour::PakAssetKind::Texture,
                            path,
                            tour::BuildTexturePayload(path, -1, -1, -1, -1, bytes)),
                  "independent.bake-payload");
        };
        addBake(shared);
        for (auto* page : {red.get(), blue.get()}) {
            const auto& stem = page->independentWorldStem;
            const auto& volume = page->giBindings[1].name;
            addBake(volume);
            addBake("gi/" + stem + ".ddgipage");
            std::vector<uint8_t> paths(volume.begin(), volume.end());
            paths.push_back(0);
            paths.insert(paths.end(), shared.begin(), shared.end());
            paths.push_back(0);
            w.AddBlob(tour::PakAssetKind::Plan, tour::GiRegistryPath(stem), std::move(paths));
        }
        Check(SerializeClusters(pages, names, w, nullptr, &err), "independent.serialize");
        const auto image = w.Finalize();
        const auto pak = tour::PakReader::Open(std::span<const uint8_t>(image), err);
        Check(pak.has_value(), "independent.open");
        if (!pak)
            continue;
        const auto materials = pak->BlobsOfKind(tour::PakAssetKind::Material);
        const auto entries = pak->BlobsOfKind(tour::PakAssetKind::Scene);
        Check(pak->BlobsOfKind(tour::PakAssetKind::Mesh).size() == 1 && materials.size() == 3 &&
                  entries.size() == 3,
              "independent.shared-mesh");
        std::vector<tour::WorldPageMaterialHandle> handles;
        for (size_t i = 0; i < materials.size(); ++i)
            handles.push_back(empty->materials.getHandle(0));
        for (size_t i = 1; i < handles.size(); ++i)
            handles[i] = empty->CreateMaterial(tour::MaterialCreateInfo{});
        SceneLinkMaps links{};
        links.materials = &handles;
        for (size_t i = 0; i < entries.size() && i < names.size(); ++i) {
            tour::TransformHierarchy scene;
            std::string name;
            Check(ParseSceneBlob(pak->Payload(*entries[i]), scene, name, &links, err) &&
                      name == names[i],
                  "independent.scene");
            const auto* draw = FindMaterial(scene, 1);
            Check(draw && draw->material < materials.size(), "independent.draw");
            if (draw && draw->material < materials.size()) {
                const auto* entry = materials[draw->material];
                const auto data = pak->Payload(*entry);
                const std::string uri = "m#sharedMat";
                tour::MaterialValues values{};
                if (data.size() >= 4 + uri.size() + sizeof(values))
                    std::memcpy(&values, data.data() + 4 + uri.size(), sizeof(values));
                Check(entry->path == pages[i]->independentWorldStem + "/" + uri &&
                          data.size() >= 4 + uri.size() + sizeof(values) &&
                          std::memcmp(data.data() + 4, uri.data(), uri.size()) == 0 &&
                          values.diffuse.r == (name == "Blue" ? 0.f : 1.f),
                      "independent.color");
            }
            auto loaded = std::make_unique<tour::WorldPage>(nullptr);
            loaded->SetOfflineMode(true);
            Check(LoadPageBakes(*loaded, *pak, uint32_t(i), err), "independent.load-bakes");
            const auto& bindings = loaded->giBindings;
            if (name == "Empty") {
                Check(bindings.empty() && !loaded->FindBakePayload(shared) &&
                          !loaded->FindBakePayload("gi/Red0.givolume"),
                      "independent.no-bakes");
                continue;
            }
            const auto& other = pages[1 - i]->independentWorldStem;
            Check(bindings.size() == (name == "Red" ? 9 : 2) && bindings[0].name == name &&
                      bindings[1].name == "gi/" + name + "0.givolume" &&
                      loaded->FindBakePayload(bindings[1].name) &&
                      loaded->FindBakePayload(shared) &&
                      !loaded->FindBakePayload(pages[1 - i]->giBindings[1].name) &&
                      loaded->FindBakePayload("gi/" + loaded->independentWorldStem + ".ddgipage") &&
                      !loaded->FindBakePayload("gi/" + other + ".ddgipage"),
                  "independent.bakes");
        }
    }
    // Named GI bake files round-trip through one Gi blob (union across
    // scenes; parse needs no cluster). The dither flag rides along so
    // the v6 section walk is covered by the listing below.
    a->RegisterGiBinding(::tour::GiBinding::Kind::Lightmap, "town");
    b->RegisterGiBinding(::tour::GiBinding::Kind::Probe, "town_probe");
    // Bake-asset GUID names ride the same blob (see
    // Engine/Asset/bake_asset.h): the manifest kinds resolve the guided
    // runtime manifests, the payload names stay opaque strings here.
    a->RegisterGiBinding(::tour::GiBinding::Kind::RegManifest, "0123456789abcdef0123456789abcdef");
    b->RegisterGiBinding(::tour::GiBinding::Kind::GiVolumeManifest,
                         "fedcba9876543210fedcba9876543210");
    a->RegisterGiBinding(::tour::GiBinding::Kind::Cubemap, "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa");
    ::tour::MarkDitherCloseup(a->m_hierarchy, 1);
    ::tour::PakWriter writerGi;
    Check(SerializeClusters(clusters, {"Alpha", "Beta"}, writerGi, nullptr, &err),
          "multiscene.gi.serialize.ok");
    std::vector<uint8_t> imgGi = writerGi.Finalize();
    auto readerGi = ::tour::PakReader::Open(std::span<const uint8_t>(imgGi), openErr);
    Check(readerGi.has_value(), "multiscene.gi.open");
    if (readerGi) {
        const auto giBlobs = readerGi->BlobsOfKind(::tour::PakAssetKind::Gi);
        Check(giBlobs.size() == 1, "multiscene.gi.oneblob");
        if (!giBlobs.empty()) {
            std::vector<::tour::GiBinding> bindings;
            std::string gerr;
            Check(ParseGiRegistryBlob(readerGi->Payload(*giBlobs[0]), bindings, gerr),
                  "multiscene.gi.parse");
            Check(bindings.size() == 5, "multiscene.gi.count");
            if (bindings.size() == 5) {
                // Union order: cluster a's bindings (registration order)
                // first, then cluster b's.
                Check(bindings[0].kind == ::tour::GiBinding::Kind::Lightmap &&
                          bindings[0].name == "town",
                      "multiscene.gi.lm");
                Check(bindings[1].kind == ::tour::GiBinding::Kind::RegManifest &&
                          bindings[1].name == "0123456789abcdef0123456789abcdef",
                      "multiscene.gi.regmanifest");
                Check(bindings[2].kind == ::tour::GiBinding::Kind::Cubemap &&
                          bindings[2].name == "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
                      "multiscene.gi.cubemap");
                Check(bindings[3].kind == ::tour::GiBinding::Kind::Probe &&
                          bindings[3].name == "town_probe",
                      "multiscene.gi.probe");
                Check(bindings[4].kind == ::tour::GiBinding::Kind::GiVolumeManifest &&
                          bindings[4].name == "fedcba9876543210fedcba9876543210",
                      "multiscene.gi.givolumemanifest");
            }
        }
    }
    // Legacy single-scene layout still lists exactly one scene.
    ::tour::PakWriter w2;
    Check(SerializeCluster(*a, w2, nullptr, &err), "multiscene.legacy.ok");
    std::vector<uint8_t> img2 = w2.Finalize();
    auto r2 = ::tour::PakReader::Open(std::span<const uint8_t>(img2), openErr);
    Check(r2.has_value(), "multiscene.legacy.open");
    if (r2) {
        auto s2 = ListPakScenes(*r2, &lerr);
        Check(s2.size() == 1 && s2[0].nodes == 2, "multiscene.legacy.list");
    }
}

// The scene blob's trailing v18 AUDIO-SOURCE section (the cooked
// emitter association): sounds serialize as STABLE 0x4xxx content ids
// resolved through the cooker's sound-id map. Pinned here CPU-only:
// the exact byte encoding (node-sorted rows), the structure parse
// (ListPakScenes accepts a populated section), the unresolved-path
// FAILURE (the project contract: never silently omit a referenced
// sound), and the bare-cook semantic (an EMPTY map stamps 0).
void TestAudioSceneSection() {
    using namespace smvk;
    auto mkCluster = []() {
        auto c = std::make_unique<tour::WorldPage>(nullptr);
        c->SetOfflineMode(true);
        addNode(c->m_hierarchy, -1, 0);                    // root (slot 0)
        const int emitter = addNode(c->m_hierarchy, 0, 1); // slot 1
        ::tour::SceneAudioSource src;
        src.volume = 0.8f;
        src.spatial = true;
        src.playOnLoad = true;
        src.minDistance = 2.0f;
        src.maxDistance = 30.0f;
        ::tour::AudioSoundRef bells;
        bells.name = "Bells";
        bells.assetPath = "content/audio/bells.wav";
        bells.gain = 1.5f;
        bells.loop = true;
        src.sounds.push_back(bells);
        SetAudioSource(c->m_hierarchy, ::tour::NodeId(emitter), src);
        return c;
    };
    const std::string paths[1] = {"content/audio/bells.wav"};
    const uint64_t ids[1] = {0x4000};
    // (a) The resolved map: exact byte tail (v18 is the LAST section —
    // u32 rowCount + per-row fields + per-sound (u64 id, f32 gain,
    // u32 loop)).
    {
        auto c = mkCluster();
        ::tour::PakWriter w;
        std::string err;
        WorldPageSerializeStats stats;
        Check(SerializeClusters({c.get()}, {"Audio"}, w, &stats, &err, nullptr, 0, paths, ids, 1),
              "audio.serialize.resolved-ok");
        Check(stats.audioSources == 1, "audio.serialize.stats");
        std::vector<uint8_t> img = w.Finalize();
        std::string openErr;
        auto reader = ::tour::PakReader::Open(std::span<const uint8_t>(img), openErr);
        Check(reader.has_value(), "audio.pak.open");
        if (reader) {
            const auto scenes = reader->BlobsOfKind(::tour::PakAssetKind::Scene);
            Check(scenes.size() == 1, "audio.pak.scene1");
            if (scenes.size() == 1) {
                const std::span<const uint8_t> p = reader->Payload(*scenes[0]);
                std::vector<uint8_t> expect;
                auto putU32 = [&](uint32_t v) {
                    for (int i = 0; i < 4; ++i)
                        expect.push_back(uint8_t((v >> (8 * i)) & 0xFF));
                };
                auto putU64 = [&](uint64_t v) {
                    for (int i = 0; i < 8; ++i)
                        expect.push_back(uint8_t((v >> (8 * i)) & 0xFF));
                };
                auto putF32 = [&](float f) {
                    uint32_t v = 0;
                    memcpy(&v, &f, 4);
                    putU32(v);
                };
                putU32(1);      // rowCount
                putU32(1);      // denseNode (slot 1 -> dense 1)
                putF32(0.8f);   // volume
                putU32(3u);     // flags: spatial | playOnLoad
                putF32(2.0f);   // minDistance
                putF32(30.0f);  // maxDistance
                putU32(1);      // soundCount
                putU64(0x4000); // the STABLE content id
                putF32(1.5f);   // gain
                putU32(1);      // loop
                // The v19 schema-association section trails the audio
                // sources (the uniform zero-row form — this scene
                // carries no schema associations).
                putU32(0);
                // The v20 audio-room section trails the schema
                // associations (the uniform zero-row form — this scene
                // carries no audio rooms).
                putU32(0);
                // The v21 trigger section trails the audio rooms (the
                // uniform zero-row form — no triggers in this scene).
                putU32(0);
                // The v22 physics-body section trails the triggers
                // (the uniform zero-row form — no authored bodies).
                putU32(0);
                // The static-cull BVH section trails the physics rows
                // (always written; validated through
                // SceneTailMatchesWithBvhSection — this scene carries no
                // static mesh rows, so the section is the empty tree).
                std::string tailDiag;
                Check(SceneTailMatchesWithBvhSection(p, expect, tailDiag),
                      "audio.pak.scene.section-tail");
                if (!tailDiag.empty())
                    std::cout << "  DIAG: " << tailDiag << "\n";
                // The structure parse (ListPakScenes shares
                // ParseSceneBlob) consumes the populated section.
                std::string lerr;
                auto listed = ListPakScenes(*reader, &lerr);
                Check(listed.size() == 1 && lerr.empty() && listed[0].nodes == 2,
                      "audio.pak.scene.list-parses");
            }
        }
    }
    {
        auto c = mkCluster();
        c->m_hierarchy.tables.audioSources.front().source.proximity = true;
        ::tour::PakWriter unresolved, resolved;
        std::string err;
        Check(!SerializeClusters(
                  {c.get()}, {"Audio"}, unresolved, nullptr, &err, nullptr, 0, nullptr, nullptr, 0),
              "audio.placement.refuse-missing-table");
        Check(SerializeClusters(
                  {c.get()}, {"Audio"}, resolved, nullptr, &err, nullptr, 0, paths, ids, 1),
              "audio.placement.resolve-loop");
    }
    // (b) A NON-empty map that does not cover the referenced path
    // FAILS (the project contract — the error names the sound).
    {
        auto c = mkCluster();
        ::tour::PakWriter w;
        std::string err;
        const std::string otherPaths[1] = {"content/audio/other.wav"};
        const uint64_t otherIds[1] = {0x4001};
        Check(!SerializeClusters(
                  {c.get()}, {"Audio"}, w, nullptr, &err, nullptr, 0, otherPaths, otherIds, 1) &&
                  err.find("no content id") != std::string::npos &&
                  err.find("content/audio/bells.wav") != std::string::npos,
              "audio.serialize.unresolved-fails");
    }
    // (c) The EMPTY map (a bare, non-project cook): succeeds, the ids
    // stamp 0 (= unresolved — the emitter exists, plays nothing).
    {
        auto c = mkCluster();
        ::tour::PakWriter w;
        std::string err;
        Check(SerializeClusters(
                  {c.get()}, {"Audio"}, w, nullptr, &err, nullptr, 0, nullptr, nullptr, 0),
              "audio.serialize.bare-cook-ok");
        std::vector<uint8_t> img = w.Finalize();
        std::string openErr;
        auto reader = ::tour::PakReader::Open(std::span<const uint8_t>(img), openErr);
        if (reader) {
            std::string lerr;
            auto listed = ListPakScenes(*reader, &lerr);
            Check(listed.size() == 1, "audio.bare.list-parses");
        }
    }
}

// The scene blob's v20 AUDIO-ROOM section: the exact populated byte
// tail (v20 is the LAST section the writer emits), the cook stats, a
// full ParseSceneBlob payload round-trip (the reader's sanitize gates
// included) and the structure-only ListPakScenes lane.
void TestAudioRoomSection() {
    using namespace smvk;
    auto mkCluster = []() {
        auto c = std::make_unique<tour::WorldPage>(nullptr);
        c->SetOfflineMode(true);
        addNode(c->m_hierarchy, -1, 0);                     // root (slot 0)
        const int roomNode = addNode(c->m_hierarchy, 0, 1); // slot 1
        ::tour::SceneAudioRoom room;
        room.enabled = true;
        room.priority = 3;
        room.insideFade = 0.5f;
        room.outsideFade = 1.0f;
        room.wet = 0.4f;
        room.rt60 = 2.5f;
        room.damping = 0.7f;
        room.transitionSeconds = 0.5f;
        ::tour::SetAudioRoom(c->m_hierarchy, ::tour::NodeId(roomNode), room);
        // A second DISABLED room on the root exercises the flags bit.
        ::tour::SceneAudioRoom off;
        off.enabled = false;
        off.priority = 9;
        ::tour::SetAudioRoom(c->m_hierarchy, ::tour::NodeId(0), off);
        return c;
    };
    {
        auto c = mkCluster();
        ::tour::PakWriter w;
        std::string err;
        WorldPageSerializeStats stats;
        Check(SerializeClusters(
                  {c.get()}, {"Room"}, w, &stats, &err, nullptr, 0, nullptr, nullptr, 0),
              "room.serialize.ok");
        Check(stats.audioRooms == 2, "room.serialize.stats");
        std::vector<uint8_t> img = w.Finalize();
        std::string openErr;
        auto reader = ::tour::PakReader::Open(std::span<const uint8_t>(img), openErr);
        Check(reader.has_value(), "room.pak.open");
        if (reader) {
            const auto scenes = reader->BlobsOfKind(::tour::PakAssetKind::Scene);
            Check(scenes.size() == 1, "room.pak.scene1");
            if (scenes.size() == 1) {
                const std::span<const uint8_t> p = reader->Payload(*scenes[0]);
                std::vector<uint8_t> expect;
                auto putU32 = [&](uint32_t v) {
                    for (int i = 0; i < 4; ++i)
                        expect.push_back(uint8_t((v >> (8 * i)) & 0xFF));
                };
                auto putF32 = [&](float f) {
                    uint32_t v = 0;
                    memcpy(&v, &f, 4);
                    putU32(v);
                };
                // Node-sorted: denseNode 0 (the root room) first, then
                // denseNode 1. v20 ends here; the v21 trigger section
                // (uniform zero-row form — no triggers in this scene)
                // is the tail's actual end.
                putU32(2);     // rowCount
                putU32(0);     // denseNode 0
                putU32(0);     // flags: disabled
                putU32(9);     // priority
                putF32(0.30f); // insideFade
                putF32(0.70f); // outsideFade
                putF32(0.25f); // wet
                putF32(1.20f); // rt60
                putF32(0.50f); // damping
                putF32(0.25f); // transitionSeconds
                putU32(1);     // denseNode 1
                putU32(1);     // flags: enabled
                putU32(3);     // priority
                putF32(0.5f);  // insideFade
                putF32(1.0f);  // outsideFade
                putF32(0.4f);  // wet
                putF32(2.5f);  // rt60
                putF32(0.7f);  // damping
                putF32(0.5f);  // transitionSeconds
                // The v21 trigger section (u32 rowCount — zero-row
                // form: this scene carries no trigger components).
                putU32(0);
                // The v22 physics-body section (u32 rowCount — zero-row
                // form: this scene carries no authored bodies).
                putU32(0);
                // The static-cull BVH section trails the physics rows
                // (always written; validated through
                // SceneTailMatchesWithBvhSection — no static mesh rows
                // here, so the section is the empty tree).
                std::string tailDiag;
                Check(SceneTailMatchesWithBvhSection(p, expect, tailDiag),
                      "room.pak.scene.section-tail");
                if (!tailDiag.empty())
                    std::cout << "  DIAG: " << tailDiag << "\n";
                // The structure parse (ListPakScenes shares
                // ParseSceneBlob) consumes the populated section.
                std::string lerr;
                auto listed = ListPakScenes(*reader, &lerr);
                Check(listed.size() == 1 && lerr.empty() && listed[0].nodes == 2,
                      "room.pak.scene.list-parses");
                // The FULL payload round-trip: every authored field
                // survives the cook + the reader's sanitize gates.
                ::tour::TransformHierarchy scene;
                std::string nameOut, perr;
                Check(ParseSceneBlob(p, scene, nameOut, nullptr, perr) && perr.empty(),
                      "room.parse.round-trips");
                const ::tour::AudioRoomRow* r1 = ::tour::FindAudioRoom(scene, ::tour::NodeId(1));
                const ::tour::AudioRoomRow* r0 = ::tour::FindAudioRoom(scene, ::tour::NodeId(0));
                Check(r1 && r1->room.enabled && r1->room.priority == 3 &&
                          r1->room.insideFade == 0.5f && r1->room.outsideFade == 1.0f &&
                          r1->room.wet == 0.4f && r1->room.rt60 == 2.5f &&
                          r1->room.damping == 0.7f && r1->room.transitionSeconds == 0.5f,
                      "room.parse.payload");
                Check(r0 && !r0->room.enabled && r0->room.priority == 9,
                      "room.parse.disabled-flags");
            }
        }
    }
    // A row on a RETIRED slot fails the serialize loudly (the same
    // contract as every association table). The row is pushed DIRECTLY
    // — the Set mutator would reject it first (that is its own gate);
    // this pins the serializer's independent backstop.
    {
        auto c = mkCluster();
        ::tour::AudioRoomRow orphan;
        orphan.node = 99; // no such slot in the 2-node cluster
        c->m_hierarchy.tables.audioRooms.push_back(orphan);
        ::tour::PakWriter w;
        std::string err;
        Check(!SerializeClusters(
                  {c.get()}, {"Room"}, w, nullptr, &err, nullptr, 0, nullptr, nullptr, 0) &&
                  err.find("retired node slot") != std::string::npos,
              "room.serialize.retired-fails");
    }
}

// The static-cull BVH section (::tour::WorldPage::cookedStaticBvh): the cook bakes
// the frustum-cull tree over the scene's STATIC mesh rows (LOD-family
// union bounds under the node's global transform); the reader recovers
// the tree + the adoption-guard hash. Pins the populated form, the
// prim/node bookkeeping, the baked bounds, hash sensitivity (an edited
// local transform flips the fold — the ::tour::World adoption's whole contract),
// and the absent-section fallback on the pre-section grammar.
void TestStaticBvhSection() {
    using namespace smvk;
    auto mkCluster = [] {
        auto c = std::make_unique<::tour::WorldPage>(nullptr);
        c->SetOfflineMode(true);
        const ::tour::WorldPageStaticMeshHandle mh = c->UploadMesh(MakeQuad());
        c->RegisterMeshUri("models/bvh.gltf#mesh.0", mh);
        const int root = addNode(c->m_hierarchy, -1, 0);
        const int child = addNode(c->m_hierarchy, root, 1);
        SetMesh(c->m_hierarchy, uint32_t(child), mh.index());
        ::tour::MarkSubtreeStatic(c->m_hierarchy, root);
        ::tour::recalculateGlobalTransforms(c->m_hierarchy);
        return c;
    };
    auto cook =
        [](::tour::WorldPage& c, std::vector<uint8_t>& img, WorldPageSerializeStats& stats) {
            ::tour::PakWriter w;
            std::string err;
            const bool ok =
                SerializeClusters({&c}, {"Bvh"}, w, &stats, &err, nullptr, 0, nullptr, nullptr, 0);
            Check(ok && err.empty(), "bvh.serialize.ok");
            img = w.Finalize();
        };
    auto parse = [](const std::vector<uint8_t>& img,
                    ::tour::TransformHierarchy& scene,
                    CookedStaticBvhOut& out,
                    const char* tag) {
        std::string err;
        auto reader = ::tour::PakReader::Open(std::span<const uint8_t>(img), err);
        Check(reader.has_value(), std::string(tag) + ".open");
        if (!reader)
            return false;
        const auto scenes = reader->BlobsOfKind(::tour::PakAssetKind::Scene);
        Check(scenes.size() == 1, std::string(tag) + ".scene1");
        if (scenes.size() != 1)
            return false;
        std::string nameOut, perr;
        const bool ok = ParseSceneBlob(reader->Payload(*scenes[0]),
                                       scene,
                                       nameOut,
                                       nullptr,
                                       perr,
                                       nullptr,
                                       nullptr,
                                       true,
                                       &out);
        Check(ok && perr.empty(), std::string(tag) + ".parse");
        return ok && perr.empty();
    };
    {
        // A shared asset path is not a shared coordinate frame. Enlarge
        // the first primitive's LOD and put two unrelated parts far away.
        auto c = mkCluster();
        auto add = [&](const char* uri, float maxX) {
            auto mesh = MakeQuad();
            mesh.aabbMax.x = maxX;
            for (auto& vertex : mesh.vertices)
                vertex.pos.x *= maxX;
            c->RegisterMeshUri(uri, c->UploadMesh(mesh));
        };
        add("models/bvh.gltf#mesh.0/lod1", 3.f);
        add("models/bvh.gltf#mesh.1", 1000.f);
        add("models/bvh.gltf#mesh.0/prim.2/lod1", 2000.f);
        std::vector<uint8_t> img;
        WorldPageSerializeStats stats;
        cook(*c, img, stats);
        ::tour::TransformHierarchy scene;
        CookedStaticBvhOut cooked;
        if (parse(img, scene, cooked, "bvh.family")) {
            Check(cooked.tree.nodes.size() == 1 && cooked.tree.nodes.front().bounds.mx.x == 3.f,
                  "bvh.family.only-own-lod-siblings");
        }
    }
    {
        // (a) The populated form: one static mesh row -> one prim, leaf
        // root, the quad's world AABB under the identity transform.
        auto c = mkCluster();
        std::vector<uint8_t> img;
        WorldPageSerializeStats stats;
        cook(*c, img, stats);
        Check(stats.staticBvhPrims == 1, "bvh.serialize.stats-prim");
        ::tour::TransformHierarchy scene;
        CookedStaticBvhOut cooked;
        if (parse(img, scene, cooked, "bvh.pak")) {
            Check(cooked.present, "bvh.parse.present");
            Check(cooked.tree.primIndices.size() == 1 && cooked.tree.primToNode.size() == 1,
                  "bvh.parse.prim-count");
            Check(cooked.tree.primToNode[0] == 1, "bvh.parse.prim-node"); // the row's dense node
            Check(cooked.tree.nodes.size() == 1 && cooked.tree.nodes[0].isLeaf() &&
                      cooked.tree.nodes[0].count == 1,
                  "bvh.parse.root-leaf");
            const ::tour::Aabb& b = cooked.tree.nodes[0].bounds;
            Check(b.mn.x == 0.0f && b.mn.y == 0.0f && b.mn.z == 0.0f && b.mx.x == 1.0f &&
                      b.mx.y == 1.0f && b.mx.z == 0.0f,
                  "bvh.parse.bounds");
            Check(cooked.stateHash != 0, "bvh.parse.hash-nonzero");
            // (c) The pre-section grammar: strip the section's framing
            // bytes -> the parser treats the payload as an old pak (no
            // BVH, clean parse) — the ::tour::World's rebuild fallback.
            std::vector<uint8_t> treeBytes;
            Check(::tour::SerializeBvh(cooked.tree, treeBytes), "bvh.reserialize");
            // The full section tail: len + payload + bakedNodeCount +
            // stateHash + the receiver-mask block (u32 maskCount + one
            // mask per node; this scene has 2 nodes).
            const size_t sectionTotal = 4 + treeBytes.size() + 12 + 4 + 2 * 4;
            Check(img.size() > sectionTotal, "bvh.strip.size");
            // The section lives inside the SCENE blob, not the pak image:
            // re-open, take the scene payload, strip, reparse.
            std::string err;
            auto reader = ::tour::PakReader::Open(std::span<const uint8_t>(img), err);
            Check(reader.has_value(), "bvh.strip.open");
            if (reader) {
                const auto scenes = reader->BlobsOfKind(::tour::PakAssetKind::Scene);
                Check(scenes.size() == 1, "bvh.strip.scene1");
                if (scenes.size() == 1) {
                    const std::span<const uint8_t> p = reader->Payload(*scenes[0]);
                    Check(p.size() > sectionTotal, "bvh.strip.payload-size");
                    if (p.size() > sectionTotal) {
                        std::vector<uint8_t> oldGrammar(p.begin(), p.end() - sectionTotal);
                        ::tour::TransformHierarchy scene2;
                        CookedStaticBvhOut none;
                        std::string nameOut, perr;
                        Check(ParseSceneBlob(std::span<const uint8_t>(oldGrammar),
                                             scene2,
                                             nameOut,
                                             nullptr,
                                             perr,
                                             nullptr,
                                             nullptr,
                                             true,
                                             &none) &&
                                  perr.empty() && !none.present && none.tree.nodes.empty(),
                              "bvh.absent-tolerated");
                    }
                }
            }
        }
    }
    {
        // (b) Hash sensitivity: the same scene with ONE edited local
        // transform folds differently (the adoption guard rejects
        // post-load edits).
        auto c = mkCluster();
        glm::mat4 moved(1.0f);
        moved[3] = glm::vec4(2.0f, 0.0f, 0.0f, 1.0f); // translate x+2 (column-major)
        c->m_hierarchy.localTransform[1] = moved;
        ::tour::recalculateGlobalTransforms(c->m_hierarchy);
        std::vector<uint8_t> img;
        WorldPageSerializeStats stats;
        cook(*c, img, stats);
        ::tour::TransformHierarchy scene;
        CookedStaticBvhOut cooked;
        if (parse(img, scene, cooked, "bvh.edit.pak")) {
            Check(cooked.present && cooked.stateHash != 0, "bvh.edit.present");
            // Recomputed against the ORIGINAL fold: differs.
            auto c0 = mkCluster();
            std::vector<uint8_t> img0;
            WorldPageSerializeStats stats0;
            cook(*c0, img0, stats0);
            ::tour::TransformHierarchy scene0;
            CookedStaticBvhOut cooked0;
            if (parse(img0, scene0, cooked0, "bvh.orig.pak"))
                Check(cooked.stateHash != cooked0.stateHash, "bvh.hash-edit-flips");
        }
    }
}

// Node names are AUTHORING-ONLY (cluster_serializer.h's contract): the
// cooked blob STRIPS them (zero-count name sections - a flat stress
// grid's ~1M names were a third of the pak's bytes), and the runtime
// load SKIPS them on OLD paks that still carry them (cursor-advance,
// zero allocations). This pins both halves.
void TestNodeNameStripping() {
    using namespace smvk;
    {
        // (a) The WRITER strip: a named cluster cooks to zero-count name
        // sections; the structure round-trips unchanged.
        auto c = std::make_unique<tour::WorldPage>(nullptr);
        c->SetOfflineMode(true);
        addNode(c->m_hierarchy, -1, 0);
        const int child = addNode(c->m_hierarchy, 0, 1);
        ::tour::setNodeName(c->m_hierarchy, child, "QuadNode");
        ::tour::PakWriter w;
        std::string err;
        Check(SerializeClusters(
                  {c.get()}, {"Names"}, w, nullptr, &err, nullptr, 0, nullptr, nullptr, 0) &&
                  err.empty(),
              "names.serialize.ok");
        const std::vector<uint8_t> img = w.Finalize();
        auto reader = ::tour::PakReader::Open(std::span<const uint8_t>(img), err);
        Check(reader.has_value(), "names.pak.open");
        if (reader) {
            const auto scenes = reader->BlobsOfKind(::tour::PakAssetKind::Scene);
            Check(scenes.size() == 1, "names.pak.scene1");
            if (scenes.size() == 1) {
                ::tour::TransformHierarchy scene;
                std::string nameOut, perr;
                Check(ParseSceneBlob(reader->Payload(*scenes[0]), scene, nameOut, nullptr, perr) &&
                          perr.empty(),
                      "names.parse.ok");
                Check(scene.nodeNames.empty() && scene.hierarchy.size() == 2,
                      "names.stripped-from-cooked-blob");
            }
        }
    }
    {
        // (b) The LOAD skip on an OLD-STYLE blob (names present, the
        // pre-strip writer's shape): wantNodeNames=false cursor-skips
        // the pair + string tables with zero allocations and identical
        // structure; the default (true) still materializes them.
        std::vector<uint8_t> p;
        auto putU32 = [&p](uint32_t v) {
            for (int i = 0; i < 4; ++i)
                p.push_back(uint8_t((v >> (8 * i)) & 0xFF));
        };
        auto putF32 = [&p, &putU32](float f) {
            uint32_t v = 0;
            std::memcpy(&v, &f, 4);
            putU32(v);
        };
        const uint32_t kNone = 0xFFFFFFFFu;
        putU32(2); // nodeCount
        // hierarchy: 2 x (parent, firstChild, nextSibling, lastSibling,
        // level) - root then its child.
        putU32(kNone);
        putU32(1);
        putU32(kNone);
        putU32(1);
        putU32(0);
        putU32(0);
        putU32(kNone);
        putU32(kNone);
        putU32(kNone);
        putU32(1);
        // transforms: 2 x 16 f32 (identity).
        for (int n = 0; n < 2 * 16; ++n)
            putF32((n % 5 == 0) ? 1.0f : 0.0f);
        putU32(0); // meshPairCount
        putU32(0); // matPairCount
        putU32(1); // namePairCount: node 1 -> nameIdx 0
        putU32(1);
        putU32(0);
        putU32(1); // nodeNameCount: "QuadNode"
        putU32(8);
        p.insert(p.end(), {'Q', 'u', 'a', 'd', 'N', 'o', 'd', 'e'});
        putU32(0); // matNameCount
        {
            ::tour::TransformHierarchy on, off;
            std::string nameOn, nameOff, errOn, errOff;
            Check(ParseSceneBlob(
                      p, on, nameOn, nullptr, errOn, nullptr, nullptr, /*wantNodeNames=*/true) &&
                      errOn.empty() && on.nodeNames.size() == 1 && on.nodeNames[0] == "QuadNode" &&
                      ::tour::getNodeName(on, 1) == "QuadNode",
                  "names.default-still-loads");
            Check(
                ParseSceneBlob(
                    p, off, nameOff, nullptr, errOff, nullptr, nullptr, /*wantNodeNames=*/false) &&
                    errOff.empty() && off.nodeNames.empty() &&
                    off.hierarchy.size() == on.hierarchy.size() && nameOff == nameOn,
                "names.skip-no-alloc-identical-structure");
        }
    }
}

// The scene blob's v23 HIERARCHICAL-INSTANCE section, appended after the
// static-bvh + receiver-mask tail and ONLY emitted when the scene has
// `reference -instance` cells. Guards the append-only contract that broke
// pre-v23 pak loads: the section must trail the static-bvh bytes (never sit
// between the physics rows and the static-bvh framing), so a pre-v23 blob
// parses with an empty out instead of misreading the static-bvh payload
// length as an instance count.
void TestHierarchyInstanceSection() {
    using namespace smvk;
    auto mkCluster = [] {
        auto c = std::make_unique<::tour::WorldPage>(nullptr);
        c->SetOfflineMode(true);
        const ::tour::WorldPageStaticMeshHandle mh = c->UploadMesh(MakeQuad());
        c->RegisterMeshUri("models/hier.gltf#mesh.0", mh);
        const int root = addNode(c->m_hierarchy, -1, 0);  // 0
        const int ph = addNode(c->m_hierarchy, root, 1);  // 1 placeholder
        const int child = addNode(c->m_hierarchy, ph, 2); // 2
        SetMesh(c->m_hierarchy, uint32_t(child), mh.index());
        ::tour::MarkSubtreeStatic(c->m_hierarchy, root);
        ::tour::recalculateGlobalTransforms(c->m_hierarchy);
        return c;
    };
    auto cook = [](::tour::WorldPage& c, std::vector<uint8_t>& img) {
        ::tour::PakWriter w;
        std::string err;
        WorldPageSerializeStats stats;
        Check(SerializeClusters({&c}, {"Hier"}, w, &stats, &err, nullptr, 0, nullptr, nullptr, 0) &&
                  err.empty(),
              "hier.serialize.ok");
        img = w.Finalize();
    };
    auto parse = [](const std::vector<uint8_t>& img,
                    std::vector<::tour::WorldPage::HierarchyInstanceRecord>& out) {
        std::string err;
        auto reader = ::tour::PakReader::Open(std::span<const uint8_t>(img), err);
        if (!reader)
            return false;
        const auto scenes = reader->BlobsOfKind(::tour::PakAssetKind::Scene);
        if (scenes.size() != 1)
            return false;
        ::tour::TransformHierarchy scene;
        std::string nameOut, perr;
        return ParseSceneBlob(reader->Payload(*scenes[0]),
                              scene,
                              nameOut,
                              nullptr,
                              perr,
                              nullptr,
                              nullptr,
                              /*wantNodeNames=*/true,
                              /*cookedStaticBvhOut=*/nullptr,
                              &out) &&
               perr.empty();
    };

    // (a) Populated: one placement record round-trips exactly through the
    // v23 section appended after the static-bvh tail.
    {
        auto c = mkCluster();
        ::tour::WorldPage::HierarchyInstanceRecord rec;
        rec.hierarchyStart = 2;
        rec.hierarchyCount = 1;
        rec.translate = glm::vec3(10.0f, 20.0f, 30.0f);
        rec.rotate = glm::vec3(90.0f, 45.0f, -15.0f);
        rec.scale = glm::vec3(2.0f, 3.0f, 4.0f);
        c->hierarchyInstances.push_back(rec);
        std::vector<uint8_t> img;
        cook(*c, img);
        std::vector<::tour::WorldPage::HierarchyInstanceRecord> out;
        Check(parse(img, out), "hier.pak.parse");
        Check(out.size() == 1, "hier.pak.count");
        if (out.size() == 1) {
            Check(out[0].hierarchyStart == 2 && out[0].hierarchyCount == 1, "hier.pak.range");
            Check(out[0].translate == glm::vec3(10.0f, 20.0f, 30.0f) &&
                      out[0].rotate == glm::vec3(90.0f, 45.0f, -15.0f) &&
                      out[0].scale == glm::vec3(2.0f, 3.0f, 4.0f),
                  "hier.pak.trs");
        }
    }
    for (uint32_t start : {0u, 2u, UINT32_MAX}) {
        auto c = mkCluster();
        c->hierarchyInstances.push_back({start, start == 2 ? 0u : 1u});
        std::vector<uint8_t> img;
        cook(*c, img);
        std::vector<::tour::WorldPage::HierarchyInstanceRecord> out;
        Check(!parse(img, out), "hier.pak.reject-invalid-range");
    }
    // (b) Absent (pre-v23 shape): a non-instanced scene writes NO section,
    // so the blob parses cleanly with an empty out — pinning the append-only
    // contract that a pre-v23 pak (physics -> static-bvh tail) is never
    // misread as an instance count.
    {
        auto c = mkCluster();
        std::vector<uint8_t> img;
        cook(*c, img);
        std::vector<::tour::WorldPage::HierarchyInstanceRecord> out;
        Check(parse(img, out), "hier.absent.parse");
        Check(out.empty(), "hier.absent.empty");
    }
}

} // namespace

int main() {
    // Unbuffered stdout: a crash mid-run must not lose the tail (PASS lines
    // name the last completed check; stderr markers below name the test).
    setvbuf(stdout, nullptr, _IONBF, 0);
    // Asserts go to stderr, not a modal dialog: a failing assert must kill
    // the run immediately in CI/redirected runs instead of hanging on a
    // window nobody can see (the CRT default pops Retry/Abort/Ignore).
#ifdef _MSC_VER
    {
        _CrtSetReportMode(_CRT_ASSERT, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_ASSERT, _CRTDBG_FILE_STDERR);
        _CrtSetReportMode(_CRT_ERROR, _CRTDBG_MODE_FILE);
        _CrtSetReportFile(_CRT_ERROR, _CRTDBG_FILE_STDERR);
    }
#endif
    // Per-test stderr markers: stdout is block-buffered when redirected, so
    // a crash mid-run loses the tail — stderr is unbuffered and names the
    // crashing test immediately.
    auto run = [](const char* name, void (*fn)()) {
        std::cerr << "[test] " << name << std::endl;
        fn();
    };
    // FIRST, before any pak CRC: the concurrent append test needs the
    // CRC table's process-wide first-use window intact (every later
    // test would initialize it single-threaded and spend the window).
    run("TestPakAppendConcurrentFirstUse", TestPakAppendConcurrentFirstUse);
    run("TestVfsNormalize", TestVfsNormalize);
    run("TestSpatialDerivativeWorldSizing", TestSpatialDerivativeWorldSizing);
    run("TestOverlayMem", TestOverlayMem);
    run("TestAssetUris", TestAssetUris);
    run("TestTextureSourceLifetime", TestTextureSourceLifetime);
    run("TestPakRoundTrip", TestPakRoundTrip);
    run("TestPakStreamingWrite", TestPakStreamingWrite);
    run("TestWorldManifestBlob", TestWorldManifestBlob);
    run("TestPakStreamingCapacity", TestPakStreamingCapacity);
    run("TestCandidateNotes", TestCandidateNotes);
    run("TestShapePakBlobs", TestShapePakBlobs);
    run("TestPakCrcCombine", TestPakCrcCombine);
    run("TestPakCrcParallel", TestPakCrcParallel);
    run("TestPakTextureDigest", TestPakTextureDigest);
    run("TestPakAppend", TestPakAppend);
    run("TestPakMalformedBounds", TestPakMalformedBounds);
    run("TestLz4Codec", TestLz4Codec);
    run("TestPakCompressedRoundTrip", TestPakCompressedRoundTrip);
    run("TestPakSmp8", TestPakSmp8);
    run("TestPakPager", TestPakPager);
    run("TestNodeSchemas", TestNodeSchemas);
    run("TestPakLayoutFingerprint", TestPakLayoutFingerprint);
    run("TestPakBackendServesTextures", TestPakBackendServesTextures);
    run("TestMeshOpt", TestMeshOpt);
    run("TestSmoothNormalRepair", TestSmoothNormalRepair);
    run("TestLodChain", TestLodChain);
    run("TestLodSelection", TestLodSelection);
    run("TestLodLightmapAudit", TestLodLightmapAudit);
    run("TestCookLodSiblingsLightmap", TestCookLodSiblingsLightmap);
    run("TestLightmapChartTable", TestLightmapChartTable);
    run("TestVertexPack", TestVertexPack);
    run("TestVertexLayoutShaderAbi", TestVertexLayoutShaderAbi);
    run("TestClusterSerializeCook", TestClusterSerializeCook);
    run("TestMultiSceneSerialize", TestMultiSceneSerialize);
    run("TestAudioSceneSection", TestAudioSceneSection);
    run("TestAudioRoomSection", TestAudioRoomSection);
    run("TestStaticBvhSection", TestStaticBvhSection);
    run("TestHierarchyInstanceSection", TestHierarchyInstanceSection);
    run("TestNodeNameStripping", TestNodeNameStripping);
    run("TestStaticSubtrees", TestStaticSubtrees);
    run("TestMeshlets", TestMeshlets);
    run("TestStaticCollapse", TestStaticCollapse);
    std::cout << g_checks - g_failures << "/" << g_checks << " checks passed\n";
    return g_failures == 0 ? 0 : 1;
}
