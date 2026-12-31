// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// streaming_tests: CPU-side tests for texture streaming (no GPU required).
//
// Covers the device-free policy math shared by the streamer and its
// demand consumers:
//   * TextureStreamer::EstimateResidentBytes (BC7 tail accounting)
//   * TextureStreamer::WantedMipForScreenCoverage / WantedMipForDistance
//     (CPU feedback heuristic)
//   * TextureStreamer::ResolveFullMip (resident-lod -> full-chain mip)
//
// Retarget/budget paths need a Vulkan device and are exercised through the
// app (ImGui stats), not here.
//
// Hand-rolled runner (no test framework dependency): each check prints
// PASS/FAIL, the process exits nonzero on any failure.

#include <Engine/Asset/ktx_write.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <ktx.h>
#include <vector>

#include "../engine/src/Renderer/ktx_initial_tail.h"
#include "../tools/pak_cooker/ecotope_collections.h"
#include <Engine/Asset/ktx_decode.h>
#include <Engine/Placement/canopy_projection.h>
#include <Engine/RHI/streaming_copy.h>
#include <Engine/Renderer/gpu_scene_texture_demand.h>
#include <Engine/Renderer/texture_streamer.h>
#include <Engine/Renderer/texture_warmup.h>

namespace {

int g_failures = 0;
int g_checks = 0;

void Check(bool cond, const char* name) {
    ++g_checks;
    if (cond) {
        std::cout << "PASS " << name << "\n";
    } else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}

void TestBiomePalette() {
    using namespace tour::worldchannels;
    EcotopeTable island;
    island.rows = {{"Meadow", 0, 0},
                   {"Heath", 255, 0},
                   {"Snow", 0, 255},
                   {"Coastal lime", 68, 0},
                   {"Copper foothills", 240, 0},
                   {"Cedar belt", 0, 185},
                   {"Frost pine", 0, 255}};
    island.foundation = {0, 1, 2};
    const EcotopeTable::Tile paint{{{6}, {255}}};
    auto bytes = island.Encode(1, 1, [&](unsigned) -> const auto& { return paint; });
    Check(EcotopeTable::DecodeRows(bytes, 1, 1) == island,
          "biome order and names survive identical channel weights");
    bool restored = false;
    auto decoded =
        EcotopeTable::Decode(bytes, 1, 1, [&](unsigned, auto tile) { restored = tile == paint; });
    Check(restored && decoded == island, "full decode retains biome paint");
    auto obsolete = bytes;
    obsolete[3] = '1';
    obsolete.erase(obsolete.begin() + 13, obsolete.begin() + 16);
    EcotopePaint index;
    bool oldFormat = false;
    try {
        index.Load(obsolete, 1, 1);
    } catch (const std::runtime_error&) {
        oldFormat = true;
    }
    Check(oldFormat, "reject ECO1 without explicit source bindings");
    EcotopeTable custom;
    Check(custom.Valid() && custom.rows.empty(), "no engine-owned biome names");
    custom.rows.emplace_back("Ash", 0, 255);
    custom.foundation[2] = 0;
    Check(custom.Valid(), "one biome can own a source component");
    custom.rows.emplace_back("Ice", 0, 255);
    EcotopeTable::Tile split{{{0}, {255}}, {{1}, {255}}, {{1}, {255}}, {{0}, {77}}};
    const EcotopeTable::Tile empty;
    auto packed =
        custom.Encode(2, 2, [&](unsigned i) -> const auto& { return i == 3 ? split : empty; });
    Check(index.Load(packed, 2, 2) == custom && index.Sample(.1f, .1f).Total() == 0 &&
              index.Sample(.5f, .5f) == split[0] && index.Sample(.8f, .5f) == split[1] &&
              index.Sample(1, 1) == split[3] && index.Sample(-1, 0).Total() == 0,
          "same blend retains distinct IDs and partial coverage across tile boundaries");
    packed[15] = 2;
    bool badBinding = false;
    try {
        index.Load(packed, 2, 2);
    } catch (const std::runtime_error&) {
        badBinding = true;
    }
    Check(badBinding, "reject a missing foundation row");
    const std::string longest(255, 'x');
    auto& row = island.rows.back();
    Check(row.SetName(longest) && !row.SetName(longest + "x") && row.Name() == longest,
          "accept 255 name bytes and reject overflow without truncation");
    const auto renamed = island.Encode(1, 1, [&](unsigned) -> const auto& { return paint; });
    Check(EcotopeTable::DecodeRows(renamed, 1, 1) == island, "round-trip a full-length biome name");
    Check(!row.SetName("") && !row.SetName("bad\nname") &&
              !row.SetName(std::string_view("a\0b", 3)),
          "reject empty names, newlines and embedded nulls");
    bytes.resize(18);
    bool rejected = false;
    try {
        EcotopeTable::DecodeRows(bytes, 1, 1);
    } catch (const std::runtime_error&) {
        rejected = true;
    }
    Check(rejected, "reject truncated biome names");
}

void TestEcotopeCollections() {
    using tour::TextureStreamer;
    const auto shares = TextureStreamer::InitialShares(1000, 10, {220, 10, 30, 240});
    Check(shares.opacity >= 240 && shares.tail * 6 + 500 <= 1000,
          "small masks leave enough space for full canopy alpha");
    const auto tight = TextureStreamer::InitialShares(1000, 10, {900, 20, 900});
    Check(tight.opacity == 240 && tight.tail * 7 + 500 <= 1000, "bound large mask admission");
    Check(TextureStreamer::InitialShares(1000, 10, {}).tail == 100, "ordinary tails unchanged");
    const auto spare = TextureStreamer::InitialShares(1000, 10, {600, 100}, 200);
    Check(spare.opacity >= 600 && spare.tail * 8 + 700 <= 1000, "reuse surplus tail budget");
    using namespace tour::worldchannels;
    using Kind = EcotopeCollections::Kind;
    EcotopeTable table;
    table.rows = {
        {"Blue owner", 0, 255}, {"Other", 0, 0}, {"Ridge", 255, 0}, {"Ash", 0, 0}, {"Ice", 0, 255}};
    table.foundation = {1, 2, 0};
    const uint8_t mask[] = {0, 0, 255, 255};
    EcotopeTable::Tile paint{{{3, 4, 0, 0}, {128, 127, 0, 0}}};
    Check(terraincook::ContributingRows(mask, paint, table) == 24, "both painted IDs, no base");
    --paint[0].weight[0];
    Check(terraincook::ContributingRows(mask, paint, table) == 25,
          "partial paint keeps mapped row");
    Check(terraincook::ContributingRows(mask, {}, table) == 1, "unpainted blue uses row zero");

    EcotopeCollections c;
    c.tiles.resize(64);
    c.tiles[0].rows = 24;
    c.tiles[1].rows = 16;
    c.tiles[3].rows = 8;
    c.assets = {{Kind::Mesh, "oak"},
                {Kind::Texture, "leaves"},
                {Kind::Lod, "oak/lod1"},
                {Kind::Mesh, "birch"}};
    const std::map<std::string, terraincook::EcotopePrototype> prototypes{
        {"oak", {{0, 1, 2}, {0, 1}}}, {"birch", {{1, 3}, {0, 3}}}};
    terraincook::ApplyEcotopeRules(
        c,
        "ecotopes1\nrule \"Canopy\" 3 4\nplaced \"oak\"\nrule \"Trees\" 3\ncanopy \"birch\"\n",
        5,
        prototypes);
    const auto bytes = c.Encode();
    auto d = EcotopeCollections::Decode(bytes, 64);
    Check(d.canopy == std::vector<uint32_t>{3}, "bind the mesh, never its first texture");
    Check(d.Encode() == bytes && d.tiles[0].assets.size() == 4 && d.tiles[0].rules.size() == 2 &&
              d.tiles[1].assets.size() == 3 && d.tiles[3].assets.size() == 2,
          "placed bounds, scatter, shared texture and LOD");
    auto rejects = [](auto action) {
        try {
            action();
        } catch (const std::runtime_error&) {
            return true;
        }
        return false;
    };
    Check(rejects([&] { EcotopeCollections::Decode(bytes, 9); }) && rejects([&] {
              EcotopeCollections::Decode(std::span(bytes).first(bytes.size() - 1), 64);
          }),
          "reject mismatched or truncated collections");
    {
        const auto cook = [&](std::string mix) {
            EcotopeCollections forest;
            forest.assets = c.assets;
            forest.tiles.resize(2);
            forest.tiles[0].rows = 24;
            forest.tiles[1].rows = 8;
            std::vector<EcotopeTable::Tile> cover(2);
            cover[0].resize(256 * 256);
            cover[0][0] = {{3}, {80}};
            cover[0][1] = {{4}, {80}};
            cover[0][8] = {{3}, {100}};
            cover[0][256 * 8] = {{4}, {1}};
            terraincook::ApplyEcotopeRules(
                forest,
                "ecotopes1\nrule Forest 3 4\ncanopy oak\ncanopy birch\n" + mix,
                5,
                prototypes,
                cover);
            return forest;
        };
        auto forest = cook("canopyMix 3 50 7 0\ncanopyMix 4 200 0 1\n");
        auto data = forest.Encode();
        auto roundtrip = EcotopeCollections::Decode(data, 2);
        const auto& grid = roundtrip.tiles[0].stands;
        Check(roundtrip.Encode() == data && grid.size() == EcotopeCollections::StandCount &&
                  grid[0] == (125u << 24 | 7u | 7u << 3) && grid[1] == (50u << 24 | 7u) &&
                  grid[EcotopeCollections::StandSide] == (200u << 24 | 7u << 3) && grid[2] == 0 &&
                  roundtrip.tiles[1].stands.empty(),
              "canopy mix normalises palette votes, preserves tint and skips empty tiles");
        tour::CanopyProjection projection;
        projection.species[0] = {1.f, 4.f};
        projection.species[1] = {3.f, 2.f};
        projection.count = 2;
        roundtrip.tiles.resize(4);
        roundtrip.tiles[2].stands.assign(EcotopeCollections::StandCount, 3u | (1u << 3));
        const auto cover = projection.Bake(roundtrip, 2);
        const auto areaAt = [&](size_t x, size_t z, float overhead, float side) {
            const size_t i = 2 * (z * cover.width + x);
            return i + 1 < cover.rg.size() &&
                   std::abs(cover.rg[i] * cover.range / 255.f - overhead) < .008f &&
                   std::abs(cover.rg[i + 1] * cover.range / 255.f - side) < .008f;
        };
        Check(cover.width == 64 && cover.range == 4.f && areaAt(0, 0, 2.f, 3.f) &&
                  areaAt(1, 0, 1.f, 4.f) && areaAt(0, 1, 3.f, 2.f) && areaAt(2, 0, 2.f, 3.f) &&
                  areaAt(33, 2, 2.f, 3.f) && areaAt(10, 32, 1.5f, 3.5f),
              "canopy projection tracks species, empty stands and unpainted blocks");
        for (uint32_t id = 0; id < 4; ++id) {
            const auto part = projection.Bake(roundtrip, 2, id);
            bool matches = part.width == 32 && part.range == cover.range;
            for (uint32_t row = 0; matches && row < part.width; ++row) {
                auto src = part.rg.begin() + row * 64;
                auto offset = ((id / 2 * 32 + row) * cover.width + id % 2 * 32) * 2;
                matches &= std::equal(src, src + 64, cover.rg.begin() + offset);
            }
            Check(matches, "one painted cover tile is byte-identical to the full atlas");
        }
        Check(projection.Bake(roundtrip, 2, 4).rg.empty(), "reject out-of-range cover tile");
        roundtrip.tiles[2].stands.pop_back();
        Check(projection.Bake(roundtrip, 2).rg.empty(), "reject malformed stand dimensions");
        roundtrip.tiles[2].stands.clear();
        roundtrip.tiles[0].stands.clear();
        Check(projection.Bake(roundtrip, 2).rg.empty(), "no cover atlas for a uniform palette");
        const auto erased = projection.Bake(roundtrip, 2, 0);
        Check(erased.width == 32 && erased.rg[0] == 128 && erased.rg[1] == 191,
              "erasing the last painted stand restores the palette mean");
        Check(rejects([&] { cook("canopyMix 3 80 1"); }) &&
                  rejects([&] { cook("canopyMix 3 80 1 4 7"); }) &&
                  rejects([&] { cook("canopyMix 3 80 8 0"); }) &&
                  rejects([&] { cook("canopyMix 3 256 7 0"); }) &&
                  rejects([&] { cook("canopyMix 0 0 0 1"); }) &&
                  rejects([&] { cook("canopyMix 3 0 0 0"); }) &&
                  rejects([&] { cook("canopyMix 3 80 1 2\ncanopyMix 3 70 7 0"); }),
              "canopy mix rejects malformed, mismatched and duplicate recipes");
        data[data.size() - 4] = 64;
        Check(rejects([&] { EcotopeCollections::Decode(data, 2); }),
              "canopy mix rejects weights for unknown prototypes");
        data.pop_back();
        Check(rejects([&] { EcotopeCollections::Decode(data, 2); }),
              "canopy mix rejects truncated stand grids");
    }
    {
        EcotopeCollections lods;
        lods.assets = c.assets;
        lods.tiles.resize(2);
        lods.tiles[0].rows = 8;
        lods.tiles[1].rows = 2;
        terraincook::ApplyEcotopeRules(
            lods, "ecotopes1\nrule Forest 3\ncanopy birch birch oak\n", 5, prototypes);
        auto encoded = lods.Encode();
        auto decoded = EcotopeCollections::Decode(encoded, 2);
        Check(decoded.canopy == std::vector<uint32_t>{3} &&
                  decoded.canopyReduced == decoded.canopy &&
                  decoded.canopyOctahedral == std::vector<uint32_t>{0} &&
                  decoded.tiles[0].assets.size() == 4 && decoded.tiles[1].assets.empty(),
              "canopy LODs stream together without changing species");
        lods.tiles[0].assets = {0, 1, 3};
        terraincook::CompactEcotopeAssets(lods);
        Check(lods.canopy.front() == 2 && lods.canopyReduced.front() == 2 &&
                  lods.canopyOctahedral.front() == 0,
              "remap all canopy tiers when dropping unrelated scene assets");
        encoded.resize(encoded.size() - 1);
        Check(rejects([&] { EcotopeCollections::Decode(encoded, 2); }),
              "reject truncated canopy LODs");
        Check(rejects([&] {
                  terraincook::ApplyEcotopeRules(
                      lods, "ecotopes1\nrule Forest 3\ncanopy oak birch\n", 5, prototypes);
              }),
              "reject incomplete LOD pair");
    }
    c.canopy.push_back(3);
    Check(rejects([&] { EcotopeCollections::Decode(c.Encode(), 64); }), "reject duplicate species");
    c.canopy.back() = 1;
    Check(rejects([&] { EcotopeCollections::Decode(c.Encode(), 64); }), "reject texture as mesh");
    c.canopy.pop_back();
    c.tiles[0].assets.push_back(4);
    Check(rejects([&] { EcotopeCollections::Decode(c.Encode(), 64); }), "reject invalid asset ID");
    Check(rejects([&] {
              terraincook::ApplyEcotopeRules(c, "ecotopes1\nrule x 5\nplaced oak", 5, prototypes);
          }) &&
              rejects([&] {
                  terraincook::ApplyEcotopeRules(
                      c, "ecotopes1\nrule x 3\nplaced missing", 5, prototypes);
              }),
          "reject unknown rows and prototypes");

    EcotopeResidency r;
    Check(r.Update(d, 8, .5, .5) && r.active.size() == 4 && r.refs[1] == 2,
          "neighbor collection acquires shared texture once");
    Check(!r.Update(d, 8, .51, .5), "stationary eye");
    Check(r.Update(d, 8, 1.25, .5, 1) && r.refs[1] == 3, "velocity lead");
    Check(!r.Update(d, 8, 1.6, .5) && r.refs[1] == 3, "exit hysteresis");
    Check(r.Update(d, 8, 3.75, .5) && r.refs[1] == 1 && r.acquired == 4 && r.released == 2,
          "moving past two tiles keeps shared texture and drops unused assets");
    Check(r.Update(d, 8, -20, .5) && r.active.empty() && r.acquired == r.released,
          "outside world drains collection demand");
}

void TestStreamingCopyBudget() {
    constexpr uint64_t mib = 1024 * 1024;
    smvk::StreamingCopyBudget budget{12 * mib, 12 * mib};
    Check(budget.rows(4096 * 4, 4096, 1) == 768, "4K RGBA uploads span frames");
    budget.charge(10 * mib);
    Check(budget.rows(4096 * 4, 4096, 1) == 128, "warmup shares remaining bytes");
    Check(budget.rows(4096 * 4, 4096, 0) == 0, "whole-level queue defers on a busy frame");
    budget.charge(2 * mib);
    Check(!budget.rows(4, 1, 1), "exhausted frame cannot stage another row");
    budget = {1024, 1024};
    Check(budget.rows(16, 5, 4) == 5, "unaligned last block row is legal at the edge");
    Check(budget.rows(80, 16, 8) == 8, "queue granularity rounds down");
    Check(budget.rows(2048, 16, 2) == 2, "indivisible unit makes progress once");
    budget.charge(4096);
    Check(budget.remaining == 0, "indivisible unit saturates without underflow");
    budget = {0, 0};
    Check(!budget.rows(16, 1, 0), "zero budget pauses copies");
}

void TestResidentBytes() {
    using tour::TextureStreamer;
    // BC7: 16 bytes per 4x4 block.
    Check(TextureStreamer::EstimateResidentBytes(4, 4, 0, 1) == 16u,
          "resident: single 4x4 block is 16B");
    Check(TextureStreamer::EstimateResidentBytes(8, 8, 0, 1) == 64u,
          "resident: 8x8 is 4 blocks = 64B");
    // Non-multiple dims round up to whole blocks: 5x5 -> 2x2 blocks.
    Check(TextureStreamer::EstimateResidentBytes(5, 5, 0, 1) == 64u,
          "resident: 5x5 rounds up to 2x2 blocks");
    // Array layers multiply.
    Check(TextureStreamer::EstimateResidentBytes(4, 4, 0, 1, 6) == 96u,
          "resident: 6 layers multiply bytes");
    // Tail is dominated by its largest level: 256px tail << 4K full.
    const uint64_t full = TextureStreamer::EstimateResidentBytes(4096, 4096, 0, 13);
    const uint64_t tail = TextureStreamer::EstimateResidentBytes(4096, 4096, 4, 9);
    Check(full > 16ull * 1024 * 1024 && full < 24ull * 1024 * 1024,
          "resident: 4K BC7 full chain is ~21MB");
    Check(tail < full / 32, "resident: 256px-capped tail is <1/32 of full");
    // Full chain == sum of per-level estimates (partition check).
    uint64_t sum = 0;
    for (uint32_t m = 0; m < 13; ++m)
        sum += TextureStreamer::EstimateResidentBytes(4096, 4096, m, 1);
    Check(sum == full, "resident: chain equals sum of levels");
    // firstMip past the 1x1 level still counts the 1x1 block.
    Check(TextureStreamer::EstimateResidentBytes(1024, 1024, 10, 1) == 16u,
          "resident: 1x1 tail mip is one block");
}

void TestNativeMipTails() {
    using tour::TextureStreamer;
    constexpr uint64_t mib = 1024 * 1024;
    for (uint32_t format : {37u, 43u, 145u}) { // RGBA8 UNORM, RGBA8 SRGB, BC7 UNORM
        ktxTextureCreateInfo ci{};
        ci.vkFormat = format;
        ci.baseWidth = ci.baseHeight = 4096;
        ci.baseDepth = 1;
        ci.numDimensions = 2;
        ci.numLevels = 13;
        ci.numFaces = 1;
        ci.numLayers = 2;
        ci.isArray = KTX_TRUE;
        ktxTexture2* texture = nullptr;
        const auto result = ktxTexture2_Create(&ci, KTX_TEXTURE_CREATE_NO_STORAGE, &texture);
        Check(result == KTX_SUCCESS && texture, "mip budget: create KTX layout");
        if (!texture)
            continue;
        const auto tails = TextureStreamer::MipTails::FromKtx(*texture);
        ktxTexture2_Destroy(texture);
        const uint64_t top = (format == 145u ? 16 : 64) * mib * 2;
        Check(tails.bytes[0] - tails.bytes[1] == top, "mip budget: native top level x layers");
        Check(tails.bytes[12] == (format == 145u ? 32 : 8), "mip budget: minimum block");
        Check(tails.Fit(1, 0, top - 1) == 1, "mip budget: no retry when one byte short");
        Check(tails.Fit(1, 0, top) == 0, "mip budget: promote on exact fit");
        Check(tails.Fit(13, 0, tails.bytes[2]) == 2, "mip budget: initial share fits tail");
    }
}

void TestInitialTail() {
    using namespace tour::streaming;
    using Tails = tour::TextureStreamer::MipTails;
    for (uint32_t format : {37u, 43u, 145u}) {
        ktxTextureCreateInfo ci{};
        ci.vkFormat = format;
        ci.baseWidth = 129;
        ci.baseHeight = 63;
        ci.baseDepth = ci.numLayers = ci.numFaces = 1;
        ci.numDimensions = 2;
        ci.numLevels = 8;
        ktxTexture2* raw{};
        if (ktxTexture2_Create(&ci, KTX_TEXTURE_CREATE_ALLOC_STORAGE, &raw) != KTX_SUCCESS) {
            Check(false, "initial tail fixture");
            return;
        }
        KtxImage original(raw);
        for (size_t i = 0; i < raw->dataSize; ++i)
            raw->pData[i] = uint8_t(i * 17 + i / 233);
        Check(!ReadInitialTail(*raw, 1), "initial tail leaves uncompressed data alone");
        if (ktxTexture2_DeflateZstd(raw, 3) != KTX_SUCCESS) {
            Check(false, "initial tail fixture compression");
            return;
        }
        std::vector<uint8_t> encoded;
        if (!tour::WriteKtx2Blob(*raw, encoded)) {
            Check(false, "initial tail fixture encoding");
            return;
        }
        auto* data = encoded.data();
        const auto bytes = encoded.size();
        auto read = [&](auto flags) -> KtxImage {
            ktxTexture2* image{};
            if (!tour::IsKtx2Magic(data, bytes) ||
                ktxTexture2_CreateFromMemory(data, bytes, flags, &image) != KTX_SUCCESS)
                return {};
            return KtxImage(image);
        };
        auto full = read(KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT);
        if (!full) {
            Check(false, "initial tail reference");
            return;
        }
        const auto all = Tails::FromKtx(*full);
        for (uint32_t first : {1u, 2u, 4u, 7u}) {
            auto source = read(KTX_TEXTURE_CREATE_NO_FLAGS);
            if (!source) {
                Check(false, "initial tail header");
                return;
            }
            Check(!ReadInitialTail(*source, 0) && !ReadInitialTail(*source, ci.numLevels),
                  "initial tail declines a full or empty chain");
            auto tail = ReadInitialTail(*source, first);
            if (!tail) {
                Check(false, "initial tail loads native Zstd levels");
                continue;
            }
            const auto part = Tails::FromKtx(*tail);
            bool same = tail->numLevels == ci.numLevels - first && tail->vkFormat == format &&
                        ktxTexture2_GetTransferFunction_e(tail.get()) ==
                            ktxTexture2_GetTransferFunction_e(full.get()) &&
                        Tails::FromKtx(*source).bytes == all.bytes;
            for (uint32_t l = 0; same && l < tail->numLevels; ++l) {
                ktx_size_t f{}, t{};
                const auto n = ktxTexture_GetImageSize(ktxTexture(full.get()), l + first);
                same = part.bytes[l] == all.bytes[l + first] &&
                       ktxTexture_GetImageSize(ktxTexture(tail.get()), l) == n &&
                       ktxTexture2_GetImageOffset(full.get(), l + first, 0, 0, &f) == KTX_SUCCESS &&
                       ktxTexture2_GetImageOffset(tail.get(), l, 0, 0, &t) == KTX_SUCCESS &&
                       !std::memcmp(full->pData + f, tail->pData + t, n);
            }
            Check(same, "initial tail matches full decode bytes, transfer, dimensions and budget");
        }
        // The serialized Zstd payload starts with the smallest mip. Damage its
        // frame header while keeping the KTX index intact.
        const auto start = std::search(data, data + bytes, raw->pData, raw->pData + raw->dataSize);
        if (start == data + bytes) {
            Check(false, "initial tail fixture payload");
            return;
        }
        *start ^= 0xff;
        auto corrupt = read(KTX_TEXTURE_CREATE_NO_FLAGS);
        Check(corrupt && !ReadInitialTail(*corrupt, 3) &&
                  !read(KTX_TEXTURE_CREATE_LOAD_IMAGE_DATA_BIT),
              "initial tail and full decode reject a damaged resident level");
    }
}

void TestFutureView() {
    tour::TextureWarmup shot;
    glm::mat4 view(1);
    view[3].x = -4;
    Check(shot.Start(view, 1.0f, 3), "warm.view");
    glm::mat4 model(1);
    const auto coverage = [&] {
        return shot.Coverage(model, {-0.25f, -0.5f, 0.25f}, {0.25f, 0.5f, 0.75f}, 1600, 900);
    };
    Check(coverage() == 0, "warm.outside-future-shot");
    model[3].x = 4;
    Check(coverage() == 450, "warm.transformed-coverage");
    model[0].x = 2;
    Check(coverage() == 800, "warm.nonuniform-scale");
    model[3].z = -1;
    Check(coverage() == 0, "warm.behind-depth-range");
    model[3].z = 1;
    Check(coverage() == 0, "warm.beyond-depth-range");
    model[3].z = 0;
    view[2].w = 1;
    view[3].w = -0.25f;
    view[2].z = 0;
    view[3].z = 0.125f;
    Check(shot.Start(view, 1.0f, 1) && coverage() == 1600, "warm.eye-crossing");
}

void TestWantedMipCoverage() {
    using tour::TextureStreamer;
    constexpr uint32_t kMips = 12; // 4K chain
    // 1:1 coverage wants full res.
    Check(TextureStreamer::WantedMipForScreenCoverage(kMips, 4096, 4096.0f, 0.0f) == 0u,
          "wanted: 1:1 coverage asks mip 0");
    // Quarter coverage (each axis /2... area /4 with same aspect) -> mip 2.
    Check(TextureStreamer::WantedMipForScreenCoverage(kMips, 4096, 1024.0f, 0.0f) == 2u,
          "wanted: 1024px coverage of 4K asks mip 2");
    // Sub-texel coverage clamps to the tail.
    Check(TextureStreamer::WantedMipForScreenCoverage(kMips, 4096, 0.5f, 0.0f) == kMips - 1,
          "wanted: tiny coverage clamps to tail mip");
    // Oversampling clamps to mip 0, never negative.
    Check(TextureStreamer::WantedMipForScreenCoverage(kMips, 256, 8192.0f, 0.0f) == 0u,
          "wanted: huge coverage clamps to mip 0");
    // Negative bias sharpens by one.
    Check(TextureStreamer::WantedMipForScreenCoverage(kMips, 4096, 1024.0f, -1.0f) == 1u,
          "wanted: -1 bias sharpens one mip");
    // Degenerate chain: single mip always wants 0.
    Check(TextureStreamer::WantedMipForScreenCoverage(1, 4, 1.0f, 0.0f) == 0u,
          "wanted: single-mip texture always asks mip 0");
}

void TestWantedMipDistance() {
    using tour::TextureStreamer;
    constexpr uint32_t kMips = 12;
    constexpr float kH = 1080.0f;
    constexpr float kFov = 1.0471976f; // 60 deg
    // Monotonic: farther never asks sharper.
    uint32_t prev = 0;
    bool monotonic = true;
    for (float d = 0.5f; d < 200.0f; d *= 1.5f) {
        const uint32_t m =
            TextureStreamer::WantedMipForDistance(kMips, 4096, d, kH, kFov, 2.0f, 0.0f);
        if (m < prev)
            monotonic = false;
        prev = m;
    }
    Check(monotonic, "wanted: distance demand is monotonic");
    // Point blank with a 2 m object on a 1080p/60deg view: the 4K texture
    // covers ~810px -> mip ceil(log2(4096/810)) = 3.
    Check(TextureStreamer::WantedMipForDistance(kMips, 4096, 2.0f, kH, kFov, 2.0f, 0.0f) == 3u,
          "wanted: 2m object at 2m asks mip 3");
    // Far away decays to the tail.
    Check(TextureStreamer::WantedMipForDistance(kMips, 4096, 500.0f, kH, kFov, 2.0f, 0.0f) ==
              kMips - 1,
          "wanted: distant object decays to tail");
    // Bigger world size sharpens (more texels on screen).
    const uint32_t small =
        TextureStreamer::WantedMipForDistance(kMips, 4096, 5.0f, kH, kFov, 1.0f, 0.0f);
    const uint32_t big =
        TextureStreamer::WantedMipForDistance(kMips, 4096, 5.0f, kH, kFov, 8.0f, 0.0f);
    Check(big < small, "wanted: larger world size asks sharper");
}

void TestDemandBlocks() {
    using namespace tour::gpu_scene;
    Table<Instance, 2> rows;
    TextureFootprints footprints;
    const auto origin = glm::dvec3(1.e9, 0., -1.e9);
    const auto eye = tour::SplitDoubleFloat(origin);
    const glm::vec3 forward{0, 0, -1};
    std::array<Handle<Instance>, 99> ids{};
    Instance item;
    item.refs.z = 0;
    for (size_t i = 0; i < ids.size(); ++i) {
        item.worldPosition = tour::SplitDoubleFloat(origin + glm::dvec3(0, 0, i < 32 ? -12 : -56));
        item.localSphere = {0, 0, 0, 2};
        ids[i] = rows.Insert(item);
    }
    const auto publish = [&](uint32_t flight) {
        footprints.Sync(rows, flight);
        Check(rows.Publish(flight, false, [](size_t, const void*, size_t) { return true; }),
              "demand blocks: drain pending flight");
    };
    publish(0);
    publish(1);
    Check(MaterialDistance::BaseColourDistance(8.f, false, false) == 8.f &&
              MaterialDistance::BaseColourDistance(8.f, false, true) == 8.f &&
              MaterialDistance::BaseColourDistance(8.f, true, false) == 2.f &&
              MaterialDistance::BaseColourDistance(8.f, true, true) == 1.f,
          "demand: protect cutout coverage while preserving opaque materials");
    std::array<MaterialDistance, 2> dist{};
    footprints.Resolve(eye, forward, dist);
    Check(dist[0].pivot2 == 144 && dist[0].radii2 == 36 && std::isinf(dist[1].pivot2),
          "demand blocks: nearest of three full runs and tail");
    dist[0].pivot2 = dist[1].pivot2 = 0;
    footprints.Resolve(eye, forward, dist);
    Check(dist[0].pivot2 == 144 && std::isinf(dist[1].pivot2),
          "demand blocks: cached minima exclude transient placement contributions");

    // A far pivot in a previously skipped run can win by centre or radius.
    // These edits share a block and are all in the low half at this origin.
    item.localSphere.z = 50;
    Check(rows.Update(ids[55], item), "demand blocks: offset sphere");
    item.localSphere = {0, 0, 0, 14};
    Check(rows.Update(ids[43], item), "demand blocks: scaled sphere");
    publish(0);
    footprints.Resolve(eye, forward, dist);
    Check(dist[0].pivot2 == 144 && dist[0].radii2 == 9,
          "demand blocks: unchanged camera sees new centre minimum");
    footprints.Resolve(eye, -forward, dist);
    Check(dist[0].pivot2 == 144 && std::isinf(dist[0].radii2),
          "demand blocks: rotation rechecks the front hemisphere");
    const auto moved = tour::SplitDoubleFloat(origin + glm::dvec3(0, 0, -3));
    footprints.Resolve(moved, forward, dist);
    Check(dist[0].pivot2 == 81 && dist[0].radii2 == 2.25f,
          "demand blocks: sub-ULP camera move changes both minima");
    Check(rows.Erase(ids[55]), "demand blocks: remove centre winner");
    publish(1);
    footprints.Resolve(eye, forward, dist);
    Check(dist[0].radii2 == 16, "demand blocks: second flight sees remaining sphere");

    item.refs.z = 1;
    item.localSphere.w = 1;
    item.worldPosition = tour::SplitDoubleFloat(origin + glm::dvec3(0, 0, -2));
    const auto reused = rows.Insert(item);
    Check(reused.slot == ids[55].slot, "demand blocks: reuse tombstone");
    item.refs.z = 0;
    item.worldPosition = tour::SplitDoubleFloat(origin + glm::dvec3(0, 0, -1));
    Check(rows.Update(ids[98], item), "demand blocks: tail edit");
    publish(0);
    footprints.Resolve(eye, forward, std::span(dist).first(1));
    Check(dist[0].pivot2 == 1, "demand blocks: process partial final run");
    footprints.Resolve(eye, forward, dist);
    Check(dist[1].pivot2 == 4 && dist[0].radii2 == 16,
          "demand blocks: material count and mixed runs invalidate old results");
    dist[1].pivot2 = 0;
    footprints.Accumulate(eye, forward, dist);
    Check(dist[1].pivot2 == 0, "demand blocks: reduction retains seeded minima");
}

void TestInstanceDemand() {
    using namespace tour::gpu_scene;
    const auto origin = glm::dvec3(1.e9, 0., -1.e9);
    const auto eye = tour::SplitDoubleFloat(origin);
    Instance item;
    item.worldPosition = tour::SplitDoubleFloat(origin + glm::dvec3(0., 0., -30.));
    Table<Instance, 2> rows;
    TextureFootprints footprints;
    item.refs.z = 0;
    const auto id = rows.Insert(item);
    const auto publish = [&](uint32_t flight) {
        footprints.Sync(rows, flight);
        Check(rows.Publish(flight, false, [](size_t, const void*, size_t) { return true; }),
              "demand: publisher can drain after sync");
    };
    const auto distance = [&](uint32_t material, const tour::DoubleFloat3& view) {
        std::array<MaterialDistance, 2> distances{};
        footprints.Accumulate(view, {0, 0, -1}, distances);
        return distances[material].Metres();
    };
    const auto dist2 = [&] {
        Check(rows.Update(id, item), "demand: update transform");
        publish(0);
        const float m = distance(0, eye);
        return m * m;
    };
    Check(dist2() == 900.f, "demand: split origin without bounds");
    item.localSphere = {0.f, 0.f, 0.f, .25f};
    Check(dist2() == 900.f, "demand: retain small cutout detail");
    item.basisX.x = -40.f;
    Check(dist2() == 4.f, "demand: 20 m wide instance at 30 m");
    item.localSphere.z = 10.f;
    Check(dist2() == 1.f, "demand: displaced mesh centre");
    item.localSphere.z = 21.f;
    Check(dist2() == 0.f, "demand: inside mesh bounds");
    item.localSphere.z = 50.f;
    Check(dist2() == 900.f, "demand: no extra pressure behind the camera");
    item.localSphere.w = -1.f;
    Check(dist2() == 900.f, "demand: invalid radius keeps distance fallback");

    // Keep an unrelated, nearer pivot. The large sphere wins from the
    // original camera, then loses after a camera move. Exercise partial
    // updates, tombstones and reuse across two independent flight logs.
    Instance small;
    small.refs.z = 0;
    small.worldPosition = tour::SplitDoubleFloat(origin + glm::dvec3(0., 0., -5.));
    const auto smallId = rows.Insert(small);
    for (unsigned i = 0; i < 6; ++i)
        Check(bool(rows.Insert(Instance{})), "demand: skip out-of-range material");
    publish(0);
    publish(1);
    Check(distance(0, eye) == 5.f, "demand: second pivot");
    item.localSphere = {0, 0, 0, .25f};
    Check(rows.Update(id, item), "demand: change one of eight rows");
    publish(0);
    Check(distance(0, eye) == 2.f, "demand: reduce projected sizes across meshes");
    Check(distance(0, small.worldPosition) == 0.f, "demand: next camera uses cached transforms");
    Check(rows.Erase(id), "demand: retire large sphere");
    publish(1);
    Check(distance(0, eye) == 5.f, "demand: drop retired projection");
    item.refs.z = 1;
    const auto reused = rows.Insert(item);
    Check(reused.slot == id.slot && reused.generation != id.generation, "demand: slot recycled");
    publish(0);
    Check(distance(0, eye) == 5.f && distance(1, eye) == 2.f, "demand: new slot material");
    Check(rows.Erase(smallId), "demand: retire last use");
    publish(1);
    Check(std::isinf(distance(0, eye)), "demand: unused material has no distance");

    tour::TextureMipDemand demand;
    demand.Decay(10, 4, 9);
    Check(demand.desiredBase == 9, "demand: unrequested floor");
    demand.Request(2, 11, 4);
    demand.Request(0, 11, 4);
    demand.Request(3, 11, 4);
    Check(demand.desiredBase == 0, "demand: sharpest caller wins");
    for (uint32_t t = 12; t <= 15; ++t)
        demand.Request(5, t, 4);
    Check(demand.desiredBase == 0, "demand: hold a recent sharp request");
    demand.Request(4, 16, 4);
    Check(demand.desiredBase == 4, "demand: distant traffic releases old close-up");
    demand.Decay(20, 4, 9);
    Check(demand.desiredBase == 4, "demand: intermittent feedback");
    demand.Decay(21, 4, 9);
    Check(demand.desiredBase == 9, "demand: idle floor");
    demand.Request(1, UINT32_MAX - 1, 4);
    demand.Request(3, 2, 4);
    Check(demand.desiredBase == 1, "demand: hold across frame wrap");
    demand.Request(3, 3, 4);
    Check(demand.desiredBase == 3, "demand: release across frame wrap");
}

void TestAdmission() {
    using tour::TextureStreamer;
    const auto extra = TextureStreamer::EstimateResidentBytes(1024, 512, 1, 2, 6);
    Check(TextureStreamer::AffordableBase(1024, 512, 6, 3, 0, extra) == 1, "partial upgrade fits");
    Check(TextureStreamer::AffordableBase(1024, 512, 6, 3, 0, extra - 1) == 2, "one byte short");
    // 265 Bistro textures in a 128 MiB pool. The initial allocation has no
    // existing tail, so charge all levels before admitting the next job.
    const uint64_t share = (112ull << 20) / 265;
    const auto tail = TextureStreamer::AffordableBase(1024, 1024, 1, 11, 0, share);
    Check(tail == 1 && TextureStreamer::EstimateResidentBytes(1024, 1024, tail, 11 - tail) <= share,
          "parallel startup leaves room for all incoming tails");
    Check(TextureStreamer::AffordableBase(1024, 512, 6, 3, 0, 0) == 3, "full pool");
    Check(TextureStreamer::AffordableBase(1024, 512, 6, 3, 2, extra) == 2, "stop at demand");
}

void TestResolveFullMip() {
    using tour::TextureStreamer;
    // Resident level r == full-chain mip residentBase + r.
    Check(TextureStreamer::ResolveFullMip(4, 13, 0) == 4u,
          "resolve: sharpest resident lod maps to residentBase");
    Check(TextureStreamer::ResolveFullMip(4, 13, 3) == 7u, "resolve: lod adds onto residentBase");
    // Clamps to the tail: reports past the end stay resident.
    Check(TextureStreamer::ResolveFullMip(10, 13, 9) == 12u,
          "resolve: overshoot clamps to tail mip");
    Check(TextureStreamer::ResolveFullMip(0, 13, 0) == 0u,
          "resolve: full-resident texture asks mip 0");
    Check(TextureStreamer::ResolveFullMip(0, 1, 5) == 0u,
          "resolve: single-mip texture always asks mip 0");
}

} // namespace

int main() {
    TestBiomePalette();
    TestEcotopeCollections();
    TestStreamingCopyBudget();
    TestResidentBytes();
    TestNativeMipTails();
    TestInitialTail();
    TestInstanceDemand();
    TestDemandBlocks();
    TestAdmission();
    TestFutureView();
    TestWantedMipCoverage();
    TestWantedMipDistance();
    TestResolveFullMip();
    std::cout << g_checks - g_failures << "/" << g_checks << " streaming checks passed\n";
    return g_failures == 0 ? 0 : 1;
}
