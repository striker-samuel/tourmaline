// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT
#include "../engine/shaders/placement_shared.hlsl.h"
#include "../engine/shaders/vegetation_bounds.hlsli"
#include <Engine/Placement/placement_replay.h>
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>

namespace {
void Check(bool ok, const char* label) {
    if (!ok) {
        std::fprintf(stderr, "%s failed\n", label);
        std::abort();
    }
}

static void TestPermanentCanopyBounds() {
    using namespace tour::placement_shared;
    Check(PermanentCanopyPadding(2.f, .5f) == .25f, "canopy.high-branch-wind");
    Check(PermanentCanopyPadding(2.f, .75f) == 1.75f, "canopy.intersecting-root");
    Check(PermanentCanopyPadding(.35f, .5f) == 1.75f, "canopy.low-root");
    Check(PermanentCanopyPadding(1.35f, 0.f) == 1.75f, "canopy.root-boundary");

    // Exercise the real smoothstep drape across a bank. Adding the maximum
    // wind displacement along the displaced radius is the worst outward case.
    for (float scale : {.125f, 1.f, 3.f}) {
        for (int h = 0; h <= 48; ++h) {
            const float centerY = .0625f * float(h);
            for (float radius : {.125f, .75f, 1.5f}) {
                const float bound = scale * (radius + PermanentCanopyPadding(centerY, radius));
                for (int i = 0; i <= 64; ++i) {
                    const float dy = radius * (float(i) / 32.f - 1.f);
                    const float dx = std::sqrt(std::max(0.f, radius * radius - dy * dy));
                    const float y = centerY + dy;
                    const float t = std::clamp((y - .18f) / 1.17f, 0.f, 1.f);
                    const float drop = std::min(1.5f, 1.5f * dx) * (1.f - t * t * (3.f - 2.f * t));
                    const float extent = scale * (std::hypot(dx, dy - drop) + .25f);
                    Check(extent <= bound + 1.e-5f, "canopy.draped-root-stays-contained");
                }
            }
        }
    }
}

static void TestPlacementReplay() {
    using namespace tour;
    HeightfieldData field;
    field.width = field.height = 2;
    field.spacing = {8.f, 8.f};
    field.heights = {1, 3, 5, 9};
    HeightfieldDomain hf{&field, {0, 0}, {8, 8}};
    EcotopeMaskData mask;
    mask.width = mask.height = 2;
    mask.channels = 1;
    mask.spacing = field.spacing;
    mask.weights = {1.f, .75f, .5f, .25f};
    PlacementSystem::LayerBinding layer;
    layer.domainKind = DomainKind::Heightfield;
    layer.heightfield = &hf;
    layer.ecotope = &mask;
    layer.program.graphSeed = 0x1122334455667788ull;
    layer.program.nodeId = 19;
    layer.program.instrs = {{FieldOp::EcotopeMask}, {FieldOp::NormalY}, {FieldOp::PosY}};
    layer.config.candidatesPerTile = 257;
    layer.config.minSpacing = .5f;
    layer.config.slopeToRock = true;
    layer.prototypes.add(Prototype{});
    layer.prototypes.add(Prototype{});
    const TileID tile{-2, 0, 7};
    auto snapshot = PlacementReplay::Capture(layer, tile);
    Check(snapshot.has_value(), "replay.capture");
    if (!snapshot)
        return;
    auto reference = snapshot->Run();
    std::vector<StableID> ids;
    const auto direct = EvaluateTile(layer, tile, &ids);
    Check(ids.size() == direct.size() &&
              snapshot->EncodeReadback(direct.data(), direct.size(), 0) == reference.bytes,
          "replay.live-heightfield-matches-reference-with-spacing-and-slope");
    Check(!reference.instances.empty() &&
              reference.bytes.size() == 20 + 64 * reference.instances.size() &&
              reference.bytes[4] == 254 && reference.bytes[7] == 255,
          "replay.little-endian-layout");
    Check(!snapshot->Plan().NeedsHeight() && !snapshot->Plan().NeedsNormal(),
          "replay.dead-terrain-inputs");
    auto copy = *snapshot;
    snapshot.reset();
    field.heights.clear();
    mask.weights.clear();
    layer.program.instrs.clear();
    Check(copy.Run().bytes == reference.bytes &&
              copy.Run(PlacementReplay::Backend::Scheduled).bytes == reference.bytes,
          "replay.frozen-scheduled-exact");
    Check(!PlacementReplay::Capture(layer, tile), "replay.reject-invalid");
    auto rows = reference.instances;
    std::reverse(rows.begin(), rows.end());
    Check(copy.EncodeReadback(rows.data(), rows.size(), 0) == reference.bytes,
          "replay.permutation");
    Check(!copy.EncodeReadback(rows.data(), rows.size(), 1), "replay.refuse-overflow");
    if (rows.empty())
        return;
    Check(!copy.EncodeReadback(nullptr, 1, 0), "replay.null-buffer");
    auto bad = rows.front();
    bad.customB = layer.config.candidatesPerTile;
    Check(!copy.EncodeReadback(&bad, 1, 0), "replay.candidate-bounds");
    bad = rows.front();
    bad.prototypeId = 2;
    Check(!copy.EncodeReadback(&bad, 1, 0), "replay.prototype-bounds");
    bad = rows.front();
    bad.position.z = std::numeric_limits<float>::quiet_NaN();
    Check(!copy.EncodeReadback(&bad, 1, 0), "replay.nonfinite-readback");
    rows.front().rootGrade = 99;
    Check(!copy.EncodeReadback(rows.data(), rows.size(), 0), "replay.reject-canopy-grade");
    rows.front().rootGrade = 0;
    rows.front().scale.x = std::nextafter(rows.front().scale.x, 100.f);
    Check(copy.EncodeReadback(rows.data(), rows.size(), 0) != reference.bytes,
          "replay.detect-one-ulp");
    rows.push_back(rows.front());
    Check(!copy.EncodeReadback(rows.data(), rows.size(), 0), "replay.duplicate");
    rows.pop_back();
    rows.front().stableLow ^= 1u;
    Check(!copy.EncodeReadback(rows.data(), rows.size(), 0), "replay.wrong-id");

    mask.weights = {1, 0, 0, 1};
    DomainSample s;
    s.p = {1.5f, .3f, -2.f};
    s.n.y = .875f;
    float scratch[4]{};
    for (uint32_t i = 0; i <= uint32_t(FieldOp::EcotopeMask); ++i) {
        FieldInstr op{FieldOp(i), 0, 1, {0, 1, 2, 3}};
        layer.program.instrs = {OpConst(.75f), OpConst(.25f), op, OpConst(9)};
        layer.program.acceptIndex = 2;
        PlacementFieldPlan plan;
        Check(plan.Compile(layer.program, 1) == PlacementFieldPlan::Error::None &&
                  EvaluatePlannedField(plan, s, &mask, scratch, 4) ==
                      EvaluateProgram(layer.program, s, &mask)[2],
              "replay.field-op");
    }
}

// Differential test of the actual evaluators. Every opcode serves as the
// chosen output, including outputs followed by dead users. Bound inputs to
// arithmetic with a clamp so even long chains of powers remain finite.
void TestMixedPrograms() {
    using namespace tour;
    constexpr uint32_t ops = uint32_t(FieldOp::EcotopeMask) + 1;
    EcotopeMaskData mask;
    mask.width = mask.height = mask.channels = 2;
    mask.weights = {0, 1, .25f, .5f, .75f, .25f, 1, 0};
    std::mt19937 rng(453);
    PlacementFieldPlan plan;
    for (uint32_t trial = 0; trial < 1000; ++trial) {
        PlacementProgram program;
        program.graphSeed = (uint64_t(rng()) << 32) | trial;
        program.instrs = {OpConst(.375f)};
        program.acceptIndex = 1 + 2 * (trial % 32);
        for (uint32_t i = 1; i < 65; i += 2) {
            const FieldOp op = FieldOp(i == program.acceptIndex ? trial % ops : rng() % ops);
            const uint32_t a = 2 * (rng() % ((i + 1) / 2));
            const uint32_t b = trial % 3 ? 2 * (rng() % ((i + 1) / 2)) : a;
            float p = op == FieldOp::Power ? 2.f : .25f;
            if (op == FieldOp::EcotopeMask)
                p = float(rng() % 2);
            program.instrs.push_back({op, a, b, {p, .75f, 0.f, 1.f}});
            program.instrs.push_back({FieldOp::Clamp01, i});
        }
        Check(plan.Compile(program, mask.channels) == PlacementFieldPlan::Error::None,
              "mixed.compile");
        std::vector<float> scratch(plan.ScalarCount(), std::numeric_limits<float>::quiet_NaN());
        for (uint32_t i = 0; i < 32; ++i) {
            DomainSample s;
            auto coord = [&] { return float(rng() % 1025) / 256.f - 2.f; };
            s.p = {coord(), coord(), coord()};
            s.n.y = float(i) / 31.f;
            const auto ref = EvaluateProgram(program, s, &mask)[program.acceptIndex];
            const auto actual =
                EvaluatePlannedField(plan, s, &mask, scratch.data(), scratch.size());
            if (!std::isfinite(ref) ||
                std::bit_cast<uint32_t>(actual) != std::bit_cast<uint32_t>(ref)) {
                std::fprintf(
                    stderr, "mixed trial %u sample %u expected %a got %a\n", trial, i, ref, actual);
                Check(false, "mixed.scheduled-field-bits");
            }
        }
    }
}

void TestDomains() {
    using namespace tour;
    PlacementSystem::LayerBinding layer;
    layer.program.instrs = {OpConst(1)};
    layer.config.candidatesPerTile = 65;
    const TileID tile{1, 0, -1};
    const auto verify = [&]() {
        auto snapshot = PlacementReplay::Capture(layer, tile);
        Check(bool(snapshot), "domain.capture");
        auto oracle = snapshot->Run();
        Check(!oracle.instances.empty(), "domain.nonempty");
        Check(oracle.bytes == snapshot->Run(PlacementReplay::Backend::Scheduled).bytes,
              "domain.scheduled");
        auto rows = EvaluateTile(layer, tile);
        Check(snapshot->EncodeReadback(rows.data(), rows.size(), 0) == oracle.bytes,
              "domain.original-layer");
    };

    GridDomain grid;
    layer.grid = &grid;
    verify();
    layer.config.minSpacing = 1e-20f;
    Check(!PlacementReplay::Capture(layer, tile), "domain.spacing-dimension-overflow");
    layer.config.minSpacing = 1e-7f;
    Check(!PlacementReplay::Capture(layer, tile), "domain.spacing-key-overflow");
    layer.config.minSpacing = 0;
    layer.program.instrs = {OpConst(0)};
    const std::vector<uint8_t> emptyTile{'P', 'L', 'R', '1', 1,   0,   0, 0, 0, 0,
                                         0,   0,   255, 255, 255, 255, 0, 0, 0, 0};
    auto empty = PlacementReplay::Capture(layer, tile);
    Check(empty && empty->Run().bytes == emptyTile, "domain.empty-golden");
    layer.program.instrs = {OpConst(1)};

    PlacementPointCloudData points;
    points.tile = tile;
    points.positions = {{1, 2, 3}, {4, 5, 6}};
    layer.domainKind = DomainKind::PointCloud;
    layer.pointCloud = &points;
    verify();
    Check(!PlacementReplay::Capture(layer, {}), "domain.point-owner");
    layer.config.minSpacing = 1e-20f;
    Check(!PlacementReplay::Capture(layer, tile), "domain.point-cell-overflow");
    layer.config.minSpacing = 0;

    PlacementMeshData mesh;
    mesh.positions = {{0, 0, 0}, {0, 0, 4}, {4, 0, 0}};
    mesh.indices = {0, 1, 2};
    BuildMeshAliasTable(mesh);
    layer.mesh = &mesh;
    layer.domainKind = DomainKind::MeshSurface;
    verify();
    mesh.aliasIndex.clear();
    Check(!PlacementReplay::Capture(layer, tile), "domain.truncated-alias");
    BuildMeshAliasTable(mesh);
    mesh.indices[1] = 3;
    Check(!PlacementReplay::Capture(layer, tile), "domain.mesh-range");

    HeightfieldData field;
    field.width = field.height = 2;
    field.spacing = {8, 8};
    field.heights = {0, 1, 2, 3};
    HeightfieldDomain hf{&field, {0, 0}, {8, 8}};
    layer.heightfield = &hf;
    layer.domainKind = DomainKind::Heightfield;
    layer.program.instrs = {{FieldOp::PosY}, {FieldOp::NormalY}, OpAdd(0, 1)};
    layer.program.acceptIndex = 2;
    verify();
    PlacementSpline path;
    SplineAsset curve{{{1, 0, 4}, {7, 0, 4}}};
    Check(path.Build(curve, {}, {.align = true}, 1), "domain.path");
    layer.spline = &path;
    Check(!PlacementReplay::Capture(layer, tile, PlacementReplay::Rotation::FieldShader),
          "domain.spline-refuse-pilot");
    verify();
    Check(path.Build(curve, {}, {.band = 1, .area = true}, 1), "domain.band-path");
    verify();
    field.heights[0] = std::numeric_limits<float>::infinity();
    Check(!PlacementReplay::Capture(layer, tile), "domain.nonfinite-height");
    field.heights[0] = 0;
    hf.extentMax.x = 0;
    Check(!PlacementReplay::Capture(layer, tile), "domain.empty-extent");
    hf.extentMax.x = 8;
    field.width = 65536;
    field.heights.resize(size_t(field.width) * field.height);
    Check(!PlacementReplay::Capture(layer, tile), "domain.bilinear-clamp-overflow");
}

void TestHeightfieldGolden() {
    using namespace tour;
    HeightfieldData field;
    field.width = field.height = 2;
    field.heights.resize(4);
    HeightfieldDomain hf{&field, {0, 0}, {1, 1}};
    PlacementSystem::LayerBinding layer;
    layer.domainKind = DomainKind::Heightfield;
    layer.heightfield = &hf;
    layer.program.instrs = {OpConst(1)};
    layer.config.candidatesPerTile = 1;
    layer.config.minScale = layer.config.maxScale = 1;
    const auto replay = PlacementReplay::Capture(layer, {}, PlacementReplay::Rotation::FieldShader);
    // Seed, node, tile and index zero. Pin all four ID lanes, quaternion,
    // unit scale, signed-zero normalization and the complete little-endian row.
    const std::vector<uint8_t> expected{
        80,  76,  82,  49,  0,  0,  0,   0,   0,   0,  0,   0,   0,   0,   0,   0,   1,
        0,   0,   0,   166, 15, 42, 191, 188, 184, 75, 133, 166, 15,  214, 181, 103, 144,
        19,  180, 0,   0,   0,  0,  0,   0,   0,   0,  88,  145, 145, 61,  0,   0,   0,
        0,   176, 132, 19,  63, 0,  0,   0,   0,   76, 219, 122, 191, 0,   0,   0,   0,
        192, 59,  76,  62,  0,  0,  128, 63,  0,   0,  128, 63,  0,   0,   128, 63};
    Check(replay && replay->Run().bytes == expected &&
              replay->Run(PlacementReplay::Backend::Scheduled).bytes == expected,
          "replay.heightfield-golden");
    // Agreement between two copies of the shared math cannot establish
    // accuracy. Sweep the entire rotation range against double-precision trig.
    for (int i = -65536; i <= 65536; ++i) {
        const float yaw = float(i) * (3.14159265f / 65536.f);
        const auto yw = placement_shared::PlacementHeightfieldYaw(yaw);
        Check(std::abs(yw.x + std::sin(yaw * 0.5)) < 1e-7 &&
                  std::abs(yw.y - std::cos(yaw * 0.5)) < 1e-7 &&
                  std::abs(glm::dot(yw, yw) - 1.f) < 3e-7f,
              "replay.yaw-range");
    }
}
} // namespace

int main() {
    TestPermanentCanopyBounds();
    TestPlacementReplay();
    TestMixedPrograms();
    TestDomains();
    TestHeightfieldGolden();
}
