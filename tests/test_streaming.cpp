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

#include <cmath>
#include <cstdint>
#include <iostream>
#include <ktx.h>

#include "../tools/pak_cooker/ecotope_collections.h"
#include <Engine/RHI/streaming_copy.h>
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
    const uint8_t mask[] = {0, 0, 255, 255};
    EcotopeTable::Tile paint{{{3, 4, 0, 0}, {128, 127, 0, 0}}};
    Check(terraincook::ContributingRows(mask, paint) == 24, "both painted IDs, no base");
    --paint[0].weight[0];
    Check(terraincook::ContributingRows(mask, paint) == 28, "partial paint keeps base ID");
    Check(terraincook::ContributingRows(mask, {}) == 4, "unpainted wetland");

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
    TestEcotopeCollections();
    TestStreamingCopyBudget();
    TestResidentBytes();
    TestNativeMipTails();
    TestAdmission();
    TestFutureView();
    TestWantedMipCoverage();
    TestWantedMipDistance();
    TestResolveFullMip();
    std::cout << g_checks - g_failures << "/" << g_checks << " streaming checks passed\n";
    return g_failures == 0 ? 0 : 1;
}
