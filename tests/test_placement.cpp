// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// placement_tests: Phase-0 foundation for PlacementGraph.
// Hand-rolled runner (repo convention): PASS/FAIL lines, nonzero exit on failure.
// Covers: stable-ID determinism, channel independence, prototype selection,
// SoA point storage, ::tour::RenderInstance ABI vs HLSL mirror.

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <vector>

#include <Engine/Placement/baked_placement.h>
#include <Engine/Placement/baked_placement_pak.h>
#include <Engine/Placement/baked_placement_runtime.h>
#include <Engine/Placement/placement_cache.h>
#include <Engine/Placement/placement_canopy.h>
#include <Engine/Placement/placement_domain.h>
#include <Engine/Placement/placement_draw.h>
#include <Engine/Placement/placement_eval.h>
#include <Engine/Placement/placement_gpu.h>
#include <Engine/Placement/placement_ids.h>
#include <Engine/Placement/placement_ir.h>
#include <Engine/Placement/placement_override.h>
#include <Engine/Placement/placement_physics.h>
#include <Engine/Placement/placement_point.h>
#include <Engine/Placement/placement_prototype.h>
#include <Engine/Placement/placement_terrain.h>
#include <Engine/Placement/placement_tile.h>
#include <Engine/Placement/spline_placement_asset.h>
#include <Engine/Rendergraph/placement_pass.h>
#include <Engine/Scene/terrain_tracks.h>

namespace {
int g_failures = 0;
int g_checks = 0;
void Check(bool cond, const char* name) {
    ++g_checks;
    if (cond)
        std::cout << "PASS " << name << "\n";
    else {
        ++g_failures;
        std::cout << "FAIL " << name << "\n";
    }
}
using tour::RandomChannel;
using tour::StableID;
using tour::TileID;
} // namespace

void TestSplineProducer() {
    using namespace tour;
    PlacementSpline path;
    SplineAsset curve{{{0, 0, 4}, {2, 0, 4}, {10, 0, 4}}};
    const std::array<float, 3> offsets{1, 1, 1};
    Check(path.Build(
              curve, offsets, {.lift = -0.2f, .jitter = 0, .bothSides = true, .align = true}, 1),
          "place.spline-build");
    const auto revision = path.hash();
    Check(!path.Build(SplineAsset{{{0, 0, 0}, {0, 1, 0}}}) && path.hash() == revision,
          "place.spline-degenerate-atomic");
    HeightfieldData field;
    field.width = field.height = 2;
    field.spacing = {10, 10};
    field.heights = {5, 5, 5, 5};
    HeightfieldDomain hf{&field, {0, 0}, {5, 10}};
    PlacementSystem::LayerBinding lb;
    lb.domainKind = DomainKind::Heightfield;
    lb.heightfield = &hf;
    lb.spline = &path;
    lb.program.instrs = {OpConst(1.f)};
    lb.program.acceptIndex = 0;
    lb.config.candidatesPerTile = 5;
    lb.config.minSpacing = 0;
    const auto a = EvaluateTile(lb, {});
    hf.extentMin.x = 5;
    hf.extentMax.x = 10;
    auto b = EvaluateTile(lb, {1, 0, 0});
    Check(a.size() == 2 && b.size() == 3, "place.spline-half-open");
    b.insert(b.begin(), a.begin(), a.end());
    bool exact = b.size() == 5;
    for (size_t i = 0; i < b.size(); ++i)
        exact &=
            glm::distance(b[i].position, glm::vec3(1 + 2 * i, 4.8f, i % 2 ? 3.f : 5.f)) < 1e-4f &&
            b[i].customB == i && b[i].rotation == glm::vec4(0, 0, 0, 1);
    Check(exact, "place.spline-distance-lift-mirror-align");
    const glm::vec4 bounds{-100, -100, 100, 100};
    std::vector<glm::vec4> tiles;
    PlacementWorldRuntime::BudgetTileInterests(&bounds, 1, 10, 16, tiles, &path);
    Check(tiles.size() == 3, "place.spline-restrict-streaming");
    auto hash = PlacementWorldRuntime::ProgramRevisionHash(lb, {}, 4);
    curve.closed = true;
    curve.points[1].z = 6;
    Check(path.Build(curve) && hash != PlacementWorldRuntime::ProgramRevisionHash(lb, {}, 4),
          "place.spline-edit-revision");
    auto parse = [](std::string value) {
        std::shared_ptr<const SplinePlacementAsset> asset;
        return SplinePlacementAsset::Decode(
            {reinterpret_cast<const uint8_t*>(value.data()), value.size()}, asset);
    };
    const std::string src =
        "spline1 mesh rock instances 32 0.1 2 300 44 -1 curve 4 0 0 0 1 0 1 knot 0 0 1 knot 5 5 2";
    Check(path.Build(curve, {}, {.band = 2, .area = true}) &&
              path.coverage(*lb.heightfield, {9.98f, 4}) > 0.95f &&
              !path.Build(curve, {}, {.area = true}) &&
              !path.Build(curve, {}, {.band = 2, .area = true, .align = true}),
          "place.spline-raster-field");
    Check(parse("spline1 mesh rock instances 32 0.1 2 300 44 -1 curve 4 0 0 0 1 0 1 band 2 1 knot "
                "0 0 1 knot 5 5 2") &&
              !parse(src + " band 2 0") && parse(src) && !parse(src + " knot 10") &&
              !parse(src + " junk") && !parse("spline1 mesh rock"),
          "place.spline-parse");
}

void TestPaintedPointCloud() {
    using namespace tour;
    ::tour::PlacementPointCloudData cloud;
    cloud.positions = {{2, 3, 4}, {5, 6, 7}, {-1, 9, 0}};
    cloud.normals = {{0, 1, 0}, {1, 0, 0}, {0, 1, 0}};
    Check(cloud.valid() && cloud.pointCount() == 3, "place.pointcloud.valid-count");
    Check(glm::distance(cloud.sample(1).p, glm::vec3(5, 6, 7)) < 1e-6f &&
              cloud.sample(1).n.x == 1.0f && cloud.sample(1).primitiveId == 1,
          "place.pointcloud.exact-index-normal");
    cloud.normals.clear();
    Check(cloud.sample(1).n == glm::vec3(0, 1, 0), "place.pointcloud.default-up-normal");
    cloud.normals = {{0, 1, 0}};
    Check(!cloud.valid(), "place.pointcloud.reject-mismatched-normals");
    cloud.normals.clear();

    ::tour::PlacementSystem::LayerBinding lb;
    lb.programId = 44;
    lb.domainKind = ::tour::DomainKind::PointCloud;
    lb.pointCloud = &cloud;
    lb.program.graphSeed = 4321;
    lb.program.nodeId = 3;
    lb.program.instrs = {::tour::OpConst(1.0f)};
    lb.program.acceptIndex = 0;
    lb.config.candidatesPerTile = 1; // intentionally not the source count
    lb.config.minSpacing = 0.0f;
    lb.config.minScale = lb.config.maxScale = 1.0f;
    auto instances = ::tour::EvaluateTile(lb, ::tour::TileID{});
    Check(instances.size() == cloud.pointCount(),
          "place.pointcloud.candidates-follow-source-count");
    bool exact = true;
    for (const ::tour::RenderInstance& p : instances)
        exact &= p.customB < cloud.pointCount() &&
                 glm::distance(p.position, cloud.positions[p.customB]) < 1e-6f;
    Check(exact, "place.pointcloud.one-candidate-per-point");
    Check(::tour::EvaluateTile(lb, ::tour::TileID{2, 0, 0}).empty(),
          "place.pointcloud.no-replication-in-other-tiles");

    ::tour::PlacementProgramView program{0x100, 1, 0};
    ::tour::PlacementDomainParams params{};
    ::tour::ScatterBDAs bda{};
    bda.pos = 0x200;
    Check(FillScatterParams(lb, program, ::tour::PlacementEcoView{}, bda, params) &&
              params.domainKind == ::tour::kPlacementScatterDomain_PointCloud &&
              params.vertCount == 3 && params.posBDA == 0x200,
          "place.pointcloud.gpu-params");
    ::tour::PlacementScatterPush push{};
    Check(BuildScatterPush(lb, ::tour::TileID{}, 0xAA, 0xBB, 0xCC, push) &&
              push.candidateCount == 3,
          "place.pointcloud.gpu-dispatch-count");
    Check(BuildScatterPush(lb, ::tour::TileID{1, 0, 0}, 0xAA, 0xBB, 0xCC, push) &&
              push.candidateCount == 0,
          "place.pointcloud.gpu-other-tile-empty");
    cloud.normals = {{0, 1, 0}, {1, 0, 0}, {0, 1, 0}};
    Check(!FillScatterParams(lb, program, ::tour::PlacementEcoView{}, bda, params),
          "place.pointcloud.normals-require-device-buffer");
    bda.nrm = 0x300;
    Check(FillScatterParams(lb, program, ::tour::PlacementEcoView{}, bda, params) &&
              (params.flags & ::tour::kPlacementFlag_HasNormals) != 0,
          "place.pointcloud.optional-normals");
}

void TestStableDeterminism() {
    ::tour::TileID t{3, -1, 7};
    ::tour::StableID a = tour::MakeStableID(1234, 5, t, 9, 42);
    ::tour::StableID b = tour::MakeStableID(1234, 5, t, 9, 42);
    Check(a == b, "place.id.deterministic");
    ::tour::StableID c = tour::MakeStableID(1234, 5, t, 9, 43);
    Check(a != c, "place.id.candidate-varies");
    ::tour::StableID d = tour::MakeStableID(1235, 5, t, 9, 42);
    Check(a != d, "place.id.seed-varies");
    ::tour::TileID t2{4, -1, 7};
    ::tour::StableID e = tour::MakeStableID(1234, 5, t2, 9, 42);
    Check(a != e, "place.id.tile-varies");
    // lanes uncorrelated for neighbours
    Check(a.w[0] != a.w[1] || a.w[2] != a.w[3], "place.id.lanes-split");
}

void TestChannels() {
    ::tour::TileID t{0, 0, 0};
    ::tour::StableID id = tour::MakeStableID(77, 1, t, 0, 0);
    float rPos = tour::Random01(id, ::tour::RandomChannel::Position);
    float rVar = tour::Random01(id, ::tour::RandomChannel::Variant);
    float rDen = tour::Random01(id, ::tour::RandomChannel::Density);
    Check(rPos >= 0.0f && rPos < 1.0f, "place.rng.range-pos");
    Check(rVar >= 0.0f && rVar < 1.0f, "place.rng.range-var");
    Check(!(rPos == rVar && rVar == rDen), "place.rng.channels-independent");
    // Repeatability
    float rPos2 = tour::Random01(id, ::tour::RandomChannel::Position);
    Check(rPos == rPos2, "place.rng.repeatable");
    // 24-bit quantization: value * 2^24 is integral
    float scaled = rPos * 16777216.0f;
    Check(scaled == (float)(uint32_t)scaled, "place.rng.24bit-exact");
    // Priority is integer, deterministic
    Check(tour::PriorityOf(id) == tour::PriorityOf(id), "place.rng.priority-deterministic");
}

void TestPrototypeSelect() {
    tour::PrototypeTable table;
    Check(!table.select(0.5f).has_value(), "place.proto.empty-nullopt");
    tour::Prototype oak;
    oak.assetUri = "oak";
    oak.weight = 50.0f;
    tour::Prototype pine;
    pine.assetUri = "pine";
    pine.weight = 30.0f;
    tour::Prototype birch;
    birch.assetUri = "birch";
    birch.weight = 20.0f;
    table.add(oak);
    table.add(pine);
    table.add(birch);
    Check(table.totalWeight() == 100.0f, "place.proto.total");
    Check(table.select(0.0f).value() == 0, "place.proto.first-bucket");
    Check(table.select(0.49f).value() == 0, "place.proto.oak-range");
    Check(table.select(0.5f).value() == 1, "place.proto.pine-range");
    Check(table.select(0.799f).value() == 1, "place.proto.pine-edge");
    Check(table.select(0.8f).value() == 2, "place.proto.birch-range");
    Check(table.select(0.999f).value() == 2, "place.proto.last-bucket");
    // Zero-weight entry never selected
    tour::PrototypeTable t2;
    tour::Prototype z;
    z.assetUri = "z";
    z.weight = 0.0f;
    tour::Prototype nz;
    nz.assetUri = "nz";
    nz.weight = 1.0f;
    t2.add(z);
    t2.add(nz);
    bool onlySecond = true;
    for (int i = 0; i < 16; ++i)
        onlySecond = onlySecond && (t2.select(i / 16.0f).value() == 1);
    Check(onlySecond, "place.proto.zero-weight-skipped");
}

void TestPointsSoA() {
    tour::PlacementPoints pts;
    pts.reserve(4);
    ::tour::TileID t{1, 2, 3};
    for (uint32_t i = 0; i < 3; ++i) {
        ::tour::StableID id = tour::MakeStableID(9, 2, t, 0, i);
        pts.push(glm::vec3((float)i, 0, 0), glm::quat(1, 0, 0, 0), glm::vec3(1), i % 2, id);
    }
    Check(pts.size() == 3, "place.soa.size");
    Check(pts.position.size() == pts.stableId.size(), "place.soa.parallel");
    Check(pts.stableId[0] != pts.stableId[1], "place.soa.stable-unique");
    pts.clear();
    Check(pts.size() == 0, "place.soa.clear");
}

void TestRenderInstanceAbi() {
    Check(sizeof(tour::RenderInstance) == 56, "place.abi.instance-56B");
    Check(offsetof(tour::RenderInstance, position) == 0, "place.abi.pos-offset");
    Check(offsetof(tour::RenderInstance, rootGrade) == 12, "place.abi.grade-offset");
    Check(tour::RenderInstance{}.rootGrade == 0, "place.abi.default-upright");
    Check(offsetof(tour::RenderInstance, rotation) == 16, "place.abi.rotation-offset");
    Check(offsetof(tour::RenderInstance, scale) == 32, "place.abi.scale-offset");
    Check(offsetof(tour::RenderInstance, prototypeId) == 44, "place.abi.proto-offset");
    Check(offsetof(tour::RenderInstance, stableLow) == 48, "place.abi.stable-offset");
    Check(offsetof(tour::RenderInstance, customB) == 52, "place.abi.custom-offset");
    // ::tour::PlacementRef is params-only: no per-instance data
    tour::PlacementRef ref;
    Check(ref.densityScale == 1.0f && ref.tileSize == 64.0f, "place.ref.defaults");
}

void TestGridDomain() {
    tour::GridDomain grid;
    grid.origin = glm::vec3(0, 5, 0);
    grid.extent = glm::vec2(64.0f, 64.0f);
    grid.cellsX = 8;
    grid.cellsZ = 8;
    tour::TileID t{0, 0, 0};
    // Deterministic: same candidate -> same sample
    tour::StableID id = tour::MakeStableID(1, 0, t, 0, 0);
    auto a = grid.sample(id, 0);
    auto b = grid.sample(id, 0);
    Check(a.p == b.p, "place.grid.deterministic");
    // Inside the tile rect, on the base plane
    Check(a.p.x >= 0.0f && a.p.x < 64.0f && a.p.z >= 0.0f && a.p.z < 64.0f, "place.grid.in-bounds");
    Check(a.p.y == 5.0f, "place.grid.base-height");
    Check(a.n == glm::vec3(0, 1, 0), "place.grid.up-normal");
    // Different cells land in different 8m bins
    auto c = grid.sample(tour::MakeStableID(1, 0, t, 0, 9), 9);
    Check((int)(a.p.x / 8.0f) != (int)(c.p.x / 8.0f) || (int)(a.p.z / 8.0f) != (int)(c.p.z / 8.0f),
          "place.grid.cell-spread");
}

void TestMeshAlias() {
    // Two triangles: big (area 50) + small (area 0.5). Alias table must
    // route ~99% of picks to the big one.
    tour::PlacementMeshData mesh;
    mesh.positions = {glm::vec3(0, 0, 0),
                      glm::vec3(10, 0, 0),
                      glm::vec3(0, 0, 10),
                      glm::vec3(20, 0, 0),
                      glm::vec3(21, 0, 0),
                      glm::vec3(20, 0, 1)};
    mesh.indices = {0, 1, 2, 3, 4, 5};
    tour::BuildMeshAliasTable(mesh);
    Check(mesh.hasAlias(), "place.mesh.alias-built");
    Check(mesh.triangleCount() == 2, "place.mesh.tri-count");
    int bigHits = 0;
    const int N = 2000;
    for (int i = 0; i < N; ++i) {
        tour::StableID id = tour::MakeStableID(3, 0, tour::TileID{0, 0, 0}, 0, (uint32_t)i);
        auto s = tour::SampleMeshSurface(mesh, id);
        if (s.primitiveId == 0)
            ++bigHits;
        // Point must lie on the triangle plane (y==0) and inside bounds
        if (!(s.p.y == 0.0f)) {
            Check(false, "place.mesh.on-plane");
            break;
        }
    }
    Check(bigHits > N * 95 / 100, "place.mesh.area-weighted");
    // Degenerate mesh: uniform fallback, no crash
    tour::PlacementMeshData deg;
    deg.positions = {glm::vec3(0), glm::vec3(0), glm::vec3(0)};
    deg.indices = {0, 0, 0};
    tour::BuildMeshAliasTable(deg);
    auto ds = tour::SampleMeshSurface(deg, tour::MakeStableID(1, 0, tour::TileID{}, 0, 0));
    Check(ds.primitiveId == 0, "place.mesh.degenerate-fallback");
}

void TestHeightfield() {
    tour::HeightfieldData hf;
    hf.width = 4;
    hf.height = 4;
    hf.origin = glm::vec3(0, 0, 0);
    hf.spacing = glm::vec2(1.0f, 1.0f);
    // Plane h = x + 2z
    hf.heights.resize(16);
    for (uint32_t z = 0; z < 4; ++z)
        for (uint32_t x = 0; x < 4; ++x)
            hf.heights[z * 4 + x] = (float)x + 2.0f * (float)z;
    Check(hf.valid(), "place.hf.valid");
    Check(hf.sampleHeight(1.0f, 1.0f) == 3.0f, "place.hf.exact-texel");
    Check(std::abs(hf.sampleHeight(0.5f, 0.0f) - 0.5f) < 1e-5f, "place.hf.bilinear");
    glm::vec3 n = hf.sampleNormal(1.5f, 1.5f);
    // Plane normal: normalize(-1, 1, -2)
    glm::vec3 expect = glm::normalize(glm::vec3(-1, 1, -2));
    Check(glm::length(n - expect) < 1e-4f, "place.hf.normal");
    tour::HeightfieldDomain dom;
    dom.field = &hf;
    dom.extentMin = glm::vec2(0, 0);
    dom.extentMax = glm::vec2(3, 3);
    auto s = dom.sample(tour::MakeStableID(5, 0, tour::TileID{}, 0, 0));
    Check(s.p.x >= 0 && s.p.x <= 3 && s.p.z >= 0 && s.p.z <= 3, "place.hf.domain-bounds");
    Check(std::abs(s.p.y - hf.sampleHeight(s.p.x, s.p.z)) < 1e-5f, "place.hf.domain-height");
}

void TestFieldEval();
void TestAcceptance();
void TestNoise();
void TestTileDeterminism();
void TestTileStreamingOrder();
void TestOracleEdges();
void TestMinDistance();
void TestTileCache();
void TestTransientDraws();
void TestGpuPushAbi();
void TestMinDistanceVolume();
void TestOverrides();
void TestOverrideAllAttrs();
void TestOverrideNodeFilter();
void TestExclusions();
void TestCacheRoundTrip();
void TestPhysicsQuery();
void TestPromotion();
void TestPushBridge();
void TestProgramValidation();
void TestKernelAlgorithmParity();
void TestScatterParams();
void TestMeshKernelParity();
void TestHfKernelParity();
void TestConBridge();
void TestConBruteForce();
void TestDrawFeed();
void TestTerrainUpload();
void TestTerrainGroups();
void TestTerrainBrush();
void TestTerrainRaycast();

// The WORLD-TILE BRIDGE: a reduced-scale fake world (2x2 H-tiles of 8
// texels + 2x2 S-tiles of 8 texels -> 1m/texel, 16m world) proving the
// convention bridge — the harvested fields' texels ARE the world's
// texel centers, the heights decode through baseY/range, and the
// S-tile paint channels land as the ecotope mask's 4 channels.
void TestWorldBridge();

// ---------------------------------------------------------------------------
// PR05: the world-tile residency tick — activation (half-open tile
// math), deps-driven regeneration, region invalidation + halo, the
// stale-token refusal, LRU eviction, the GPU slot map, and the full
// world meadow flow over the bridge (fake world -> BuildWorldTileDomain
// -> GenerateTilePending -> publish -> deterministic population).
// ---------------------------------------------------------------------------
void TestWorldResidency();
void TestFieldEval() {
    using namespace tour;
    // density = 0.5 * slopeMask(flat=0deg, steep=40deg)
    ::tour::PlacementProgram prog;
    prog.graphSeed = 11;
    ::tour::FieldInstr c;
    c.op = ::tour::FieldOp::Const;
    c.params[0] = 0.5f;
    ::tour::FieldInstr sm;
    sm.op = ::tour::FieldOp::SlopeMask;
    sm.params[0] = 0.0f;
    sm.params[1] = 40.0f;
    ::tour::FieldInstr mul;
    mul.op = ::tour::FieldOp::Mul;
    mul.a = 0;
    mul.b = 1;
    prog.instrs = {c, sm, mul};
    prog.acceptIndex = 2;
    Check(prog.valid(), "place.ir.valid");
    ::tour::DomainSample flat;
    flat.p = glm::vec3(0, 10, 0);
    flat.n = glm::vec3(0, 1, 0);
    auto v = ::tour::EvaluateProgram(prog, flat);
    Check(std::abs(v[2] - 0.5f) < 1e-5f, "place.eval.flat-density");
    ::tour::DomainSample wall;
    wall.p = glm::vec3(0, 10, 0);
    wall.n = glm::vec3(1, 0, 0);
    auto v2 = ::tour::EvaluateProgram(prog, wall);
    Check(v2[2] < 1e-5f, "place.eval.steep-rejected");
    // Remap + smoothstep sanity: remap(0.5 from [0,1] to [10,20]) = 15
    ::tour::PlacementProgram p2;
    ::tour::FieldInstr c2 = ::tour::OpConst(0.5f);
    ::tour::FieldInstr r;
    r.op = ::tour::FieldOp::Remap;
    r.a = 0;
    r.params[0] = 0;
    r.params[1] = 1;
    r.params[2] = 10;
    r.params[3] = 20;
    p2.instrs = {c2, r};
    p2.acceptIndex = 1;
    auto v3 = ::tour::EvaluateProgram(p2, flat);
    Check(std::abs(v3[1] - 15.0f) < 1e-4f, "place.eval.remap");
    // AltitudeMask: y=10 inside [0,5]x[15,25] band -> ~1; y=100 -> 0
    ::tour::PlacementProgram p3;
    ::tour::FieldInstr am;
    am.op = ::tour::FieldOp::AltitudeMask;
    am.params[0] = 0;
    am.params[1] = 5;
    am.params[2] = 15;
    am.params[3] = 25;
    p3.instrs = {am};
    p3.acceptIndex = 0;
    ::tour::DomainSample mid;
    mid.p = glm::vec3(0, 10, 0);
    mid.n = glm::vec3(0, 1, 0);
    ::tour::DomainSample high;
    high.p = glm::vec3(0, 100, 0);
    high.n = glm::vec3(0, 1, 0);
    Check(::tour::EvaluateProgram(p3, mid)[0] > 0.99f, "place.eval.alt-inside");
    Check(::tour::EvaluateProgram(p3, high)[0] < 1e-5f, "place.eval.alt-outside");
    // EcotopeMask (PR04): the painted weight at world XZ. The mask is a
    // 2-channel grid: channel 0 = a west->east ramp, channel 1 = constant
    // 0.25. Outside the grid, the edge clamp pins the border texels; a
    // maskless layer reads 0 (the GPU gate refuses such programs).
    {
        ::tour::EcotopeMaskData eco;
        eco.width = 4;
        eco.height = 4;
        eco.channels = 2;
        eco.origin = glm::vec2(0.0f, 0.0f);
        eco.spacing = glm::vec2(8.0f, 8.0f);
        eco.weights.assign(2 * 16, 0.0f);
        for (uint32_t z = 0; z < 4; ++z)
            for (uint32_t x = 0; x < 4; ++x)
                eco.weights[z * 4 + x] = float(x) / 3.0f; // ch0 ramp
        for (uint32_t i = 16; i < 32; ++i)
            eco.weights[i] = 0.25f; // ch1 const
        Check(eco.valid(), "place.eco.valid");
        // Grid-coordinate k lands EXACTLY on texel k (fx=0): world x=8 is
        // grid 1 -> 1/3; x=16 -> 2/3. (Texel CENTERS in world space —
        // grid k+0.5 — bilinear straddle the next texel: the heightfield
        // sampling contract.)
        Check(std::abs(eco.Sample(0, 8.0f, 8.0f) - 1.0f / 3.0f) < 1e-6f, "place.eco.texel-center");
        Check(std::abs(eco.Sample(0, 16.0f, 0.0f) - 2.0f / 3.0f) < 1e-6f,
              "place.eco.texel-center2");
        Check(std::abs(eco.Sample(1, 5.0f, 30.0f) - 0.25f) < 1e-6f, "place.eco.channel1");
        // Midpoint bilinear: (0 + 1/3)/2 = 1/6 at x=4 between texels 0,1.
        Check(std::abs(eco.Sample(0, 4.0f, 4.0f) - 1.0f / 6.0f) < 1e-6f, "place.eco.bilinear-mid");
        // Edge clamp: the min edge pins exactly to texel 0 (0.0); the max
        // edge pins to 2.999 (the w-1.001 form) — ~1.0 but not exact.
        Check(eco.Sample(0, -500.0f, 4.0f) == 0.0f, "place.eco.edge-clamp-min");
        Check(eco.Sample(0, 500.0f, 4.0f) > 0.9995f, "place.eco.edge-clamp-max");
        // The op through the evaluator: meadow = ecoMask * altitude.
        ::tour::PlacementProgram p4;
        ::tour::FieldInstr em;
        em.op = ::tour::FieldOp::EcotopeMask;
        em.params[0] = 0.0f;
        ::tour::FieldInstr alt;
        alt.op = ::tour::FieldOp::AltitudeMask;
        alt.params[0] = 0;
        alt.params[1] = 5;
        alt.params[2] = 15;
        alt.params[3] = 25;
        ::tour::FieldInstr mm;
        mm.op = ::tour::FieldOp::Mul;
        mm.a = 0;
        mm.b = 1;
        p4.instrs = {em, alt, mm};
        p4.acceptIndex = 2;
        ::tour::DomainSample at24;
        at24.p = glm::vec3(24.0f, 10.0f, 24.0f);
        ::tour::DomainSample at4;
        at4.p = glm::vec3(4.0f, 10.0f, 4.0f);
        Check(std::abs(::tour::EvaluateProgram(p4, at24, &eco)[2] - 1.0f) < 1e-3f,
              "place.eco.eval-full-weight");
        Check(std::abs(::tour::EvaluateProgram(p4, at4, &eco)[2] - 1.0f / 6.0f) < 1e-5f,
              "place.eco.eval-mid-weight");
        // No mask bound: reads 0 (the GPU gate refuses loudly).
        Check(::tour::EvaluateProgram(p4, at24)[2] == 0.0f, "place.eco.eval-maskless-zero");
    }
    // Transform helpers use own channels: yaw in [-pi,pi], scale in range
    ::tour::StableID id = ::tour::MakeStableID(1, 0, ::tour::TileID{}, 0, 0);
    float yaw = ::tour::YawFromId(id);
    Check(yaw >= -3.14159265f && yaw <= 3.14159265f, "place.eval.yaw-range");
    float s = ::tour::UniformScaleFromId(id, 0.8f, 1.2f);
    Check(s >= 0.8f && s < 1.2001f, "place.eval.scale-range");
}

void TestAcceptance() {
    using namespace tour;
    ::tour::TileID t{0, 0, 0};
    // Stability: accepted(0.3) ⊆ accepted(0.4) — raising density only reveals.
    int lowCount = 0, highCount = 0, violations = 0;
    for (uint32_t i = 0; i < 2000; ++i) {
        ::tour::StableID id = ::tour::MakeStableID(9, 1, t, 0, i);
        bool low = ::tour::AcceptCandidate(0.3f, id);
        bool high = ::tour::AcceptCandidate(0.4f, id);
        lowCount += low;
        highCount += high;
        if (low && !high)
            ++violations;
    }
    Check(violations == 0, "place.accept.stable-reveal");
    Check(lowCount > 400 && lowCount < 800, "place.accept.low-rate");
    Check(highCount > lowCount, "place.accept.high-grows");
    // Edges
    ::tour::StableID id = ::tour::MakeStableID(1, 0, t, 0, 0);
    Check(!::tour::AcceptCandidate(0.0f, id), "place.accept.zero");
    Check(::tour::AcceptCandidate(1.0f, id), "place.accept.one");
    // Quantization: tiny float wobble cannot flip the decision
    float d = 0.374f;
    bool a1 = ::tour::AcceptCandidate(d, id);
    bool a2 = ::tour::AcceptCandidate(d + 1e-7f, id);
    Check(a1 == a2, "place.accept.quant-stable");
}

void TestNoise() {
    using namespace tour;
    float n0 = ::tour::ValueNoise2D(3.25f, 7.75f, 42);
    Check(n0 >= 0.0f && n0 <= 1.0f, "place.noise.range");
    Check(::tour::ValueNoise2D(3.25f, 7.75f, 42) == n0, "place.noise.deterministic");
    Check(::tour::ValueNoise2D(3.25f, 7.75f, 43) != n0, "place.noise.seed-varies");
    // Lattice points interpolate exactly to the hashed corner
    float corner = ::tour::ValueNoise2D(2.0f, 5.0f, 42);
    Check(corner >= 0.0f && corner <= 1.0f, "place.noise.corner-range");
    // Negative coords don't crash / stay in range (HLSL parity path)
    float neg = ::tour::ValueNoise2D(-12.5f, -3.25f, 42);
    Check(neg >= 0.0f && neg <= 1.0f, "place.noise.negative-range");
}

namespace {
// Builds a constant-density grid layer for tile tests. Caller owns grid.
tour::PlacementSystem::LayerBinding MakeGridLayer(tour::GridDomain& grid,
                                                  float density,
                                                  uint32_t candidates) {
    using namespace tour;
    ::tour::PlacementSystem::LayerBinding lb;
    lb.programId = 101;
    lb.program.graphSeed = 2024;
    lb.program.nodeId = 7;
    lb.program.instrs = {::tour::OpConst(density)};
    lb.program.acceptIndex = 0;
    lb.domainKind = ::tour::DomainKind::Grid;
    lb.grid = &grid;
    lb.config.candidatesPerTile = candidates;
    return lb;
}
} // namespace

void TestTileDeterminism() {
    using namespace tour;
    ::tour::GridDomain grid;
    grid.origin = glm::vec3(0, 0, 0);
    grid.extent = glm::vec2(64, 64);
    grid.cellsX = 16;
    grid.cellsZ = 16;
    ::tour::PlacementSystem sys;
    sys.registerLayer(MakeGridLayer(grid, 0.5f, 1024));
    ::tour::TileID t{2, 0, 3};
    ::tour::DependencyVersions deps;
    Check(sys.generateTile(101, t, deps) > 0, "place.tile.nonempty");
    const ::tour::PlacementTile* a = sys.findTile(101, t);
    size_t n0 = a ? a->instances.size() : 0;
    // Regenerate in place: bit-identical positions + prototypes.
    sys.generateTile(101, t, deps);
    const ::tour::PlacementTile* b = sys.findTile(101, t);
    bool identical = b && b->instances.size() == n0;
    if (identical) {
        for (size_t i = 0; i < n0; ++i) {
            if (a->instances[i].position != b->instances[i].position ||
                a->instances[i].prototypeId != b->instances[i].prototypeId) {
                identical = false;
                break;
            }
        }
    }
    Check(identical, "place.tile.regen-identical");
    // Fresh system, same inputs: identical too (no hidden global RNG).
    ::tour::PlacementSystem sys2;
    ::tour::GridDomain grid2 = grid;
    sys2.registerLayer(MakeGridLayer(grid2, 0.5f, 1024));
    sys2.generateTile(101, t, deps);
    const ::tour::PlacementTile* c = sys2.findTile(101, t);
    Check(c && c->instances.size() == n0, "place.tile.fresh-identical-count");
}

void TestTileStreamingOrder() {
    using namespace tour;
    ::tour::GridDomain grid;
    grid.cellsX = 8;
    grid.cellsZ = 8;
    ::tour::PlacementSystem a, b;
    ::tour::GridDomain g2 = grid;
    a.registerLayer(MakeGridLayer(grid, 0.6f, 512));
    b.registerLayer(MakeGridLayer(g2, 0.6f, 512));
    ::tour::DependencyVersions deps;
    ::tour::TileID t1{0, 0, 0}, t2{1, 0, 0}, t3{0, 0, 1};
    a.generateTile(101, t1, deps);
    a.generateTile(101, t2, deps);
    a.generateTile(101, t3, deps);
    b.generateTile(101, t3, deps);
    b.generateTile(101, t1, deps);
    b.generateTile(101, t2, deps);
    // Tile t1 identical regardless of generation order (stable hashing).
    const ::tour::PlacementTile* ta = a.findTile(101, t1);
    const ::tour::PlacementTile* tb = b.findTile(101, t1);
    bool same = ta && tb && ta->instances.size() == tb->instances.size();
    if (same) {
        for (size_t i = 0; i < ta->instances.size(); ++i)
            if (ta->instances[i].position != tb->instances[i].position) {
                same = false;
                break;
            }
    }
    Check(same, "place.tile.order-independent");
}

// Phase-0 oracle edges: the CPU oracle's degenerate/limit inputs the GPU
// kernels must also survive (their parity target). Zero candidates, zero
// density, full density, 0/1/8 prototypes, negative tile coordinates,
// multi-tile separation.
void TestOracleEdges() {
    using namespace tour;
    ::tour::DependencyVersions deps;

    // Zero candidates per tile: empty, no crash.
    {
        ::tour::GridDomain grid;
        ::tour::PlacementSystem sys;
        sys.registerLayer(MakeGridLayer(grid, 0.5f, 0));
        Check(sys.generateTile(101, ::tour::TileID{0, 0, 0}, deps) == 0,
              "place.edge.zero-candidates");
    }

    // Zero density: nobody accepted; full density: everyone accepted.
    {
        ::tour::GridDomain grid;
        ::tour::PlacementSystem sys;
        sys.registerLayer(MakeGridLayer(grid, 0.0f, 256));
        Check(sys.generateTile(101, ::tour::TileID{0, 0, 0}, deps) == 0, "place.edge.zero-density");
    }
    {
        ::tour::GridDomain grid;
        ::tour::PlacementSystem sys;
        sys.registerLayer(MakeGridLayer(grid, 1.0f, 256));
        Check(sys.generateTile(101, ::tour::TileID{0, 0, 0}, deps) == 256,
              "place.edge.full-density");
    }

    // 0/1/8 prototypes: empty table defaults to proto 0; a full 8-slot
    // table never escapes the kernel's bound and spreads across bins.
    {
        ::tour::GridDomain grid;
        ::tour::PlacementSystem sys;
        auto lb = MakeGridLayer(grid, 1.0f, 512);
        lb.prototypes.clear();
        sys.registerLayer(lb);
        sys.generateTile(101, ::tour::TileID{0, 0, 0}, deps);
        const ::tour::PlacementTile* t = sys.findTile(101, ::tour::TileID{0, 0, 0});
        bool allZero = t && !t->instances.empty();
        for (const ::tour::RenderInstance& in : t->instances)
            if (in.prototypeId != 0) {
                allZero = false;
                break;
            }
        Check(allZero, "place.edge.no-protos-default-zero");
    }
    {
        ::tour::GridDomain grid;
        ::tour::PlacementSystem sys;
        auto lb = MakeGridLayer(grid, 1.0f, 512);
        ::tour::Prototype only;
        only.weight = 1.0f;
        lb.prototypes.add(only);
        sys.registerLayer(lb);
        sys.generateTile(101, ::tour::TileID{0, 0, 0}, deps);
        const ::tour::PlacementTile* t = sys.findTile(101, ::tour::TileID{0, 0, 0});
        bool allZero = t && !t->instances.empty();
        for (const ::tour::RenderInstance& in : t->instances)
            if (in.prototypeId != 0) {
                allZero = false;
                break;
            }
        Check(allZero, "place.edge.one-proto");
    }
    {
        ::tour::GridDomain grid;
        ::tour::PlacementSystem sys;
        auto lb = MakeGridLayer(grid, 1.0f, 2048);
        for (int i = 0; i < 8; ++i) {
            ::tour::Prototype p;
            p.weight = 1.0f;
            lb.prototypes.add(p);
        }
        sys.registerLayer(lb);
        sys.generateTile(101, ::tour::TileID{0, 0, 0}, deps);
        const ::tour::PlacementTile* t = sys.findTile(101, ::tour::TileID{0, 0, 0});
        bool inBounds = t && t->instances.size() == 2048;
        bool seen[8] = {};
        int distinct = 0;
        for (const ::tour::RenderInstance& in : t->instances) {
            if (in.prototypeId >= 8) {
                inBounds = false;
                break;
            }
            if (!seen[in.prototypeId]) {
                seen[in.prototypeId] = true;
                ++distinct;
            }
        }
        Check(inBounds, "place.edge.eight-protos-bounded");
        Check(distinct >= 2, "place.edge.eight-protos-spread");
    }

    // Negative tile coordinates: deterministic, non-empty, and a
    // DIFFERENT population than the origin tile (the tile id feeds the
    // ::tour::StableID lanes).
    {
        ::tour::GridDomain grid;
        ::tour::PlacementSystem sys;
        sys.registerLayer(MakeGridLayer(grid, 0.6f, 512));
        const ::tour::TileID neg{-3, -1, -7};
        const size_t n = sys.generateTile(101, neg, deps);
        const size_t n0 = sys.generateTile(101, ::tour::TileID{0, 0, 0}, deps);
        const ::tour::PlacementTile* a = sys.findTile(101, neg);
        const size_t nAgain = sys.generateTile(101, neg, deps);
        const ::tour::PlacementTile* b = sys.findTile(101, neg);
        bool identical = a && b && a->instances.size() == b->instances.size();
        if (identical) {
            for (size_t i = 0; i < a->instances.size(); ++i)
                if (a->instances[i].position != b->instances[i].position ||
                    a->instances[i].prototypeId != b->instances[i].prototypeId ||
                    a->instances[i].stableLow != b->instances[i].stableLow) {
                    identical = false;
                    break;
                }
        }
        Check(n > 0, "place.edge.negative-tile-nonempty");
        Check(identical, "place.edge.negative-tile-regen-identical");
        Check(a->instances[0].stableLow !=
                      sys.findTile(101, ::tour::TileID{0, 0, 0})->instances[0].stableLow ||
                  n != n0,
              "place.edge.tile-id-separates");
    }

    // Multiple adjacent tiles in one system: all resident, none empty at
    // full density, and the aggregate is the per-tile sum.
    {
        ::tour::GridDomain grid;
        ::tour::PlacementSystem sys;
        sys.registerLayer(MakeGridLayer(grid, 1.0f, 128));
        size_t total = 0;
        for (int32_t x = -1; x <= 1; ++x)
            for (int32_t z = -1; z <= 1; ++z)
                total += sys.generateTile(101, ::tour::TileID{x, 0, z}, deps);
        Check(sys.residentTileCount() == 9 && total == 9 * 128, "place.edge.multi-tile-aggregate");
        Check(sys.residentInstanceCount(101) == total, "place.edge.multi-tile-instance-count");
    }
}

void TestMinDistance() {
    using namespace tour;
    ::tour::GridDomain grid;
    grid.cellsX = 32;
    grid.cellsZ = 32;
    ::tour::PlacementSystem sys;
    auto lb = MakeGridLayer(grid, 1.0f, 2048); // accept-all: maximum conflict
    lb.config.minSpacing = 4.0f;
    sys.registerLayer(lb);
    ::tour::DependencyVersions deps;
    size_t n = sys.generateTile(101, ::tour::TileID{0, 0, 0}, deps);
    Check(n > 0 && n < 2048, "place.mindist.thins");
    const ::tour::PlacementTile* t = sys.findTile(101, ::tour::TileID{0, 0, 0});
    bool ok = true;
    if (t) {
        for (size_t i = 0; i < t->instances.size() && ok; ++i)
            for (size_t j = i + 1; j < t->instances.size(); ++j) {
                glm::vec3 d = t->instances[i].position - t->instances[j].position;
                if (glm::dot(d, d) < 4.0f * 4.0f * 0.999f) {
                    ok = false;
                    break;
                }
            }
    }
    Check(ok, "place.mindist.spacing-holds");
    // Deterministic across regens.
    sys.generateTile(101, ::tour::TileID{0, 0, 0}, deps);
    Check(sys.findTile(101, ::tour::TileID{0, 0, 0})->instances.size() == n,
          "place.mindist.regen-stable");
}

void TestMinDistanceVolume() {
    using namespace tour;
    auto mk = [](std::vector<glm::vec3> pos) {
        std::vector<::tour::RenderInstance> inst;
        std::vector<::tour::StableID> ids;
        for (size_t i = 0; i < pos.size(); ++i) {
            ::tour::RenderInstance in;
            in.position = pos[i];
            in.scale = glm::vec3(1);
            inst.push_back(in);
            ids.push_back(::tour::MakeStableID(11, 0, ::tour::TileID{}, 0, (uint32_t)i));
        }
        return std::pair(inst, ids);
    };
    // Unbounded path: two conflicts 1m apart at spacing 4 -> one survives.
    {
        auto [inst, ids] = mk({glm::vec3(0, 0, 0), glm::vec3(1, 0, 0), glm::vec3(50, 0, 0)});
        ::tour::ConstraintVolume vol; // all-zero dims = unbounded
        ::tour::ApplyMinDistance(inst, ids, 4.0f, vol);
        Check(inst.size() == 2, "place.mindist.unbounded-thins");
    }
    // Bounded skip rule: outsider at the same spot as a survivor neither
    // kills nor dies.
    {
        auto [inst, ids] = mk({glm::vec3(1, 0, 1), glm::vec3(1.5f, 0, 1), glm::vec3(500, 0, 500)});
        ::tour::ConstraintVolume vol;
        vol.origin = glm::vec3(0, -64, 0);
        vol.dimX = 32;
        vol.dimY = 64;
        vol.dimZ = 32;
        vol.spacing = 2.0f;
        ::tour::ApplyMinDistance(inst, ids, 2.0f, vol);
        // Inside pair conflicts (0.5m < 2m): one dies; outsider survives.
        Check(inst.size() == 2, "place.mindist.skip-survives");
        bool outsiderKept = false;
        for (auto& in : inst)
            if (in.position.x == 500.0f)
                outsiderKept = true;
        Check(outsiderKept, "place.mindist.skip-kept");
    }
    // Snapshot order-freedom: shuffling INPUT order changes nothing about
    // the surviving SET (output is index-ordered, so compare positions).
    {
        auto [a, aids] = mk({glm::vec3(0, 0, 0),
                             glm::vec3(1, 0, 0),
                             glm::vec3(2, 0, 0),
                             glm::vec3(30, 0, 0),
                             glm::vec3(31, 0, 0)});
        auto [b, bids] = mk({glm::vec3(31, 0, 0),
                             glm::vec3(2, 0, 0),
                             glm::vec3(30, 0, 0),
                             glm::vec3(1, 0, 0),
                             glm::vec3(0, 0, 0)});
        ::tour::ConstraintVolume vol;
        ::tour::ApplyMinDistance(a, aids, 4.0f, vol);
        ::tour::ApplyMinDistance(b, bids, 4.0f, vol);
        // Same survivor POSITION set regardless of input order (priorities
        // ride the StableIDs, which were built per-position above... note
        // ids differ per order here, so only assert spacing + determinism).
        bool okA = true, okB = true;
        for (size_t i = 0; i < a.size(); ++i)
            for (size_t j = i + 1; j < a.size(); ++j) {
                glm::vec3 d = a[i].position - a[j].position;
                if (glm::dot(d, d) < 16.0f * 0.999f)
                    okA = false;
            }
        for (size_t i = 0; i < b.size(); ++i)
            for (size_t j = i + 1; j < b.size(); ++j) {
                glm::vec3 d = b[i].position - b[j].position;
                if (glm::dot(d, d) < 16.0f * 0.999f)
                    okB = false;
            }
        Check(okA && okB, "place.mindist.order-spacing-holds");
    }
}

void TestTileCache() {
    using namespace tour;
    ::tour::GridDomain grid;
    grid.cellsX = 4;
    grid.cellsZ = 4;
    ::tour::PlacementSystem sys;
    sys.registerLayer(MakeGridLayer(grid, 0.9f, 128));
    ::tour::DependencyVersions deps;
    sys.generateTile(101, ::tour::TileID{0, 0, 0}, deps);
    sys.generateTile(101, ::tour::TileID{1, 0, 0}, deps);
    sys.generateTile(101, ::tour::TileID{2, 0, 0}, deps);
    Check(sys.residentTileCount() == 3, "place.cache.three-resident");
    Check(sys.residentInstanceCount(101) > 0, "place.cache.instances-counted");
    sys.invalidateLayer(101);
    Check(sys.findTile(101, ::tour::TileID{0, 0, 0})->state == ::tour::TileState::Dirty,
          "place.cache.invalidate-dirty");
    sys.generateTile(101, ::tour::TileID{0, 0, 0}, deps); // refresh clears dirty
    Check(sys.findTile(101, ::tour::TileID{0, 0, 0})->state == ::tour::TileState::Resident,
          "place.cache.refresh-resident");
    sys.evictBeyond(1);
    Check(sys.residentTileCount() == 1, "place.cache.evict-budget");
}

void TestTransientDraws() {
    using namespace tour;
    ::tour::GridDomain grid;
    grid.origin = glm::vec3(0, 0, 0);
    grid.extent = glm::vec2(64, 64);
    grid.cellsX = 8;
    grid.cellsZ = 8;
    ::tour::PlacementSystem sys;
    sys.registerLayer(MakeGridLayer(grid, 1.0f, 256));
    ::tour::DependencyVersions deps;
    sys.generateTile(101, ::tour::TileID{0, 0, 0}, deps);
    size_t total = sys.residentInstanceCount(101);
    std::vector<::tour::TransientDraw> all;
    sys.pushVisibleDraws(101, nullptr, all); // no cull: everything
    Check(all.size() == total, "place.draws.no-cull-all");
    std::vector<::tour::TransientDraw> none;
    sys.pushVisibleDraws(101, [](const glm::vec3&, float) { return false; }, none);
    Check(none.empty(), "place.draws.full-cull-empty");
    // Half-space cull keeps a strict subset with matching prototype IDs.
    std::vector<::tour::TransientDraw> half;
    sys.pushVisibleDraws(101, [](const glm::vec3& c, float) { return c.x < 32.0f; }, half);
    Check(!half.empty() && half.size() < all.size(), "place.draws.partial-cull");
    bool protoOk = true;
    for (auto& d : half)
        if (d.prototypeId != 0) {
            protoOk = false;
            break;
        }
    Check(protoOk, "place.draws.proto-passthrough");
}

void TestGpuPushAbi() {
    using namespace tour;
    Check(sizeof(::tour::PlacementTilePush) == 208, "place.gpu.push-208B");
    Check(offsetof(::tour::PlacementTilePush, candidateCount) == 28, "place.gpu.count-offset");
    Check(offsetof(::tour::PlacementTilePush, gridOrigin) == 48, "place.gpu.grid-offset");
    Check(offsetof(::tour::PlacementTilePush, densityScale) == 80,
          "place.gpu.density-scale-offset");
    Check(offsetof(::tour::PlacementTilePush, weightsA) == 112, "place.gpu.weights-offset");
    Check(offsetof(::tour::PlacementTilePush, instrBDA) == 144, "place.gpu.instr-bda-offset");
    Check(offsetof(::tour::PlacementTilePush, instrCount) == 152, "place.gpu.instr-count-offset");
    Check(offsetof(::tour::PlacementTilePush, acceptIndex) == 156, "place.gpu.accept-offset");
    Check(offsetof(::tour::PlacementTilePush, ecoBDA) == 168, "place.gpu.eco-bda-offset");
    Check(offsetof(::tour::PlacementTilePush, ecoChannels) == 184, "place.gpu.eco-channels-offset");
    Check(sizeof(::tour::GpuFieldInstr) == 32, "place.gpu.instr-32B");
    Check(offsetof(::tour::GpuFieldInstr, params) == 16, "place.gpu.instr-params-offset");
    Check(::tour::PlacementDispatchGroups(64) == 1, "place.gpu.dispatch-exact");
    Check(::tour::PlacementDispatchGroups(65) == 2, "place.gpu.dispatch-roundup");
    Check(::tour::PlacementDispatchGroups(4096) == 64, "place.gpu.dispatch-4k");
}

void TestOverrides() {
    using namespace tour;
    // Three instances with known IDs; move one, delete one, swap one's proto.
    std::vector<::tour::RenderInstance> inst(3);
    std::vector<::tour::StableID> ids;
    for (int i = 0; i < 3; ++i) {
        inst[i].position = glm::vec3((float)i, 0, 0);
        inst[i].prototypeId = 0;
        ids.push_back(::tour::MakeStableID(1, 0, ::tour::TileID{}, 0, (uint32_t)i));
    }
    ::tour::OverrideLayer layer;
    ::tour::PlacementOverride mv;
    mv.target = ids[0];
    mv.position = glm::vec3(99, 0, 0);
    layer.set(mv);
    ::tour::PlacementOverride del;
    del.target = ids[1];
    del.deleted = true;
    layer.set(del);
    ::tour::PlacementOverride sw;
    sw.target = ids[2];
    sw.prototype = 5;
    layer.set(sw);
    Check(layer.size() == 3, "place.override.count");
    layer.apply(inst, ids);
    Check(inst.size() == 2 && ids.size() == 2, "place.override.delete-compacts");
    Check(inst[0].position.x == 99.0f, "place.override.move");
    Check(ids[0] == ::tour::MakeStableID(1, 0, ::tour::TileID{}, 0, 0),
          "place.override.keeps-stable-id");
    Check(inst[1].prototypeId == 5, "place.override.proto-swap");
    // Regen safety: override addresses the same ::tour::StableID after regen because
    // IDs derive from seed/node/tile/prim/index, not array position.
    Check(ids[1] == ::tour::MakeStableID(1, 0, ::tour::TileID{}, 0, 2),
          "place.override.regen-safe");
    // Empty layer is a no-op.
    ::tour::OverrideLayer empty;
    size_t n = inst.size();
    empty.apply(inst, ids);
    Check(inst.size() == n, "place.override.empty-noop");
}

void TestOverrideAllAttrs() {
    using namespace tour;
    // Every mutable ::tour::RenderInstance field is overridable through one
    // exact rule: position, yaw, scale, prototypeId AND customB.
    // (stableLow is identity, deliberately not overridable.)
    std::vector<::tour::RenderInstance> inst(1);
    std::vector<::tour::StableID> ids;
    inst[0].position = glm::vec3(1, 2, 3);
    inst[0].rotation = ::tour::QuatFromYaw(0.25f);
    inst[0].scale = glm::vec3(1);
    inst[0].prototypeId = 0;
    inst[0].customB = 7;
    inst[0].stableLow = 1234;
    ids.push_back(::tour::MakeStableID(1, 0, ::tour::TileID{}, 0, 0));
    ::tour::OverrideLayer layer;
    ::tour::PlacementOverride o;
    o.target = ids[0];
    o.position = glm::vec3(9, 8, 7);
    o.yaw = 1.5f;
    o.scale = glm::vec3(2, 3, 4);
    o.prototype = 11;
    o.customB = 99;
    layer.set(o);
    layer.apply(inst, ids);
    Check(inst.size() == 1, "place.override-all.kept");
    Check(inst[0].position == glm::vec3(9, 8, 7), "place.override-all.position");
    Check(inst[0].rotation == ::tour::QuatFromYaw(1.5f), "place.override-all.yaw");
    Check(inst[0].scale == glm::vec3(2, 3, 4), "place.override-all.scale");
    Check(inst[0].prototypeId == 11, "place.override-all.proto");
    Check(inst[0].customB == 99, "place.override-all.customB");
    Check(inst[0].stableLow == 1234, "place.override-all.stableLow-kept");
    Check(ids[0] == ::tour::MakeStableID(1, 0, ::tour::TileID{}, 0, 0),
          "place.override-all.id-kept");
}

namespace {
std::pair<std::vector<tour::RenderInstance>, std::vector<tour::StableID>> MakeOverrideTile() {
    using namespace tour;
    std::vector<::tour::RenderInstance> inst(3);
    std::vector<::tour::StableID> ids;
    for (int i = 0; i < 3; ++i) {
        inst[i].position = glm::vec3((float)i, 0, 0);
        inst[i].prototypeId = 0;
        inst[i].customB = (uint32_t)i;
        ids.push_back(::tour::MakeStableID(77, 5, ::tour::TileID{}, 0, (uint32_t)i));
    }
    return {inst, ids};
}
} // namespace

void TestOverrideNodeFilter() {
    using namespace tour;
    // Scoped bulk rule: only tiles from (seed 77, node 5) are touched.
    {
        auto [inst, ids] = MakeOverrideTile();
        ::tour::OverrideLayer layer;
        ::tour::NodeOverride nr;
        nr.scope.graphSeed = 77;
        nr.scope.nodeId = 5;
        nr.scale = glm::vec3(3.0f);
        layer.addNodeRule(nr);
        Check(layer.nodeRuleCount() == 1, "place.override-node.count");
        // Legacy apply (no context): scoped rule is skipped, never
        // misapplied to an unknown tile.
        layer.apply(inst, ids);
        Check(inst[0].scale == glm::vec3(1.0f), "place.override-node.legacy-skips-scoped");
        // Matching context: all three instances scaled.
        layer.apply(inst, ids, 77, 5);
        Check(inst[0].scale == glm::vec3(3.0f) && inst[2].scale == glm::vec3(3.0f),
              "place.override-node.match-applies");
    }
    // Wrong seed / wrong node: no touch.
    {
        auto [inst, ids] = MakeOverrideTile();
        ::tour::OverrideLayer layer;
        ::tour::NodeOverride nr;
        nr.scope.graphSeed = 77;
        nr.scope.nodeId = 5;
        nr.prototype = 4;
        layer.addNodeRule(nr);
        layer.apply(inst, ids, 78, 5);
        layer.apply(inst, ids, 77, 6);
        Check(inst[0].prototypeId == 0, "place.override-node.mismatch-skips");
    }
    // Later bulk rules win; exact rules win over all bulk rules.
    {
        auto [inst, ids] = MakeOverrideTile();
        ::tour::OverrideLayer layer;
        ::tour::NodeOverride a;
        a.scope.nodeId = 5;
        a.prototype = 1;
        ::tour::NodeOverride b;
        b.scope.nodeId = 5;
        b.prototype = 2;
        layer.addNodeRule(a);
        layer.addNodeRule(b);
        ::tour::PlacementOverride exact;
        exact.target = ids[0];
        exact.prototype = 9;
        layer.set(exact);
        layer.apply(inst, ids, 1, 5);
        Check(inst[1].prototypeId == 2, "place.override-node.later-wins");
        Check(inst[0].prototypeId == 9, "place.override-node.exact-wins");
    }
    // Global (unscoped) bulk rules apply even through the legacy call.
    {
        auto [inst, ids] = MakeOverrideTile();
        ::tour::OverrideLayer layer;
        ::tour::NodeOverride g; // empty scope = every tile
        g.yaw = 0.5f;
        layer.addNodeRule(g);
        layer.apply(inst, ids);
        Check(inst[0].rotation == ::tour::QuatFromYaw(0.5f) &&
                  inst[2].rotation == ::tour::QuatFromYaw(0.5f),
              "place.override-node.global-legacy");
    }
    // Bulk delete clears the scope; exact delete still works.
    {
        auto [inst, ids] = MakeOverrideTile();
        ::tour::OverrideLayer layer;
        ::tour::NodeOverride del;
        del.scope.nodeId = 5;
        del.deleted = true;
        layer.addNodeRule(del);
        layer.apply(inst, ids, 77, 5);
        Check(inst.empty() && ids.empty(), "place.override-node.bulk-delete");
        Check(layer.removeNodeRule(0), "place.override-node.remove");
        Check(layer.nodeRuleCount() == 0, "place.override-node.remove-count");
        Check(!layer.removeNodeRule(7), "place.override-node.remove-bad");
    }
    // clear() drops exact and bulk rules together.
    {
        auto [inst, ids] = MakeOverrideTile();
        ::tour::OverrideLayer layer;
        ::tour::NodeOverride g;
        g.prototype = 3;
        layer.addNodeRule(g);
        ::tour::PlacementOverride exact;
        exact.target = ids[0];
        exact.prototype = 8;
        layer.set(exact);
        layer.clear();
        layer.apply(inst, ids, 77, 5);
        Check(inst[0].prototypeId == 0 && layer.size() == 0 && layer.nodeRuleCount() == 0,
              "place.override-node.clear-all");
    }
}

void TestExclusions() {
    using namespace tour;
    std::vector<::tour::RenderInstance> inst(4);
    std::vector<::tour::StableID> ids;
    for (int i = 0; i < 4; ++i) {
        inst[i].position = glm::vec3((float)(i * 10), 0, 0);
        ids.push_back(::tour::MakeStableID(2, 0, ::tour::TileID{}, 0, (uint32_t)i));
    }
    // Disc at x=10 r=6 kills instance 1 only (x=0,20,30 survive).
    size_t kept =
        ::tour::ApplyExclusions(inst, ids, {::tour::ExclusionDisc{glm::vec2(10, 0), 6.0f}});
    Check(kept == 3, "place.excl.disc-kills-one");
    Check(inst[1].position.x == 20.0f, "place.excl.compact-order");
    Check(ids[1] == ::tour::MakeStableID(2, 0, ::tour::TileID{}, 0, 2), "place.excl.ids-track");
    Check(::tour::ApplyExclusions(inst, ids, {}) == 3, "place.excl.empty-noop");
}

void TestCacheRoundTrip() {
    using namespace tour;
    std::vector<::tour::RenderInstance> inst(2);
    std::vector<::tour::StableID> ids;
    inst[0].position = glm::vec3(1, 2, 3);
    inst[0].prototypeId = 4;
    inst[0].stableLow = 77;
    ids.push_back(::tour::MakeStableID(3, 1, ::tour::TileID{5, 0, 6}, 0, 0));
    ids.push_back(::tour::MakeStableID(3, 1, ::tour::TileID{5, 0, 6}, 0, 1));
    ::tour::TileID t{5, 0, 6};
    auto blob = ::tour::SerializeCache(0xAAAA, 0xBBBB, t, inst, ids);
    Check(!blob.empty(), "place.cache.serialize");
    std::vector<::tour::RenderInstance> out;
    std::vector<::tour::StableID> outIds;
    Check(::tour::DeserializeCache(blob.data(), blob.size(), 0xAAAA, 0xBBBB, t, out, outIds),
          "place.cache.deserialize-ok");
    Check(out.size() == 2 && out[0].position == glm::vec3(1, 2, 3) && out[0].prototypeId == 4 &&
              outIds[0] == ids[0],
          "place.cache.bit-roundtrip");
    // Stale keys rejected: wrong graph hash, resource hash, tile, truncation.
    Check(!::tour::DeserializeCache(blob.data(), blob.size(), 0xAAAB, 0xBBBB, t, out, outIds),
          "place.cache.graph-mismatch");
    Check(!::tour::DeserializeCache(blob.data(), blob.size(), 0xAAAA, 0xBBBC, t, out, outIds),
          "place.cache.resource-mismatch");
    Check(!::tour::DeserializeCache(
              blob.data(), blob.size(), 0xAAAA, 0xBBBB, ::tour::TileID{0, 0, 0}, out, outIds),
          "place.cache.tile-mismatch");
    Check(!::tour::DeserializeCache(blob.data(), blob.size() - 1, 0xAAAA, 0xBBBB, t, out, outIds),
          "place.cache.truncation-rejected");
    Check(!::tour::DeserializeCache(nullptr, 0, 0xAAAA, 0xBBBB, t, out, outIds),
          "place.cache.null-rejected");
    uint64_t k = ::tour::HashCombine64(::tour::HashCombine64(0, 0xAAAA), 0xBBBB);
    Check(k != 0, "place.cache.key-combines");
}

void TestPhysicsQuery() {
    using namespace tour;
    ::tour::PrototypeTable protos;
    ::tour::Prototype tree;
    tree.assetUri = "tree";
    tree.collisionRadius = 1.0f;
    protos.add(tree);
    std::vector<::tour::RenderInstance> inst(2);
    inst[0].position = glm::vec3(0, 0, 10);
    inst[0].scale = glm::vec3(1);
    inst[1].position = glm::vec3(0, 0, 20);
    inst[1].scale = glm::vec3(1);
    std::vector<::tour::StableID> ids = {::tour::MakeStableID(4, 0, ::tour::TileID{}, 0, 0),
                                         ::tour::MakeStableID(4, 0, ::tour::TileID{}, 0, 1)};
    ::tour::PlacementQuerySource src{&inst, &ids, &protos, 0.5f};
    auto hit = ::tour::RaycastPlacements(src, glm::vec3(0, 0, 0), glm::vec3(0, 0, 1), 100.0f);
    Check(hit.has_value(), "place.phys.ray-hit");
    if (hit) {
        Check(hit->id == ids[0], "place.phys.ray-nearest");
        Check(hit->distance < 10.0f && hit->distance > 8.0f, "place.phys.ray-t");
    }
    auto miss = ::tour::RaycastPlacements(src, glm::vec3(0, 0, 0), glm::vec3(0, 1, 0), 100.0f);
    Check(!miss.has_value(), "place.phys.ray-miss");
    auto box = ::tour::QueryPlacementsAABB(src, glm::vec3(-2, -2, 8), glm::vec3(2, 2, 12));
    Check(box.size() == 1 && box[0].id == ids[0], "place.phys.aabb-one");
    auto boxAll = ::tour::QueryPlacementsAABB(src, glm::vec3(-50, -50, -50), glm::vec3(50, 50, 50));
    Check(boxAll.size() == 2, "place.phys.aabb-all");

    inst.resize(1);
    const glm::vec3 origin(0), axis(1, 0, 0);
    inst[0].position = glm::vec3(5.8f, 0.9f, 0);
    Check(!RaycastPlacements(src, origin, axis, 5), "place.phys.range");
    inst[0].position = glm::vec3(-0.5f, 0, 0);
    hit = RaycastPlacements(src, origin, axis, 5);
    Check(hit && hit->distance == 0, "place.phys.inside");
    inst[0].position = glm::vec3(1.9f, 1.9f, 0);
    Check(QueryPlacementsAABB(src, glm::vec3(-1), glm::vec3(1)).empty(), "place.phys.corner");
    inst[0].position = glm::vec3(3, 0, 0);
    inst[0].scale = glm::vec3(-2, 1, 1);
    box = QueryPlacementsAABB(src, glm::vec3(-1), glm::vec3(1));
    Check(box.size() == 1 && box[0].distance == 3, "place.phys.mirror-tangent");
    hit = RaycastPlacements(src, origin, axis * 2.0f, 1);
    Check(hit && hit->distance == 1, "place.phys.non-unit");
}

void TestPromotion() {
    using namespace tour;
    ::tour::PromotionRegistry reg;
    ::tour::StableID id = ::tour::MakeStableID(5, 0, ::tour::TileID{}, 0, 9);
    Check(!reg.isSuppressed(id), "place.promo.clean");
    Check(reg.promote(id, 1001) == 1001, "place.promo.promote");
    Check(reg.isSuppressed(id), "place.promo.suppressed");
    Check(reg.promote(id, 9999) == 1001, "place.promo.idempotent");
    Check(reg.entityFor(id).value() == 1001, "place.promo.lookup");
    Check(reg.promotedCount() == 1, "place.promo.count");
    Check(reg.demoteByEntity(1001), "place.promo.demote-entity");
    Check(!reg.isSuppressed(id), "place.promo.restored");
    Check(!reg.demote(id), "place.promo.double-demote-false");
    reg.promote(id, 7);
    reg.clear();
    Check(reg.promotedCount() == 0, "place.promo.clear");
}

void TestPushBridge() {
    using namespace tour;
    ::tour::GridDomain grid;
    grid.origin = glm::vec3(10, 2, 30);
    grid.extent = glm::vec2(64, 64);
    grid.cellsX = 16;
    grid.cellsZ = 8;
    ::tour::PlacementSystem::LayerBinding lb;
    lb.programId = 7;
    lb.program.graphSeed = 0x123456789ABCull;
    lb.program.nodeId = 3;
    // PR02: a COMPOUND program (noise * slope, no const extraction) — the
    // kernels evaluate the actual SSA; the push carries the program view.
    lb.program.instrs = {
        ::tour::FieldInstr{.op = ::tour::FieldOp::Noise2, .params = {0.02f, 0.0f, 0.0f, 0.0f}},
        ::tour::FieldInstr{.op = ::tour::FieldOp::SlopeMask, .params = {10.0f, 40.0f, 0.0f, 0.0f}},
        ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 0, .b = 1}};
    lb.program.acceptIndex = 2;
    lb.config.densityScale = 1.5f;
    lb.domainKind = ::tour::DomainKind::Grid;
    lb.grid = &grid;
    lb.config.candidatesPerTile = 2048;
    ::tour::Prototype oak;
    oak.weight = 3.0f;
    ::tour::Prototype pine;
    pine.weight = 1.0f;
    lb.prototypes.add(oak);
    lb.prototypes.add(pine);
    ::tour::PlacementProgramView view{0x3000, 3, 2};
    ::tour::PlacementEcoView ecoView{}; // no mask: this program uses none
    ::tour::PlacementTilePush push;
    Check(::tour::PlacementPass::BuildTilePush(
              lb, ::tour::TileID{1, 2, 3}, view, ecoView, 0x1000, 0x2000, push),
          "place.bridge.build-ok");
    Check(push.seedLo == 0x56789ABCul && push.seedHi == 0x1234u, "place.bridge.seed-split");
    Check(push.nodeId == 3 && push.candidateCount == 2048, "place.bridge.ids");
    Check(push.tileX == 1 && push.tileY == 2 && push.tileZ == 3, "place.bridge.tile");
    Check(push.gridOrigin == glm::vec3(10, 2, 30) && push.cellsX == 16 && push.cellsZ == 8,
          "place.bridge.grid");
    Check(push.densityScale == 1.5f && push.noiseAmpRetired == 0.0f &&
              push.noiseFreqRetired == 0.0f,
          "place.bridge.density-scale");
    Check(push.instrBDA == 0x3000 && push.instrCount == 3 && push.acceptIndex == 2,
          "place.bridge.program-tail");
    Check(push.protoCount == 2 && push.weightsA.x == 3.0f && push.weightsA.y == 1.0f,
          "place.bridge.weights");
    lb.config.slopeToRock = true;
    lb.config.slopeThresholdDeg = 37.0f;
    Check(::tour::PlacementPass::BuildTilePush(
              lb, ::tour::TileID{}, view, ecoView, 0x1000, 0x2000, push) &&
              push.slopeToRock == 1 && push.slopeThresholdDeg == 37.0f,
          "place.bridge.slope-rule-upload");
    lb.config.slopeToRock = false;
    Check(push.outInstances == 0x1000 && push.outCount == 0x2000, "place.bridge.bda");
    // An empty program view refuses honestly (invalid-for-GPU layers run
    // the CPU oracle — never a silent approximation).
    Check(!::tour::PlacementPass::BuildTilePush(
              lb, ::tour::TileID{}, ::tour::PlacementProgramView{}, ecoView, 0, 0, push),
          "place.bridge.no-program-refuses");
    // A program that READS the painted layer refuses without a mask.
    {
        ::tour::EcotopeMaskData eco; // 2 channels, minimal valid grid
        eco.width = 8;
        eco.height = 8;
        eco.channels = 2;
        eco.weights.assign(2 * 64, 0.5f);
        auto ecoLb = lb;
        ecoLb.ecotope = &eco;
        ecoLb.program.instrs = {
            ::tour::FieldInstr{.op = ::tour::FieldOp::EcotopeMask, .params = {0.0f, 0, 0, 0}}};
        ecoLb.program.acceptIndex = 0;
        Check(!::tour::PlacementPass::BuildTilePush(
                  ecoLb, ::tour::TileID{}, view, ::tour::PlacementEcoView{}, 0, 0, push),
              "place.bridge.eco-without-mask-refuses");
        ::tour::PlacementEcoView okEco{0x777, 8, 8, 2, 0, 0, 1, 1};
        Check(::tour::PlacementPass::BuildTilePush(
                  ecoLb, ::tour::TileID{}, view, okEco, 0, 0, push) &&
                  push.ecoBDA == 0x777 && push.ecoChannels == 2 && push.ecoW == 8 && push.ecoH == 8,
              "place.bridge.eco-tail-filled");
        // The layer's own mask binding is part of the gate.
        auto unbound = ecoLb;
        unbound.ecotope = nullptr;
        Check(!::tour::PlacementPass::BuildTilePush(
                  unbound, ::tour::TileID{}, view, okEco, 0, 0, push),
              "place.bridge.eco-layer-unbound-refuses");
    }
    // Mesh layer (no kernel for the grid push) refuses honestly.
    ::tour::PlacementSystem::LayerBinding mlb = lb;
    mlb.domainKind = ::tour::DomainKind::MeshSurface;
    mlb.grid = nullptr;
    Check(!::tour::PlacementPass::BuildTilePush(mlb, ::tour::TileID{}, view, ecoView, 0, 0, push),
          "place.bridge.mesh-refuses");
    // Empty prototype table -> single default weight.
    ::tour::PlacementSystem::LayerBinding elb = lb;
    elb.prototypes.clear();
    Check(::tour::PlacementPass::BuildTilePush(elb, ::tour::TileID{}, view, ecoView, 0, 0, push) &&
              push.protoCount == 1 && push.weightsA.x == 1.0f,
          "place.bridge.empty-proto");
}

// PR02: the GPU-program gate — validation refusals are the difference
// between a loud CPU fallback and a silently mis-evaluated forest.
void TestProgramValidation() {
    using namespace tour;
    // A valid compound program (every op class): passes.
    {
        ::tour::PlacementProgram p;
        p.instrs = {
            ::tour::FieldInstr{.op = ::tour::FieldOp::Noise2, .params = {0.02f, 0, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::SlopeMask, .params = {10, 40, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::AltitudeMask, .params = {0, 5, 15, 25}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 0, .b = 1},
            ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 3, .b = 2},
            ::tour::FieldInstr{.op = ::tour::FieldOp::Remap, .a = 4, .params = {0, 1, 0.1f, 0.9f}},
        };
        p.acceptIndex = 5;
        const char* err = nullptr;
        Check(::tour::ValidateProgramForGpu(p, err) && err == nullptr, "place.prog.valid-compound");
    }
    // Empty program refuses.
    {
        ::tour::PlacementProgram p;
        const char* err = nullptr;
        Check(!::tour::ValidateProgramForGpu(p, err) && err != nullptr, "place.prog.empty-refuses");
    }
    // Instruction cap.
    {
        ::tour::PlacementProgram p;
        p.instrs.assign(::tour::kPlacementMaxFieldInstrs + 1, ::tour::OpConst(0.5f));
        p.acceptIndex = 0;
        const char* err = nullptr;
        Check(!::tour::ValidateProgramForGpu(p, err) && err != nullptr,
              "place.prog.instr-cap-refuses");
    }
    // acceptIndex out of range.
    {
        ::tour::PlacementProgram p;
        p.instrs = {::tour::OpConst(0.5f)};
        p.acceptIndex = 1;
        const char* err = nullptr;
        Check(!::tour::ValidateProgramForGpu(p, err), "place.prog.accept-oob-refuses");
    }
    // SSA violations: forward/self references refuse.
    {
        ::tour::PlacementProgram p;
        p.instrs = {
            ::tour::OpConst(0.5f),
            ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 1, .b = 0}}; // a == i (self)
        p.acceptIndex = 1;
        const char* err = nullptr;
        Check(!::tour::ValidateProgramForGpu(p, err), "place.prog.ssa-self-refuses");
        p.instrs[1].a = 2; // forward
        Check(!::tour::ValidateProgramForGpu(p, err), "place.prog.ssa-forward-refuses");
        p.instrs[1].a = 0;
        p.instrs[1].b = 5; // forward b
        Check(!::tour::ValidateProgramForGpu(p, err), "place.prog.ssa-forward-b-refuses");
    }
    // Unknown opcode refuses (no HLSL evaluator form).
    {
        ::tour::PlacementProgram p;
        p.instrs = {::tour::OpConst(0.5f)};
        p.instrs[0].op = static_cast<::tour::FieldOp>(18);
        p.acceptIndex = 0;
        const char* err = nullptr;
        Check(!::tour::ValidateProgramForGpu(p, err), "place.prog.unknown-op-refuses");
    }
    // EcotopeMask: the channel gate — no mask refuses, out-of-range
    // channel refuses, a valid channel passes.
    {
        ::tour::PlacementProgram p;
        p.instrs = {
            ::tour::FieldInstr{.op = ::tour::FieldOp::EcotopeMask, .params = {0.0f, 0, 0, 0}}};
        p.acceptIndex = 0;
        const char* err = nullptr;
        Check(!::tour::ValidateProgramForGpu(p, 0, err) && err != nullptr,
              "place.prog.eco-no-mask-refuses");
        Check(::tour::ValidateProgramForGpu(p, 1, err),
              "place.prog.eco-channel0-with-1-channel-ok");
        p.instrs[0].params[0] = 1.0f; // channel 1
        Check(::tour::ValidateProgramForGpu(p, 2, err),
              "place.prog.eco-channel1-with-2-channels-ok");
        Check(!::tour::ValidateProgramForGpu(p, 1, err),
              "place.prog.eco-channel1-with-1-channel-refuses");
        p.instrs[0].params[0] = -0.5f; // negative
        Check(!::tour::ValidateProgramForGpu(p, 2, err), "place.prog.eco-negative-channel-refuses");
    }
    // Non-finite constants refuse.
    {
        ::tour::PlacementProgram p;
        p.instrs = {::tour::OpConst(0.5f)};
        p.instrs[0].params[2] = std::numeric_limits<float>::infinity();
        p.acceptIndex = 0;
        const char* err = nullptr;
        Check(!::tour::ValidateProgramForGpu(p, err), "place.prog.nonfinite-refuses");
    }
    // The quiet query form agrees with the diagnostic form.
    {
        ::tour::PlacementProgram ok2;
        ok2.instrs = {::tour::OpConst(0.5f)};
        ok2.acceptIndex = 0;
        Check(::tour::ProgramIsGpuEvaluable(ok2), "place.prog.quiet-valid");
        ::tour::PlacementProgram bad;
        bad.instrs = {::tour::OpConst(0.5f)};
        bad.acceptIndex = 9;
        Check(!::tour::ProgramIsGpuEvaluable(bad), "place.prog.quiet-invalid");
    }
}

// From-scratch reimplementation of placement_tile.cs.hlsl's documented
// algorithm (grid path, const density, no noise). Agreement with
// ::tour::EvaluateTile() proves the KERNEL's algorithm matches the CPU oracle;
// HLSL-vs-C++ hash bit-parity itself needs on-device readback via
// ::tour::PlacementPass::DownloadTile (exists, not runnable headless).
void TestKernelAlgorithmParity() {
    using namespace tour;
    ::tour::GridDomain grid;
    grid.origin = glm::vec3(0, 0, 0);
    grid.extent = glm::vec2(64, 64);
    grid.cellsX = 16;
    grid.cellsZ = 16;
    ::tour::PlacementSystem::LayerBinding lb;
    lb.programId = 9;
    lb.program.graphSeed = 777;
    lb.program.nodeId = 2;
    lb.program.instrs = {::tour::OpConst(0.45f)};
    lb.program.acceptIndex = 0;
    lb.domainKind = ::tour::DomainKind::Grid;
    lb.grid = &grid;
    lb.config.candidatesPerTile = 1500;
    lb.config.minScale = 0.7f;
    lb.config.maxScale = 1.3f;
    ::tour::Prototype a;
    a.weight = 2.0f;
    ::tour::Prototype b;
    b.weight = 1.0f;
    ::tour::Prototype c;
    c.weight = 1.0f;
    lb.prototypes.add(a);
    lb.prototypes.add(b);
    lb.prototypes.add(c);

    auto oracle = ::tour::EvaluateTile(lb, ::tour::TileID{4, 0, 5});

    // Kernel mirror (same steps as mainCS, written independently).
    std::vector<::tour::RenderInstance> mirror;
    const uint32_t N = lb.config.candidatesPerTile;
    for (uint32_t i = 0; i < N; ++i) {
        ::tour::StableID id = ::tour::MakeStableID(777, 2, ::tour::TileID{4, 0, 5}, 0, i);
        ::tour::DomainSample s = grid.sample(id, i);
        float q = ::tour::QuantizeDensity(0.45f);
        bool keep = (q >= 1.0f) || (::tour::Random01(id, ::tour::RandomChannel::Density) < q);
        if (!keep)
            continue;
        float rv = ::tour::Random01(id, ::tour::RandomChannel::Variant);
        uint32_t proto = lb.prototypes.select(rv).value_or(0);
        ::tour::RenderInstance in;
        in.position = s.p;
        in.rotation = ::tour::QuatFromYaw(::tour::YawFromId(id));
        float sc = ::tour::UniformScaleFromId(id, 0.7f, 1.3f);
        in.scale = glm::vec3(sc);
        in.prototypeId = proto;
        in.stableLow = id.w[0];
        in.customB = i; // candidate index (mirrors ::tour::EvaluateTile + mainCS)
        mirror.push_back(in);
    }
    bool same = oracle.size() == mirror.size();
    if (same) {
        for (size_t i = 0; i < oracle.size(); ++i) {
            if (oracle[i].position != mirror[i].position ||
                oracle[i].rotation != mirror[i].rotation || oracle[i].scale != mirror[i].scale ||
                oracle[i].prototypeId != mirror[i].prototypeId ||
                oracle[i].stableLow != mirror[i].stableLow ||
                oracle[i].customB != mirror[i].customB) {
                same = false;
                break;
            }
        }
    }
    Check(same, "place.kernel.algorithm-parity");
    Check(!oracle.empty(), "place.kernel.nonempty");
}

void TestScatterParams() {
    using namespace tour;
    Check(sizeof(::tour::PlacementDomainParams) == 232, "place.scatter.params-232B");
    Check(offsetof(::tour::PlacementDomainParams, instrBDA) == 176 &&
              offsetof(::tour::PlacementDomainParams, instrCount) == 184 &&
              offsetof(::tour::PlacementDomainParams, acceptIndex) == 188,
          "place.scatter.program-tail");
    Check(offsetof(::tour::PlacementDomainParams, slopeToRock) == 24 &&
              offsetof(::tour::PlacementDomainParams, slopeThresholdDeg) == 212,
          "place.scatter.slope-reuses-reserved-slots");
    Check(offsetof(::tour::PlacementDomainParams, ecoBDA) == 192 &&
              offsetof(::tour::PlacementDomainParams, ecoW) == 200 &&
              offsetof(::tour::PlacementDomainParams, ecoChannels) == 208 &&
              offsetof(::tour::PlacementDomainParams, ecoOX) == 216,
          "place.scatter.eco-tail");
    Check(sizeof(::tour::PlacementScatterPush) == 104, "place.scatter.push-104B");
    // The append-counter triple ABI (the capacity-guard contract).
    Check(sizeof(::tour::PlacementCountGpu) == 16, "place.count.16B");
    Check(offsetof(::tour::PlacementCountGpu, count) == 0 &&
              offsetof(::tour::PlacementCountGpu, overflow) == 4 &&
              offsetof(::tour::PlacementCountGpu, capacity) == 8,
          "place.count.fields");
    Check(offsetof(::tour::PlacementScatterPush, params) == 16, "place.scatter.params-bda");
    Check(offsetof(::tour::PlacementScatterPush, candidateCount) == 44, "place.scatter.count");
    // Mesh mapping.
    ::tour::PlacementMeshData mesh;
    mesh.positions = {glm::vec3(0, 0, 0), glm::vec3(1, 0, 0), glm::vec3(0, 0, 1)};
    mesh.normals = {glm::vec3(0, 1, 0), glm::vec3(0, 1, 0), glm::vec3(0, 1, 0)};
    mesh.indices = {0, 1, 2};
    ::tour::BuildMeshAliasTable(mesh);
    ::tour::PlacementSystem::LayerBinding mlb;
    mlb.programId = 21;
    mlb.program.graphSeed = 5;
    mlb.program.instrs = {::tour::OpConst(0.7f)};
    mlb.program.acceptIndex = 0;
    mlb.domainKind = ::tour::DomainKind::MeshSurface;
    mlb.mesh = &mesh;
    mlb.config.candidatesPerTile = 64;
    mlb.config.densityScale = 1.25f;
    ::tour::ScatterBDAs b{11, 22, 0, 33, 44, 55, 0};
    ::tour::PlacementProgramView view{0x500, 1, 0};
    ::tour::PlacementEcoView ecoView{}; // this program uses no mask
    ::tour::PlacementDomainParams prm;
    Check(FillScatterParams(mlb, view, ecoView, b, prm), "place.scatter.mesh-ok");
    Check(prm.domainKind == ::tour::kPlacementScatterDomain_Mesh, "place.scatter.mesh-kind");
    Check(prm.triCount == 1 && prm.vertCount == 3, "place.scatter.mesh-counts");
    Check((prm.flags & ::tour::kPlacementFlag_HasNormals) != 0, "place.scatter.mesh-normals");
    Check((prm.flags & ::tour::kPlacementFlag_HasUVs) == 0, "place.scatter.mesh-no-uvs");
    Check(prm.posBDA == 11 && prm.idxBDA == 33 && prm.probBDA == 44, "place.scatter.mesh-bda");
    Check(prm.densityScale == 1.25f, "place.scatter.mesh-density-scale");
    mlb.config.slopeToRock = true;
    mlb.config.slopeThresholdDeg = 42.0f;
    Check(FillScatterParams(mlb, view, ecoView, b, prm) && prm.slopeToRock == 1 &&
              prm.slopeThresholdDeg == 42.0f,
          "place.scatter.mesh-slope-rule-upload");
    Check(prm.instrBDA == 0x500 && prm.instrCount == 1 && prm.acceptIndex == 0,
          "place.scatter.program-fields");
    // An empty program view refuses (explicit CPU fallback).
    Check(!FillScatterParams(mlb, ::tour::PlacementProgramView{}, ecoView, b, prm),
          "place.scatter.no-program-refuses");
    // Heightfield mapping.
    ::tour::HeightfieldData hf;
    hf.width = 3;
    hf.height = 3;
    hf.origin = glm::vec3(100, 0, 200);
    hf.spacing = glm::vec2(2.0f, 2.0f);
    hf.heights.assign(9, 1.0f);
    ::tour::HeightfieldDomain hdom;
    hdom.field = &hf;
    hdom.extentMin = glm::vec2(100, 200);
    hdom.extentMax = glm::vec2(104, 204);
    ::tour::PlacementSystem::LayerBinding hlb;
    hlb.program.graphSeed = 6;
    hlb.program.instrs = {::tour::OpConst(0.4f)};
    hlb.program.acceptIndex = 0;
    hlb.domainKind = ::tour::DomainKind::Heightfield;
    hlb.heightfield = &hdom;
    hlb.config.candidatesPerTile = 32;
    ::tour::ScatterBDAs hb{0, 0, 0, 0, 0, 0, 77};
    ::tour::PlacementDomainParams hprm;
    Check(FillScatterParams(hlb, view, ecoView, hb, hprm), "place.scatter.hf-ok");
    Check(hprm.domainKind == ::tour::kPlacementScatterDomain_Heightfield, "place.scatter.hf-kind");
    Check(hprm.hfW == 3 && hprm.hfH == 3, "place.scatter.hf-dims");
    Check(hprm.hfOX == 100.0f && hprm.hfOZ == 200.0f, "place.scatter.hf-origin");
    Check(hprm.hfSX == 2.0f && hprm.extMaxX == 104.0f, "place.scatter.hf-extent");
    Check(hprm.heightsBDA == 77, "place.scatter.hf-bda");
    hlb.config.slopeToRock = true;
    hlb.config.slopeThresholdDeg = 31.0f;
    Check(FillScatterParams(hlb, view, ecoView, hb, hprm) && hprm.slopeToRock == 1 &&
              hprm.slopeThresholdDeg == 31.0f,
          "place.scatter.hf-slope-rule-upload");
    // Grid layer refuses scatter params (has its own kernel+push).
    ::tour::GridDomain grid;
    ::tour::PlacementSystem::LayerBinding glb;
    glb.domainKind = ::tour::DomainKind::Grid;
    glb.grid = &grid;
    glb.program.instrs = {::tour::OpConst(0.5f)};
    glb.program.acceptIndex = 0;
    ::tour::PlacementDomainParams gprm;
    Check(!FillScatterParams(glb, view, ecoView, hb, gprm), "place.scatter.grid-refuses");
    // A program that READS the painted layer refuses without a mask.
    {
        ::tour::EcotopeMaskData eco; // 2 channels, minimal valid grid
        eco.width = 16;
        eco.height = 16;
        eco.channels = 2;
        eco.weights.assign(2 * 256, 0.5f);
        auto ecoLb = mlb;
        ecoLb.ecotope = &eco;
        ecoLb.program.instrs = {
            ::tour::FieldInstr{.op = ::tour::FieldOp::EcotopeMask, .params = {1.0f, 0, 0, 0}}};
        ecoLb.program.acceptIndex = 0;
        ::tour::PlacementDomainParams eprm;
        Check(!FillScatterParams(ecoLb, view, ::tour::PlacementEcoView{}, b, eprm),
              "place.scatter.eco-without-mask-refuses");
        ::tour::PlacementEcoView okEco{0x999, 16, 16, 2, 4.0f, 6.0f, 1.0f, 2.0f};
        Check(FillScatterParams(ecoLb, view, okEco, b, eprm) && eprm.ecoBDA == 0x999 &&
                  eprm.ecoChannels == 2 && eprm.ecoW == 16 && eprm.ecoH == 16 &&
                  eprm.ecoOX == 4.0f && eprm.ecoSZ == 2.0f,
              "place.scatter.eco-tail-filled");
    }
    // Push build.
    ::tour::PlacementScatterPush push;
    Check(BuildScatterPush(mlb, ::tour::TileID{7, 0, 8}, 0xAAA, 0xBBB, 0xCCC, push),
          "place.scatter.push-ok");
    Check(push.params == 0xCCC && push.outInstances == 0xAAA && push.outCount == 0xBBB,
          "place.scatter.push-bda");
    Check(push.seedLo == 5 && push.nodeId == 0 && push.candidateCount == 64,
          "place.scatter.push-ids");
    Check(push.tileX == 7 && push.tileZ == 8, "place.scatter.push-tile");
}

void TestMeshKernelParity() {
    using namespace tour;
    // Independent reimplementation of placement_mesh_tile.cs.hlsl mainCS.
    ::tour::PlacementMeshData mesh;
    mesh.positions = {glm::vec3(0, 0, 0),
                      glm::vec3(10, 0, 0),
                      glm::vec3(0, 0, 10),
                      glm::vec3(20, 0, 0),
                      glm::vec3(21, 0, 0),
                      glm::vec3(20, 0, 1)};
    mesh.indices = {0, 1, 2, 3, 4, 5};
    ::tour::BuildMeshAliasTable(mesh);
    ::tour::PlacementSystem::LayerBinding lb;
    lb.programId = 31;
    lb.program.graphSeed = 4242;
    lb.program.nodeId = 1;
    lb.program.instrs = {::tour::OpConst(0.6f)};
    lb.program.acceptIndex = 0;
    lb.domainKind = ::tour::DomainKind::MeshSurface;
    lb.mesh = &mesh;
    lb.config.candidatesPerTile = 800;
    lb.config.minScale = 0.9f;
    lb.config.maxScale = 1.1f;
    ::tour::Prototype p;
    p.weight = 1.0f;
    lb.prototypes.add(p);
    auto oracle = ::tour::EvaluateTile(lb, ::tour::TileID{0, 0, 0});
    std::vector<::tour::RenderInstance> mirror;
    for (uint32_t i = 0; i < 800; ++i) {
        ::tour::StableID id = ::tour::MakeStableID(4242, 1, ::tour::TileID{0, 0, 0}, 0, i);
        ::tour::DomainSample s = ::tour::SampleMeshSurface(mesh, id);
        float q = ::tour::QuantizeDensity(0.6f);
        if (q < 1.0f && !(::tour::Random01(id, ::tour::RandomChannel::Density) < q))
            continue;
        ::tour::RenderInstance in;
        in.position = s.p;
        in.rotation = ::tour::QuatFromYaw(::tour::YawFromId(id));
        float sc = ::tour::UniformScaleFromId(id, 0.9f, 1.1f);
        in.scale = glm::vec3(sc);
        in.prototypeId = 0;
        in.stableLow = id.w[0];
        in.customB = i;
        mirror.push_back(in);
    }
    bool same = oracle.size() == mirror.size();
    if (same) {
        for (size_t i = 0; i < oracle.size(); ++i)
            if (oracle[i].position != mirror[i].position ||
                oracle[i].rotation != mirror[i].rotation ||
                oracle[i].stableLow != mirror[i].stableLow ||
                oracle[i].customB != mirror[i].customB) {
                same = false;
                break;
            }
    }
    Check(same, "place.meshkernel.parity");
    Check(!oracle.empty(), "place.meshkernel.nonempty");
}

void TestHfKernelParity() {
    using namespace tour;
    ::tour::HeightfieldData hf;
    hf.width = 5;
    hf.height = 5;
    hf.origin = glm::vec3(0, 0, 0);
    hf.spacing = glm::vec2(1.0f, 1.0f);
    hf.heights.resize(25);
    for (uint32_t z = 0; z < 5; ++z)
        for (uint32_t x = 0; x < 5; ++x)
            hf.heights[z * 5 + x] = (float)(x * x) * 0.1f + (float)z * 0.3f;
    ::tour::HeightfieldDomain dom;
    dom.field = &hf;
    dom.extentMin = glm::vec2(0, 0);
    dom.extentMax = glm::vec2(4, 4);
    ::tour::PlacementSystem::LayerBinding lb;
    lb.programId = 32;
    lb.program.graphSeed = 99;
    lb.program.nodeId = 4;
    lb.program.instrs = {::tour::OpConst(0.8f)};
    lb.program.acceptIndex = 0;
    lb.domainKind = ::tour::DomainKind::Heightfield;
    lb.heightfield = &dom;
    lb.config.candidatesPerTile = 500;
    ::tour::Prototype p;
    p.weight = 1.0f;
    lb.prototypes.add(p);
    auto oracle = ::tour::EvaluateTile(lb, ::tour::TileID{1, 0, 1});
    std::vector<::tour::RenderInstance> mirror;
    for (uint32_t i = 0; i < 500; ++i) {
        ::tour::StableID id = ::tour::MakeStableID(99, 4, ::tour::TileID{1, 0, 1}, 0, i);
        ::tour::DomainSample s = dom.sample(id);
        float q = ::tour::QuantizeDensity(0.8f);
        if (q < 1.0f && !(::tour::Random01(id, ::tour::RandomChannel::Density) < q))
            continue;
        ::tour::RenderInstance in;
        in.position = s.p;
        in.rotation = ::tour::QuatFromYaw(::tour::YawFromId(id));
        float sc = ::tour::UniformScaleFromId(id, 0.8f, 1.2f);
        in.scale = glm::vec3(sc);
        in.prototypeId = 0;
        in.stableLow = id.w[0];
        in.customB = i;
        mirror.push_back(in);
    }
    bool same = oracle.size() == mirror.size();
    if (same) {
        for (size_t i = 0; i < oracle.size(); ++i)
            if (oracle[i].position != mirror[i].position ||
                oracle[i].rotation != mirror[i].rotation ||
                oracle[i].stableLow != mirror[i].stableLow) {
                same = false;
                break;
            }
    }
    Check(same, "place.hfkernel.parity");
    Check(!oracle.empty(), "place.hfkernel.nonempty");
}

void TestConBridge() {
    using namespace tour;
    Check(sizeof(::tour::PlacementConParams) == 64, "place.con.params-64B");
    Check(sizeof(::tour::PlacementConPush) == 64, "place.con.push-64B");
    Check(offsetof(::tour::PlacementConPush, flag2) == 24, "place.con.flag2-offset");
    Check(offsetof(::tour::PlacementConPush, countBuf) == 40, "place.con.count-offset");
    Check(::tour::kPlacementConMaxCells == 262144, "place.con.max-cells");
    // Volume eligibility.
    ::tour::ConstraintVolume ok;
    ok.origin = glm::vec3(0, -64, 0);
    ok.dimX = 18;
    ok.dimY = 34;
    ok.dimZ = 18;
    ok.spacing = 4.0f;
    Check(::tour::PlacementConstraint::VolumeFitsGpu(ok), "place.con.fits");
    ::tour::ConstraintVolume unbounded; // zero dims
    unbounded.spacing = 4.0f;
    Check(!::tour::PlacementConstraint::VolumeFitsGpu(unbounded), "place.con.unbounded-refuses");
    ::tour::ConstraintVolume huge = ok;
    huge.dimX = 65; // flattened grid: X may exceed 64 when total fits
    Check(::tour::PlacementConstraint::VolumeFitsGpu(huge), "place.con.rectangular-axis-fits");
    huge.dimX = 9999;
    Check(!::tour::PlacementConstraint::VolumeFitsGpu(huge), "place.con.oversized-axis-refuses");
    ::tour::ConstraintVolume cells = ok;
    cells.dimX = 64;
    cells.dimY = 64;
    cells.dimZ = 64; // 262144 cells exactly
    Check(::tour::PlacementConstraint::VolumeFitsGpu(cells), "place.con.max-exact-fits");
    cells.dimZ = 65; // 266240 > max
    Check(!::tour::PlacementConstraint::VolumeFitsGpu(cells), "place.con.cellcount-refuses");
    // Params fill + push build.
    ::tour::PlacementSystem::LayerBinding lb;
    lb.program.graphSeed = 0xFEDCBA9876543210ull;
    lb.program.nodeId = 9;
    ::tour::PlacementConParams prm;
    Check(::tour::PlacementConstraint::FillConParams(lb, ::tour::TileID{5, -2, 7}, ok, prm),
          "place.con.fill-ok");
    Check(prm.seedLo == 0x76543210ul && prm.seedHi == 0xFEDCBA98ul, "place.con.fill-seed");
    Check(prm.nodeId == 9 && prm.spacing == 4.0f, "place.con.fill-ids");
    Check(prm.dimX == 18 && prm.dimY == 34 && prm.dimZ == 18, "place.con.fill-dims");
    Check(prm.tileX == 5 && prm.tileY == -2 && prm.tileZ == 7, "place.con.fill-tile-roundtrip");
    Check(!::tour::PlacementConstraint::FillConParams(lb, ::tour::TileID{5, -2, 7}, unbounded, prm),
          "place.con.fill-refuses");
    ::tour::PlacementConPush push;
    Check(::tour::PlacementConstraint::BuildConPush(1, 2, 3, 4, 5, 6, push), "place.con.push-ok");
    Check(push.instances == 1 && push.head == 2 && push.next == 3 && push.flag2 == 4 &&
              push.params == 5 && push.countBuf == 6,
          "place.con.push-bda");
    // Layer volume helper: grid bounded, mesh unbounded.
    ::tour::GridDomain grid;
    grid.origin = glm::vec3(0, 0, 0);
    grid.extent = glm::vec2(64, 64);
    ::tour::PlacementSystem::LayerBinding glb;
    glb.domainKind = ::tour::DomainKind::Grid;
    glb.grid = &grid;
    glb.config.minSpacing = 4.0f;
    ::tour::ConstraintVolume gv = ::tour::ConstraintVolumeForLayer(glb);
    Check(gv.dimX == 18 && gv.dimZ == 18 && gv.spacing == 4.0f, "place.con.layer-grid-vol");
    Check(::tour::PlacementConstraint::VolumeFitsGpu(gv), "place.con.layer-grid-fits");
    ::tour::PlacementMeshData mesh;
    ::tour::PlacementSystem::LayerBinding mlb;
    mlb.domainKind = ::tour::DomainKind::MeshSurface;
    mlb.mesh = &mesh;
    mlb.config.minSpacing = 4.0f;
    ::tour::ConstraintVolume mv = ::tour::ConstraintVolumeForLayer(mlb);
    Check(mv.dimX == 0 && mv.spacing == 4.0f, "place.con.layer-mesh-unbounded");
    ::tour::HeightfieldData hf;
    hf.width = 4;
    hf.height = 4;
    hf.origin = glm::vec3(0.0f);
    hf.spacing = glm::vec2(1.0f);
    hf.heights.assign(16, 10.0f);
    ::tour::HeightfieldDomain hd;
    hd.field = &hf;
    hd.extentMin = glm::vec2(0.0f);
    hd.extentMax = glm::vec2(64.0f);
    ::tour::PlacementSystem::LayerBinding hlb;
    hlb.domainKind = ::tour::DomainKind::Heightfield;
    hlb.heightfield = &hd;
    hlb.config.minSpacing = 1.0f;
    const ::tour::ConstraintVolume hv = ::tour::ConstraintVolumeForLayer(hlb);
    Check(hv.dimX == 66 && hv.dimY == 3 && hv.dimZ == 66 && hv.origin.y == 9.0f,
          "place.con.heightfield-tight-vertical-band");
    Check(::tour::PlacementConstraint::VolumeFitsGpu(hv), "place.con.heightfield-one-meter-fits");
}

namespace {
// Independent O(n^2) reference for the snapshot rule: no grids, no maps,
// no shared code with ::tour::ApplyMinDistance. Bounded volumes use an explicit
// linear key; unbounded uses raw cell coords.
std::vector<uint32_t> BruteForceSurvivors(const std::vector<glm::vec3>& pos,
                                          const std::vector<tour::StableID>& ids,
                                          float spacing,
                                          const tour::ConstraintVolume& vol) {
    using namespace tour;
    const size_t n = pos.size();
    const bool bounded = vol.dimX > 0 && vol.dimY > 0 && vol.dimZ > 0 && vol.spacing > 0.0f;
    const float cs = bounded ? vol.spacing : spacing;
    struct Cell {
        int64_t x, y, z;
    };
    std::vector<Cell> cells(n);
    std::vector<uint8_t> inVol(n, 1);
    for (size_t i = 0; i < n; ++i) {
        if (bounded) {
            int64_t ix = (int64_t)std::floor((pos[i].x - vol.origin.x) / vol.spacing);
            int64_t iy = (int64_t)std::floor((pos[i].y - vol.origin.y) / vol.spacing);
            int64_t iz = (int64_t)std::floor((pos[i].z - vol.origin.z) / vol.spacing);
            cells[i] = {ix, iy, iz};
            if (ix < 0 || iy < 0 || iz < 0 || ix >= vol.dimX || iy >= vol.dimY || iz >= vol.dimZ)
                inVol[i] = 0;
        } else {
            cells[i] = {(int64_t)std::floor(pos[i].x / cs),
                        (int64_t)std::floor(pos[i].y / cs),
                        (int64_t)std::floor(pos[i].z / cs)};
        }
    }
    auto beats = [&](size_t a, size_t b) { // true when b beats a
        uint64_t pa = ::tour::PriorityOf(ids[a]), pb = ::tour::PriorityOf(ids[b]);
        return pb > pa || (pb == pa && b < a);
    };
    std::vector<uint8_t> winner(n, 0);
    for (size_t i = 0; i < n; ++i) {
        if (!inVol[i])
            continue;
        bool win = true;
        for (size_t j = 0; j < n; ++j) {
            if (j == i || !inVol[j])
                continue;
            if (cells[j].x == cells[i].x && cells[j].y == cells[i].y && cells[j].z == cells[i].z &&
                beats(i, j)) {
                win = false;
                break;
            }
        }
        winner[i] = win ? 1 : 0;
    }
    std::vector<uint8_t> alive(n, 0);
    const float minD2 = spacing * spacing;
    for (size_t i = 0; i < n; ++i) {
        if (!winner[i])
            continue;
        bool live = true;
        for (size_t j = 0; j < n; ++j) {
            if (j == i || !winner[j])
                continue;
            glm::vec3 d = pos[i] - pos[j];
            if (glm::dot(d, d) < minD2 && beats(i, j)) {
                live = false;
                break;
            }
        }
        alive[i] = live ? 1 : 0;
    }
    std::vector<uint32_t> out;
    for (size_t i = 0; i < n; ++i)
        if (alive[i] || !inVol[i])
            out.push_back((uint32_t)i);
    return out;
}
} // namespace

void TestConBruteForce() {
    using namespace tour;
    // Seeded pseudo-random point sets (::tour::SplitMix32 chain — hermetic, no <random>).
    for (uint32_t trial = 0; trial < 6; ++trial) {
        uint32_t s = 0xC0FFEEu + trial * 0x9e3779b9u;
        auto rnd = [&]() {
            s = ::tour::SplitMix32(s + 0x85ebca6bu);
            return (s >> 8) * (1.0f / 16777216.0f);
        };
        const size_t N = 120 + trial * 40;
        std::vector<glm::vec3> pos;
        std::vector<::tour::StableID> ids;
        for (size_t i = 0; i < N; ++i) {
            float x = rnd() * 40.0f, z = rnd() * 40.0f;
            if (trial % 2 == 1 && i % 7 == 0) {
                x += 500.0f;
                z += 500.0f;
            } // outsiders
            pos.push_back(glm::vec3(x, 0.0f, z));
            ids.push_back(
                ::tour::MakeStableID(1000 + trial, 3, ::tour::TileID{0, 0, 0}, 0, (uint32_t)i));
        }
        // Bounded.
        ::tour::ConstraintVolume vol;
        vol.origin = glm::vec3(0, -64, 0);
        vol.dimX = 22;
        vol.dimY = 66;
        vol.dimZ = 22;
        vol.spacing = 2.0f;
        std::vector<::tour::RenderInstance> inst;
        for (auto& p : pos) {
            ::tour::RenderInstance in;
            in.position = p;
            in.scale = glm::vec3(1);
            inst.push_back(in);
        }
        std::vector<::tour::RenderInstance> instCopy = inst;
        std::vector<::tour::StableID> idsCopy =
            ids; // ::tour::ApplyMinDistance compacts ids in parallel
        ::tour::ApplyMinDistance(inst, ids, 2.0f, vol);
        std::vector<uint32_t> ref = BruteForceSurvivors(pos, idsCopy, 2.0f, vol);
        bool same = inst.size() == ref.size();
        if (same) {
            // Both ascending-index ordered: compare positions directly.
            size_t ri = 0;
            for (size_t i = 0; i < pos.size() && same; ++i) {
                bool kept = (ri < ref.size() && ref[ri] == i);
                if (kept) {
                    if (inst[ri].position != pos[i])
                        same = false;
                    ++ri;
                }
            }
        }
        char name[64];
        snprintf(name, sizeof(name), "place.con.brute-bounded-%u", trial);
        Check(same, name);
        // Unbounded.
        ::tour::ConstraintVolume unvol;
        unvol.spacing = 2.0f;
        std::vector<::tour::RenderInstance> inst2 = instCopy;
        std::vector<::tour::StableID> ids2 = idsCopy;
        ::tour::ApplyMinDistance(inst2, ids2, 2.0f, unvol);
        std::vector<uint32_t> ref2 = BruteForceSurvivors(pos, idsCopy, 2.0f, unvol);
        bool same2 = inst2.size() == ref2.size();
        if (same2) {
            size_t ri = 0;
            for (size_t i = 0; i < pos.size() && same2; ++i) {
                if (ri < ref2.size() && ref2[ri] == i) {
                    if (inst2[ri].position != pos[i])
                        same2 = false;
                    ++ri;
                }
            }
        }
        snprintf(name, sizeof(name), "place.con.brute-unbounded-%u", trial);
        Check(same2, name);
    }
    // Degenerate inputs.
    {
        std::vector<::tour::RenderInstance> empty;
        std::vector<::tour::StableID> emptyIds;
        ::tour::ConstraintVolume vol;
        ::tour::ApplyMinDistance(empty, emptyIds, 2.0f, vol);
        Check(empty.empty(), "place.con.brute-empty");
    }
}

void TestDrawFeed() {
    using namespace tour;
    Check(sizeof(::tour::PlacementVsPush) == 48, "place.draw.push-48B");
    Check(offsetof(::tour::PlacementVsPush, ground) == 32, "place.draw.roots-offset");
    Check(offsetof(::tour::PlacementVsPush, contacts) == 40, "place.draw.contacts-offset");
    Check(offsetof(::tour::PlacementVsPush, visible) == 0, "place.draw.visible-offset");
    Check(offsetof(::tour::PlacementVsPush, instances) == 8, "place.draw.instances-offset");
    Check(offsetof(::tour::PlacementVsPush, cullFlags) == 28, "place.draw.flags-offset");
    Check(::tour::kPlacementVsPushOffset == 192, "place.draw.tail-offset");
    // PR03 chain ABI: the bins slab, the indirect command, the cull push.
    // The bins slab is sized to ::tour::kPlacementMaxProtos (1024) — the runtime
    // prototype count, not the fixed 8 — so the per-tile bin capacity is
    // 3*1024 words + the total + pad.
    Check(sizeof(::tour::PlacementBinsGpu) ==
              (3u * ::tour::kPlacementMaxProtos + 8u + ::tour::kPlacementCrownBins) *
                  sizeof(uint32_t),
          "place.draw.bins-sized-to-max-protos");
    Check(sizeof(::tour::PlacementProtoRow) == 48, "place.draw.proto-row-48B");
    Check(sizeof(::tour::PlacementIndirectCmd) == 20 && ::tour::kPlacementIndirectStride == 20,
          "place.draw.indirect-20B");
    constexpr auto hiz = ::tour::PlacementHizInfo(1921, 1081, 12);
    Check((hiz & 0x3fffu) == 1921 && ((hiz >> 14) & 0x3fffu) == 1081 && (hiz >> 28) == 12,
          "place.draw.hiz-odd-extent");
    Check(!::tour::PlacementHizInfo(0, 1, 1) && !::tour::PlacementHizInfo(1, 16384, 1) &&
              !::tour::PlacementHizInfo(1, 1, 16) && !::tour::PlacementCullPush{}.hizInfo,
          "place.draw.hiz-fail-open");
    Check(sizeof(::tour::PlacementCullPush) == 120, "place.draw.cull-push-120B");
    Check(offsetof(::tour::PlacementCullPush, protoTable) == 48 &&
              offsetof(::tour::PlacementCullPush, camPos) == 80,
          "place.draw.cull-push-tail");
    Check(sizeof(::tour::PlacementScatterVisPush) == 64, "place.draw.scatter-vis-64B");
    // The prototype table (PR2: bounds/distance + index ranges moved off the
    // 256-byte push onto a BDA buffer, so the draw-build push is a 32-byte
    // header carrying the table's BDA).
    Check(sizeof(::tour::PlacementDrawBuildPush) == 32, "place.draw.build-push-32B");
    Check(offsetof(::tour::PlacementDrawBuildPush, protoTable) == 16,
          "place.draw.build-push-table-offset");
    // FillCullPush: the per-proto metadata now rides a BDA table, so the
    // push carries its address + count (the cooked-mesh bounds -> spheres
    // move to SeedIndirect's table build).
    {
        ::tour::PlacementSystem::LayerBinding lb;
        lb.config.maxScale = 2.5f;
        ::tour::Prototype a;
        a.boundsMin = glm::vec3(-1, 0, -1);
        a.boundsMax = glm::vec3(1, 2, 1);
        a.maxDrawDistance = 40.0f;
        ::tour::Prototype b;
        b.boundsMin = glm::vec3(-0.5f);
        b.boundsMax = glm::vec3(0.5f);
        ::tour::Prototype c;
        c.boundsMin = glm::vec3(-2, -2, -2);
        c.boundsMax = glm::vec3(2, 2, 2);
        c.maxDrawDistance = 120.0f;
        lb.prototypes.add(a);
        lb.prototypes.add(b);
        lb.prototypes.add(c);
        ::tour::PlacementCullPush cp;
        FillCullPush(lb,
                     0x11,
                     0x22,
                     0x33,
                     0x44,
                     0x55,
                     0x66,
                     2,
                     0x77,
                     3,
                     glm::vec3(7, 8, 9),
                     ::tour::kPlacementCullFrustum | ::tour::kPlacementCullAlive,
                     cp);
        Check(cp.instances == 0x11 && cp.count == 0x22 && cp.mask == 0x33 && cp.bins == 0x44 &&
                  cp.alive == 0x55 && cp.renderViews == 0x66,
              "place.draw.cull-fill-bdas");
        Check(cp.protoTable == 0x77 && cp.protoCount == 3 && cp.renderViewIndex == 2 &&
                  cp.cullFlags == (::tour::kPlacementCullFrustum | ::tour::kPlacementCullAlive),
              "place.draw.cull-fill-flags");
        Check(cp.camPos == glm::vec3(7, 8, 9) && cp.maxInstanceScale == 2.5f,
              "place.draw.cull-fill-view");
    }
    // Matrix convention: yaw=0 -> identity rotation + translation.
    glm::mat4 m0 =
        ::tour::ComposeInstanceMatrix(glm::vec3(1, 2, 3), ::tour::QuatFromYaw(0.0f), glm::vec3(2));
    Check(m0[3] == glm::vec4(1, 2, 3, 1), "place.draw.matrix-translation");
    Check(std::abs(m0[0].x - 2.0f) < 1e-6f && std::abs(m0[1].y - 2.0f) < 1e-6f,
          "place.draw.matrix-scale");
    Check(std::abs(m0[0].z) < 1e-6f && std::abs(m0[2].x) < 1e-6f, "place.draw.matrix-yaw0");
    // yaw=pi/2 rotates +X to -Z (right-handed RotY, matches the VS).
    glm::mat4 m1 =
        ::tour::ComposeInstanceMatrix(glm::vec3(0), ::tour::QuatFromYaw(1.5707963f), glm::vec3(1));
    Check(std::abs(m1[0].x) < 1e-5f && std::abs(m1[0].z + 1.0f) < 1e-5f, "place.draw.matrix-yaw90");
    // Round-trip through the VS formula implicitly: column-major layout.
    Check(m1[3] == glm::vec4(0, 0, 0, 1), "place.draw.matrix-origin");

    // Multi-prototype tile: sorted runs, bounds, coarse cull.
    ::tour::GridDomain grid;
    grid.origin = glm::vec3(0, 0, 0);
    grid.extent = glm::vec2(64, 64);
    grid.cellsX = 16;
    grid.cellsZ = 16;
    ::tour::PlacementSystem sys;
    ::tour::PlacementSystem::LayerBinding lb;
    lb.programId = 55;
    lb.program.graphSeed = 31337;
    lb.program.nodeId = 1;
    lb.program.instrs = {::tour::OpConst(0.9f)};
    lb.program.acceptIndex = 0;
    lb.domainKind = ::tour::DomainKind::Grid;
    lb.grid = &grid;
    lb.config.candidatesPerTile = 1024;
    ::tour::Prototype p0;
    p0.weight = 1.0f;
    ::tour::Prototype p1;
    p1.weight = 1.0f;
    ::tour::Prototype p2;
    p2.weight = 1.0f;
    lb.prototypes.add(p0);
    lb.prototypes.add(p1);
    lb.prototypes.add(p2);
    sys.registerLayer(lb);
    ::tour::DependencyVersions deps;
    ::tour::TileID t{0, 0, 0};
    sys.generateTile(55, t, deps);
    const ::tour::PlacementTile* tile = sys.findTile(55, t);
    Check(tile && !tile->instances.empty(), "place.draw.tile-nonempty");
    // Sorted by (proto, ::tour::StableID): protos non-decreasing.
    bool sorted = true;
    if (tile) {
        for (size_t i = 1; i < tile->instances.size(); ++i)
            if (tile->instances[i].prototypeId < tile->instances[i - 1].prototypeId) {
                sorted = false;
                break;
            }
    }
    Check(sorted, "place.draw.sorted-by-proto");
    // Bounds enclose everything.
    bool enclosed = true;
    if (tile) {
        for (auto& in : tile->instances) {
            if (in.position.x < tile->boundsMin.x || in.position.x > tile->boundsMax.x ||
                in.position.y < tile->boundsMin.y || in.position.y > tile->boundsMax.y ||
                in.position.z < tile->boundsMin.z || in.position.z > tile->boundsMax.z) {
                enclosed = false;
                break;
            }
        }
    }
    Check(enclosed, "place.draw.bounds-enclose");
    // Collect: runs cover all instances, contiguous, proto-matching.
    std::vector<::tour::TileDrawSet> sets;
    ::tour::CollectTileDrawSets(sys, 55, nullptr, sets);
    Check(sets.size() == 1, "place.draw.one-set");
    bool runsOk = false;
    if (!sets.empty()) {
        size_t total = 0;
        runsOk = true;
        for (auto& r : sets[0].runs) {
            total += r.count;
            for (uint32_t k = 0; k < r.count; ++k)
                if (tile->instances[r.start + k].prototypeId != r.prototypeId)
                    runsOk = false;
        }
        runsOk = runsOk && total == tile->instances.size();
        // Proto-ascending across runs.
        for (size_t k = 1; k < sets[0].runs.size(); ++k)
            if (sets[0].runs[k].prototypeId <= sets[0].runs[k - 1].prototypeId)
                runsOk = false;
    }
    Check(runsOk, "place.draw.runs-cover");
    // Coarse cull: rejecting test yields nothing; accepting yields the set.
    std::vector<::tour::TileDrawSet> culled;
    ::tour::CollectTileDrawSets(sys, 55, [](const glm::vec3&, float) { return false; }, culled);
    Check(culled.empty(), "place.draw.coarse-cull-empty");
    // aliveBDA passthrough (white-box: GPU-constrained tiles carry flag2).
    const_cast<::tour::PlacementTile*>(tile)->aliveBDA = 0xDEAD;
    std::vector<::tour::TileDrawSet> alive;
    ::tour::CollectTileDrawSets(sys, 55, nullptr, alive);
    Check(!alive.empty() && alive[0].aliveBDA == 0xDEAD, "place.draw.alive-passthrough");
    const_cast<::tour::PlacementTile*>(tile)->aliveBDA = 0;
    // Radius sane: covers the 64m tile, not absurd.
    Check(!alive.empty() && alive[0].radius > 30.0f && alive[0].radius < 100.0f,
          "place.draw.radius-sane");
}

void TestTerrainUpload() {
    using namespace tour;
    ::tour::TerrainParams p;
    p.origin = glm::vec2(10, 20);
    p.size = 32.0f;
    p.res = 9;
    p.height = 5.0f;
    p.freq = 0.05f;
    p.seed = 42;
    tour::MeshData up;
    Check(::tour::BuildTerrainUpload(p, up), "place.terr.upload-ok");
    Check(up.vertices.size() == 81, "place.terr.vert-count");
    Check(up.indices.size() == 8u * 8u * 6u, "place.terr.index-count");
    Check(up.surfaces.size() == 1, "place.terr.single-surface");
    Check(up.surfaces[0].firstIndex == 0 && up.surfaces[0].baseVertex == 0 &&
              up.surfaces[0].indexCount == up.indices.size(),
          "place.terr.surface-range");
    // Local frame: x/z in [0,size].
    bool frameOk = up.aabbMin.x == 0.0f && up.aabbMin.z == 0.0f && up.aabbMax.x == 32.0f &&
                   up.aabbMax.z == 32.0f;
    Check(frameOk, "place.terr.local-frame");
    Check(up.aabbMin.y >= 0.0f && up.aabbMax.y <= 5.0f, "place.terr.height-range");
    // Normals unit, indices in range, UVs in [0,1].
    bool blobOk = true;
    for (const tour::MeshVertex& v : up.vertices) {
        if (std::abs(glm::length(v.normal) - 1.0f) > 1e-4f) {
            blobOk = false;
            break;
        }
        if (v.texCoord.x < 0.0f || v.texCoord.x > 1.0f || v.texCoord.y < 0.0f ||
            v.texCoord.y > 1.0f) {
            blobOk = false;
            break;
        }
    }
    for (uint32_t ix : up.indices)
        if (ix >= up.vertices.size()) {
            blobOk = false;
            break;
        }
    Check(blobOk, "place.terr.blob-valid");
    // Winding: first triangle's geometric normal points +Y (front from above).
    {
        const glm::vec3& a = up.vertices[up.indices[0]].pos;
        const glm::vec3& b = up.vertices[up.indices[1]].pos;
        const glm::vec3& c = up.vertices[up.indices[2]].pos;
        const glm::vec3 fn = glm::cross(b - a, c - a);
        Check(fn.y > 0.0f, "place.terr.winding-up");
    }
    // Determinism: identical positions on rebuild.
    tour::MeshData up2;
    Check(::tour::BuildTerrainUpload(p, up2), "place.terrain.rebuild-ok");
    bool same = up2.vertices.size() == up.vertices.size();
    if (same) {
        for (size_t k = 0; k < up.vertices.size(); ++k)
            if (up2.vertices[k].pos != up.vertices[k].pos) {
                same = false;
                break;
            }
    }
    Check(same, "place.terr.deterministic");
    // Vertex heights match the heightfield at absolute coords (interior
    // verts; the far edge clamps to avoid OOB reads by design).
    ::tour::HeightfieldData hf = ::tour::BuildTerrainHeights(p);
    bool match = true;
    for (uint32_t z = 0; z + 1 < 9; ++z)
        for (uint32_t x = 0; x + 1 < 9; ++x) {
            const tour::MeshVertex& v = up.vertices[z * 9 + x];
            const float h = hf.sampleHeight(10.0f + v.pos.x, 20.0f + v.pos.z);
            if (std::abs(h - v.pos.y) > 1e-4f) {
                match = false;
                break;
            }
        }
    Check(match, "place.terr.matches-field");
}

void TestTerrainGroups() {
    using namespace tour;
    // 64m, 65 samples, 2x2 tiles: each tile spans 32 intervals; tile 0
    // covers samples [0..32], tile 1 [32..64] — shared edge sample.
    ::tour::TerrainGroupData g;
    g.params.origin = glm::vec2(10, 20);
    g.params.size = 64.0f;
    g.params.res = 65;
    g.params.height = 5.0f;
    g.params.freq = 0.05f;
    g.params.seed = 42;
    g.tilesX = 2;
    g.tilesZ = 2;
    g.heights = ::tour::BuildTerrainHeights(g.params);
    uint32_t x0, x1, z0, z1;
    ::tour::TerrainTileRange(g, 0, 0, x0, x1, z0, z1);
    Check(x0 == 0 && x1 == 32 && z0 == 0 && z1 == 32, "place.tgroup.range00");
    ::tour::TerrainTileRange(g, 1, 1, x0, x1, z0, z1);
    Check(x0 == 32 && x1 == 64 && z0 == 32 && z1 == 64, "place.tgroup.range11");
    // Edge continuity: tile00's last COLUMN (global x=32) matches tile
    // (1,0)'s first column — same global samples => identical heights
    // and normals across the shared border.
    tour::MeshData t00, t10;
    Check(::tour::BuildTerrainTileUpload(g, 0, 0, t00), "place.tgroup.upload00");
    Check(::tour::BuildTerrainTileUpload(g, 1, 0, t10), "place.tgroup.upload10");
    Check(t00.vertices.size() == 33u * 33u, "place.tgroup.tile-verts");
    Check(t00.aabbMin.x == 0.0f && t00.aabbMax.x == 32.0f && t00.aabbMin.z == 0.0f &&
              t00.aabbMax.z == 32.0f,
          "place.tgroup.tile-frame");
    bool edge = true;
    for (uint32_t k = 0; k < 33; ++k) {
        const auto& a = t00.vertices[k * 33 + 32]; // x=32 edge of tile00
        const auto& b = t10.vertices[k * 33 + 0];  // x=32 edge of tile10
        if (a.pos.y != b.pos.y || a.normal != b.normal) {
            edge = false;
            break;
        }
    }
    Check(edge, "place.tgroup.edge-continuity");
    // Degenerate tile index rejected.
    tour::MeshData dummy;
    Check(!::tour::BuildTerrainTileUpload(g, 2, 0, dummy), "place.tgroup.bad-tile");
    // 1x1 group == legacy single-node upload (same vertex count/AABB).
    tour::MeshData single, t11;
    Check(::tour::BuildTerrainTileUpload(g, 1, 1, t11), "place.tgroup.upload11");
    Check(::tour::BuildTerrainUpload(g.params, single), "place.tgroup.single-ok");
    Check(single.vertices.size() == 65u * 65u, "place.tgroup.single-verts");

    // ---- the NON-DIVISIBLE split: 64 samples / 64 m / 4x4 tiles ----
    // 63 intervals do NOT divide by 4: the integer sample split puts
    // tile 0's edge at sample 15 (= 15.238 m) while the even metric
    // split would put tile 1 at 16 m — a 0.76 m GAP. TerrainTileOrigin
    // (position by actual first sample) must seam every border exactly.
    ::tour::TerrainGroupData g4;
    g4.params.origin = glm::vec2(10, 20);
    g4.params.size = 64.0f;
    g4.params.res = 64;
    g4.params.height = 5.0f;
    g4.params.freq = 0.05f;
    g4.params.seed = 43;
    g4.tilesX = 4;
    g4.tilesZ = 4;
    g4.heights = ::tour::BuildTerrainHeights(g4.params);
    const float sp4 = g4.heights.spacing.x; // 64/63
    ::tour::TerrainTileRange(g4, 0, 0, x0, x1, z0, z1);
    Check(x0 == 0 && x1 == 15, "place.tgroup.nondiv-range0"); // 63/4=15
    ::tour::TerrainTileRange(g4, 1, 0, x0, x1, z0, z1);
    Check(x0 == 15 && x1 == 31, "place.tgroup.nondiv-range1"); // 126/4=31
    ::tour::TerrainTileRange(g4, 3, 3, x0, x1, z0, z1);
    Check(x0 == 47 && x1 == 63 && z0 == 47 && z1 == 63, "place.tgroup.nondiv-range3");
    const uint32_t hz4 = 15u - 0u + 1u; // every tz=0 tile spans z [0..15]
    // ::tour::World-space seam contract: for every internal border, tile tx's
    // RIGHT edge coincides EXACTLY with tile tx+1's LEFT edge (no gap,
    // no overlap), and the shared boundary VERTICES match (height +
    // normal + world XZ). Vertex world pos = groupOrigin + tileOrigin
    // + local — the caller positioning contract.
    {
        tour::MeshData t[4];
        glm::vec2 org[4];
        uint32_t w[4];
        bool built = true;
        for (uint32_t tx = 0; tx < 4; ++tx) {
            built = built && ::tour::BuildTerrainTileUpload(g4, tx, 0, t[tx]);
            org[tx] = ::tour::TerrainTileOrigin(g4, tx, 0);
            uint32_t rx0, rx1, rz0, rz1;
            ::tour::TerrainTileRange(g4, tx, 0, rx0, rx1, rz0, rz1);
            w[tx] = rx1 - rx0 + 1;
        }
        Check(built, "place.tgroup.nondiv-builds");
        Check(org[0] == glm::vec2(0.0f, 0.0f), "place.tgroup.nondiv-origin0");
        // The seam-gap regression: the even split would be 16 m; the
        // sample-true offset is 15 * 64/63 ~= 15.238 m.
        Check(std::abs(org[1].x - 15.0f * sp4) < 1e-5f && std::abs(org[1].x - 16.0f) > 0.5f,
              "place.tgroup.nondiv-origin-sample-true");
        bool seam = true;
        for (uint32_t tx = 0; tx + 1 < 4 && seam; ++tx) {
            // Edge coincidence: prev tile's max X == next tile's origin.
            if (std::abs((org[tx].x + t[tx].aabbMax.x) - org[tx + 1].x) > 1e-5f) {
                seam = false;
                break;
            }
            // Boundary vertices: prev's last column vs next's first
            // column (same global samples -> identical heights/normals,
            // identical world XZ after the origin offset).
            for (uint32_t k = 0; k < hz4; ++k) {
                const auto& a = t[tx].vertices[size_t(k) * w[tx] + w[tx] - 1];
                const auto& b = t[tx + 1].vertices[size_t(k) * w[tx + 1]];
                if (a.pos.y != b.pos.y || a.normal != b.normal ||
                    std::abs((org[tx].x + a.pos.x) - (org[tx + 1].x + b.pos.x)) > 1e-5f) {
                    seam = false;
                    break;
                }
            }
        }
        Check(seam, "place.tgroup.nondiv-x-seam");
        // Same contract along Z (tiles (0,tz) vs (0,tz+1)).
        bool seamZ = true;
        for (uint32_t tz = 0; tz + 1 < 4 && seamZ; ++tz) {
            tour::MeshData za, zb;
            if (!::tour::BuildTerrainTileUpload(g4, 0, tz, za) ||
                !::tour::BuildTerrainTileUpload(g4, 0, tz + 1, zb)) {
                seamZ = false;
                break;
            }
            const glm::vec2 oa = ::tour::TerrainTileOrigin(g4, 0, tz);
            const glm::vec2 ob = ::tour::TerrainTileOrigin(g4, 0, tz + 1);
            if (std::abs((oa.y + za.aabbMax.z) - ob.y) > 1e-5f) {
                seamZ = false;
                break;
            }
        }
        Check(seamZ, "place.tgroup.nondiv-z-seam");
        // The full group span is covered exactly: [0, size] on both axes.
        tour::MeshData last;
        Check(::tour::BuildTerrainTileUpload(g4, 3, 3, last), "place.tgroup.nondiv-last");
        const glm::vec2 lastOrg = ::tour::TerrainTileOrigin(g4, 3, 3);
        Check(std::abs(lastOrg.x + last.aabbMax.x - 64.0f) < 1e-4f &&
                  std::abs(lastOrg.y + last.aabbMax.z - 64.0f) < 1e-4f,
              "place.tgroup.nondiv-full-span");
    }

    // ---- UNEQUAL X/Z tile counts: 2x3 over 65 samples ----
    {
        ::tour::TerrainGroupData gu;
        gu.params = g.params; // 64 m, 65 samples, seed 42
        gu.heights = ::tour::BuildTerrainHeights(gu.params);
        gu.tilesX = 2; // 64/2 = 32 (divisible)
        gu.tilesZ = 3; // 64/3 -> 21|21|22 intervals (NOT divisible)
        bool seam = true;
        for (uint32_t tz = 0; tz + 1 < 3 && seam; ++tz) {
            tour::MeshData za, zb;
            if (!::tour::BuildTerrainTileUpload(gu, 0, tz, za) ||
                !::tour::BuildTerrainTileUpload(gu, 0, tz + 1, zb)) {
                seam = false;
                break;
            }
            const glm::vec2 oa = ::tour::TerrainTileOrigin(gu, 0, tz);
            const glm::vec2 ob = ::tour::TerrainTileOrigin(gu, 0, tz + 1);
            if (std::abs((oa.y + za.aabbMax.z) - ob.y) > 1e-5f)
                seam = false;
        }
        Check(seam, "place.tgroup.unequal-z-seam");
    }

    // ---- MINIMUM resolutions: degenerate splits are rejected ----
    {
        ::tour::TerrainGroupData gm;
        gm.params.size = 64.0f;
        gm.params.res = 2; // ONE interval: only a 1x1 split is valid
        gm.heights = ::tour::BuildTerrainHeights(gm.params);
        tour::MeshData up;
        gm.tilesX = 1;
        gm.tilesZ = 1;
        Check(::tour::BuildTerrainTileUpload(gm, 0, 0, up) && up.vertices.size() == 4u,
              "place.tgroup.min-res-1x1");
        Check(up.vertices[0].texCoord == glm::vec2(0.0f, 0.0f) &&
                  up.vertices[3].texCoord == glm::vec2(1.0f, 1.0f),
              "place.tgroup.min-res-uvs");
        gm.tilesX = 2; // 2 tiles > 1 interval
        Check(!::tour::BuildTerrainTileUpload(gm, 0, 0, up), "place.tgroup.min-res-reject-2x");
        gm.tilesX = 1;
        gm.tilesZ = 2;
        Check(!::tour::BuildTerrainTileUpload(gm, 0, 0, up), "place.tgroup.min-res-reject-2z");
        // 16 tiles need >= 16 intervals: res 16 (15) rejects, res 17 fits.
        ::tour::TerrainGroupData g16;
        g16.params.size = 64.0f;
        g16.params.res = 16;
        g16.heights = ::tour::BuildTerrainHeights(g16.params);
        g16.tilesX = 16;
        g16.tilesZ = 1;
        Check(!::tour::BuildTerrainTileUpload(g16, 0, 0, up),
              "place.tgroup.tiles-exceed-intervals");
        g16.params.res = 17;
        g16.heights = ::tour::BuildTerrainHeights(g16.params);
        Check(::tour::BuildTerrainTileUpload(g16, 0, 0, up), "place.tgroup.tiles-fit-intervals");
    }
}

void TestTerrainBrush() {
    using namespace tour;
    // Flat field: deterministic raise/flatten/smooth checks.
    ::tour::TerrainGroupData g;
    g.params.origin = glm::vec2(0, 0);
    g.params.size = 64.0f;
    g.params.res = 65;
    g.tilesX = 2;
    g.tilesZ = 2;
    g.heights.width = 65;
    g.heights.height = 65;
    g.heights.origin = glm::vec3(0, 0, 0);
    g.heights.spacing = glm::vec2(1.0f, 1.0f);
    g.heights.heights.assign(65 * 65, 0.0f);
    {
        auto field = g;
        tour::brush::Tip tip;
        auto alpha = std::make_shared<tour::brush::Alpha>();
        tip.alpha = alpha;
        TerrainBrushStamp(field, TerrainBrushOp::Raise, 32, 32, 10, 1, 0, tip);
        Check(field.heights.heights == g.heights.heights, "black alpha protects all heights");
        tip.invert = true;
        TerrainBrushStamp(field, TerrainBrushOp::Rake, 32, 32, 10, 1, 0, tip);
        auto at = [&](int x, int z) { return field.heights.heights[(32 + z) * 65 + 32 + x]; };
        Check(at(0, 0) == -1 && at(2, 0) < 0 && at(0, 2) == 0 && at(0, 4) < 0,
              "rake cuts parallel tracks with untouched gaps");
        field = g;
        TerrainBrushStamp(field, TerrainBrushOp::Rake, 32, 32, 10, 1, 0, tip.oriented(0, 1));
        Check(at(2, 0) == 0 && at(0, 2) < 0, "rake rotates with stroke");
        tip.follow = false;
        Check(tip.oriented(0, 1).angle == 0, "fixed rotation ignores direction");
        for (int i = 0; i < alpha->side * alpha->side; ++i)
            alpha->pixels[i] = i % alpha->side < alpha->side / 2 ? 0 : 255;
        Check(alpha->sample(-.5f, 0) == 0 && alpha->sample(.5f, 0) == 1 &&
                  alpha->sample(0, 0) == .5f,
              "bilinear mask sampling");
    }
    {
        auto field = g;
        auto at = [&](int x) -> float& { return field.heights.heights[32 * 65 + 32 + x]; };
        brush::Tip tip;
        tip.profile = brush::Profile::Crease;
        TerrainBrushStamp(field, TerrainBrushOp::Lower, 32, 32, 10, 1, 0, tip);
        Check(at(0) == -1 && at(6) > 0 && at(10) == 0, "crease cuts a groove with raised banks");
        Check(brush::TipSampler(tip).falloff(.6f) == 0, "unsigned destinations never reverse");
        field = g;
        tip.profile = brush::Profile::Plateau;
        tip.depth = 2;
        at(1) = -4;
        TerrainBrushStamp(field, TerrainBrushOp::Raise, 32, 32, 10, 1, 0, tip);
        Check(at(0) == 1 && at(1) == -4, "depth mask protects the far side of the ledge");
        tip.imbed = 5;
        TerrainBrushStamp(field, TerrainBrushOp::Raise, 32, 32, 10, 1, 0, tip);
        Check(at(0) == 1 && at(1) == -3, "positive imbed moves the band down");
        auto stripe = std::make_shared<brush::Alpha>();
        for (int i = 0; i < stripe->side * stripe->side; ++i)
            stripe->pixels[i] = i % stripe->side < stripe->side / 2 ? 0 : 255;
        tip = {};
        tip.texture = stripe;
        tip.textureMeters = 8;
        tip.textureMix = 1;
        Check(stripe->repeat(-.25f, 0) == 1 && stripe->repeat(.25f, 0) == 0 &&
                  stripe->repeat(0, 0) == .5f,
              "texture wraps bilinearly at negative world coordinates");
        field = g;
        TerrainBrushStamp(field, TerrainBrushOp::Raise, 32, 32, 10, 1, 0, tip);
        TerrainBrushStamp(field, TerrainBrushOp::Raise, 34, 32, 10, 1, 0, tip.oriented(0, 1));
        Check(at(2) == 0 && at(-2) > 1, "overlapping rotated dabs share world texture coordinates");
    }
    // Raise at center: center rises by strength, far samples untouched.
    ::tour::TerrainBrushStamp(g, ::tour::TerrainBrushOp::Raise, 32.0f, 32.0f, 4.0f, 1.0f, 0.0f);
    Check(g.heights.heights[32 * 65 + 32] == 1.0f, "place.brush.raise-center");
    Check(g.heights.heights[0] == 0.0f, "place.brush.raise-far-untouched");
    // Undo box round-trip restores the pre-stamp state exactly.
    uint32_t x0, x1, z0, z1;
    ::tour::TerrainBrushBox(g, 32.0f, 32.0f, 4.0f, x0, x1, z0, z1);
    std::vector<float> box;
    uint32_t bw, bh;
    ::tour::TerrainCopyBox(g, x0, x1, z0, z1, box, bw, bh);
    for (float& v : box)
        v = 0.0f; // "before" was all-zero
    ::tour::TerrainWriteBox(g, x0, x1, z0, z1, box, bw);
    Check(g.heights.heights[32 * 65 + 32] == 0.0f, "place.brush.undo-restores");
    // Determinism: identical stamps from identical starts.
    ::tour::TerrainGroupData a = g, b = g;
    ::tour::TerrainBrushStamp(a, ::tour::TerrainBrushOp::Raise, 10.5f, 12.25f, 6.0f, 2.0f, 0.0f);
    ::tour::TerrainBrushStamp(b, ::tour::TerrainBrushOp::Raise, 10.5f, 12.25f, 6.0f, 2.0f, 0.0f);
    bool same = a.heights.heights == b.heights.heights;
    Check(same, "place.brush.deterministic");
    // Flatten pulls toward the target.
    ::tour::TerrainBrushStamp(a, ::tour::TerrainBrushOp::Flatten, 10.5f, 12.25f, 6.0f, 1.0f, 0.0f);
    const float after = a.heights.heights[12 * 65 + 10];
    Check(after > 0.0f && after < 2.0f, "place.brush.flatten-blends");
    // Smooth reduces the max slope magnitude (3x3 averaging).
    ::tour::TerrainGroupData s;
    s.params = g.params;
    s.heights = g.heights;
    s.heights.heights.assign(65 * 65, 0.0f);
    s.heights.heights[32 * 65 + 32] = 10.0f; // spike
    ::tour::TerrainBrushStamp(s, ::tour::TerrainBrushOp::Smooth, 32.0f, 32.0f, 3.0f, 1.0f, 0.0f);
    Check(s.heights.heights[32 * 65 + 32] < 10.0f, "place.brush.smooth-softens");
    Check(s.heights.heights[32 * 65 + 31] > 0.0f, "place.brush.smooth-spreads");
    // Touched tiles: a stamp in the NW quadrant of a 2x2 split touches
    // exactly tile (0,0).
    std::vector<uint32_t> tiles;
    ::tour::TerrainBrushTouchedTiles(0, 8, 0, 8, 65, 2, 2, tiles);
    Check(tiles.size() == 1 && tiles[0] == 0u, "place.brush.tiles-one");
    // Across both shared edges: touches all four tiles of the 2x2 split.
    ::tour::TerrainBrushTouchedTiles(30, 34, 30, 34, 65, 2, 2, tiles);
    Check(tiles.size() == 4, "place.brush.tiles-across-edge");
    bool hasAll = tiles[0] == 0u && tiles[1] == (1u | (0u << 16)) &&
                  tiles[2] == (0u | (1u << 16)) && tiles[3] == (1u | (1u << 16));
    Check(hasAll, "place.brush.tiles-packed");
}

void TestTerrainRaycast() {
    using namespace tour;
    ::tour::HeightfieldData hf;
    hf.width = 65;
    hf.height = 65;
    hf.origin = glm::vec3(0, 0, 0);
    hf.spacing = glm::vec2(1.0f, 1.0f);
    hf.heights.assign(65 * 65, 5.0f); // flat plateau at y=5
    float t = 0.0f;
    // Straight down from above: hits the plateau.
    Check(::tour::TerrainRaycast(hf, glm::vec3(32, 50, 32), glm::vec3(0, -1, 0), 100.0f, t),
          "place.raycast.hits");
    Check(std::abs(t - 45.0f) < 0.05f, "place.raycast.t");
    // Above the plateau looking up: miss.
    Check(!::tour::TerrainRaycast(hf, glm::vec3(32, 50, 32), glm::vec3(0, 1, 0), 100.0f, t),
          "place.raycast.miss");
    // Grazing ray beyond maxDist: miss.
    Check(!::tour::TerrainRaycast(hf, glm::vec3(-500, 6, 0), glm::vec3(0, 0, 1), 10.0f, t),
          "place.raycast.maxdist");
    // Origin below the surface: immediate hit at t=0.
    Check(::tour::TerrainRaycast(hf, glm::vec3(32, 1, 32), glm::vec3(0, 1, 0), 100.0f, t) &&
              t == 0.0f,
          "place.raycast.start-under");
    // ---- the domain-clip regressions ----
    // Origin OUTSIDE horizontally but BELOW the boundary height: the
    // clamped sampler used to fabricate a hit at t=0 (the boundary wall
    // extruded to infinity). The XZ-domain clip must refuse.
    Check(
        !::tour::TerrainRaycast(hf, glm::vec3(100.0f, 1.0f, 32.0f), glm::vec3(0, -1, 0), 10.0f, t),
        "place.raycast.no-false-hit-outside");
    Check(
        !::tour::TerrainRaycast(hf, glm::vec3(-500.0f, 1.0f, 32.0f), glm::vec3(1, 0, 0), 10.0f, t),
        "place.raycast.outside-march-misses");
    // A ray that never enters the domain sideways: miss.
    Check(
        !::tour::TerrainRaycast(hf, glm::vec3(-10.0f, 6.0f, 32.0f), glm::vec3(-1, 0, 0), 50.0f, t),
        "place.raycast.never-enters");
    // A ray ENTERING the domain from outside: the march starts at the
    // entry param (hit t stays along the original ray). This ray enters
    // at x=0 (t=10) already below the plateau -> hit exactly at entry.
    Check(::tour::TerrainRaycast(
              hf, glm::vec3(-10.0f, 5.5f, 32.0f), glm::vec3(1.0f, -0.1f, 0.0f), 100.0f, t) &&
              std::abs(t - 10.0f) < 1e-3f,
          "place.raycast.entry-clip");
    // ---- the endpoint regressions ----
    // SHORT ray (maxDist < one step, step = 0.5): the final endpoint is
    // still evaluated (the old loop broke on ti > maxDist before ever
    // sampling it). From 5.2 down 0.3 -> 4.9 crosses the plateau at 0.2.
    Check(::tour::TerrainRaycast(hf, glm::vec3(32, 5.2f, 32), glm::vec3(0, -1, 0), 0.3f, t) &&
              std::abs(t - 0.2f) < 0.05f,
          "place.raycast.short-ray-endpoint");
    Check(!::tour::TerrainRaycast(hf, glm::vec3(32, 6.0f, 32), glm::vec3(0, -1, 0), 0.3f, t),
          "place.raycast.short-ray-clean-miss");
    // maxDist NOT a step multiple (2.25 vs step 0.5): the crossing in
    // the final partial interval [2.0, 2.25] is found.
    Check(::tour::TerrainRaycast(hf, glm::vec3(32, 7.2f, 32), glm::vec3(0, -1, 0), 2.25f, t) &&
              std::abs(t - 2.2f) < 0.05f,
          "place.raycast.partial-step-endpoint");
}

// ---------------------------------------------------------------------------
// The WORLD-TILE BRIDGE: a reduced-scale fake world (4x4 H-tiles of 4
// texels -> 1m/texel, 16m world; 2x2 S-tiles of 8 texels -> the same
// 1m pitch) proving the convention bridge — the harvested fields'
// texels ARE the world's texel centers, heights decode through
// baseY/range, and the S-tile paint channels land as the ecotope
// mask's 4 channels (the "ride" contract).
// ---------------------------------------------------------------------------
void TestWorldBridge() {
    using namespace tour;
    using namespace smvk::terrain;

    // ---- the fake world: 4x4 H-tiles x 4 texels (16m world) ----
    TerrainHField field;
    field.meta.worldSize = 16.0f;
    field.meta.originX = -8.0f;
    field.meta.originZ = -8.0f;
    field.meta.hTileSize = 4.0f;
    field.meta.hRes = 4; // 1m/texel
    field.meta.baseY = -40.0f;
    field.meta.range = 420.0f;
    const uint32_t nH = field.tilesPerAxis(); // worldSize/hTileSize = 4
    field.tiles.assign(size_t(nH) * nH,
                       std::vector<uint8_t>(size_t(field.meta.hRes) * field.meta.hRes * 4, 0));
    // Paint h01 = a deterministic ramp by world texel index so the
    // decode path is verifiable: world texel (ix, iz) at 1m ->
    // h01 = (ix + iz) / 30 (kept in 0..1).
    auto worldTexelH01 = [&](int32_t ix, int32_t iz) {
        return float((uint32_t(ix) % 32u) + (uint32_t(iz) % 32u)) / 450.0f;
    };
    for (uint32_t tz = 0; tz < nH; ++tz)
        for (uint32_t tx = 0; tx < nH; ++tx) {
            auto& tile = field.tiles[size_t(tz) * nH + tx];
            for (uint32_t py = 0; py < field.meta.hRes; ++py)
                for (uint32_t pxx = 0; pxx < field.meta.hRes; ++pxx) {
                    const int32_t ix = int32_t(tx * field.meta.hRes + pxx);
                    const int32_t iz = int32_t(tz * field.meta.hRes + py);
                    uint8_t r, g;
                    EncodeRG16(worldTexelH01(ix, iz), r, g);
                    const size_t o = (size_t(py) * field.meta.hRes + pxx) * 4;
                    tile[o] = r;
                    tile[o + 1] = g;
                }
        }
    Check(field.valid(), "place.world.field-valid");

    // ---- the fake paint: 2x2 S-tiles x 8 texels (gBlock 8m -> 1m) ----
    std::vector<std::vector<uint8_t>> sTiles(2 * 2);
    const uint32_t sRes = 8;
    for (uint32_t tz = 0; tz < 2; ++tz)
        for (uint32_t tx = 0; tx < 2; ++tx) {
            auto& tile = sTiles[size_t(tz) * 2 + tx];
            tile.assign(size_t(sRes) * sRes * 4, 0);
            for (uint32_t py = 0; py < sRes; ++py)
                for (uint32_t pxx = 0; pxx < sRes; ++pxx) {
                    const size_t o = (size_t(py) * sRes + pxx) * 4;
                    tile[o + 0] = uint8_t((pxx * 16 + py * 4) % 256); // ch0 paint
                    tile[o + 1] = 77;                                 // ch1 constant
                    tile[o + 2] = 200;                                // ch2 constant
                    tile[o + 3] = 255;                                // ch3 full
                }
        }

    // ---- heights: a 6m window with a 1-texel halo ----
    ::tour::HeightfieldData hf;
    Check(::tour::HarvestWorldHeightfield(
              field, glm::vec2(-2.0f, 0.0f), glm::vec2(4.0f, 6.0f), 1, hf),
          "place.world.hf-harvest-ok");
    Check(hf.valid(), "place.world.hf-valid");
    // The window: x texels [5..12], z texels [7..14] (rect + halo,
    // world-clamped); origin = the base texel's CENTER (+0.5 — the
    // convention bridge).
    Check(hf.width == 8 && hf.height == 8, "place.world.hf-window");
    Check(hf.origin.x == -8.0f + 5.5f && hf.origin.z == -8.0f + 7.5f,
          "place.world.hf-origin-half-texel");
    Check(hf.spacing.x == 1.0f && hf.spacing.y == 1.0f, "place.world.hf-spacing");
    // Placement texel (0,0) == world texel (5,7)'s center: the height at
    // the placement origin equals the RG16-quantized h01 of that texel.
    {
        uint8_t r, g;
        EncodeRG16(worldTexelH01(5, 7), r, g);
        Check(std::abs(hf.sampleHeight(hf.origin.x, hf.origin.z) - HeightToWorld(DecodeH01(r, g))) <
                  1e-5f,
              "place.world.hf-texel-center-identity");
    }
    // Interior bilinear AGREES with the world sampler: the world's own
    // SampleH01 at a world point inside the window (meters via the meta).
    {
        const glm::vec2 worldPt(-1.25f, 2.75f);
        const float worldMeters = HeightToWorld(SampleH01(field, worldPt.x, worldPt.y));
        const float placementMeters = hf.sampleHeight(worldPt.x, worldPt.y);
        Check(std::abs(worldMeters - placementMeters) < 1e-3f,
              "place.world.hf-matches-world-sampler");
    }
    // An out-of-world rect refuses.
    ::tour::HeightfieldData bad;
    Check(!::tour::HarvestWorldHeightfield(
              field, glm::vec2(100.0f, 100.0f), glm::vec2(120.0f, 120.0f), 0, bad),
          "place.world.hf-outside-refuses");

    // ---- ecotope: the same window, no halo ----
    ::tour::WorldMaskGrid grid{&sTiles, 2, sRes};
    // The mask grid's gBlock: worldSize/tilesPerAxis = 8m per S-tile.
    // The bridge derives texel = gBlock/tileRes from the META, so give
    // the meta the matching gBlock (production: 256/256).
    field.meta.gBlock = 8.0f;
    {
        // Four 4 m generation tiles per side. Other painted channels
        // cannot activate the canopy. A corner texel reaches the three
        // neighboring tiles through the bilinear sampling halo.
        auto pixels = sTiles;
        tour::WorldMaskGrid density{&pixels, 2, sRes};
        std::vector<glm::vec4> rects;
        Check(tour::CollectCanopyTiles(field.meta, density, 0.f, rects) && rects.size() == 16 &&
                  rects.front() == glm::vec4(-8, -8, -4, -4) &&
                  rects.back() == glm::vec4(4, 4, 8, 8),
              "place.canopy-full-negative-origin");
        for (auto& tile : pixels)
            for (size_t i = 1; i < tile.size(); i += 4)
                tile[i] = 0;
        Check(tour::CollectCanopyTiles(field.meta, density, 0.f, rects) && rects.empty(),
              "place.canopy-full-skip-zero-density");
        pixels[3][1] = 255;
        Check(tour::CollectCanopyTiles(field.meta, density, 0.f, rects) &&
                  rects ==
                      std::vector<glm::vec4>{
                          {-4, -4, 0, 0}, {0, -4, 4, 0}, {-4, 0, 0, 4}, {0, 0, 4, 4}},
              "place.canopy-full-cross-mask-halo");
        Check(tour::CanopyConfig::ResidentLimit(8ull << 30, 512) == 128 &&
                  tour::CanopyConfig::ResidentLimit(16ull << 30, 512) == 512 &&
                  tour::CanopyConfig::ResidentLimit(8ull << 30, 64) == 64,
              "canopy.device-tier-budget");
        std::vector<glm::vec4> painted{{1, 0, 2, 1}, {-1, 0, 0, 1}, {0, 0, 1, 1}};
        tour::PrioritizeCanopyTiles(painted, {.5f, .5f}, 2);
        Check(painted.size() == 3 && painted[0].x == 0 && painted[1].x == -1,
              "canopy.nearest-painted-stable-tie");
        tour::PrioritizeCanopyTiles(painted, {2.f, .5f}, 2);
        Check(painted[0].x == 1 && painted[1].x == 0, "canopy.nearest-revisit");
        Check(!tour::CollectCanopyTiles(field.meta, {}, 0.f, rects) && rects.empty(),
              "place.canopy-full-invalid-source");
    }
    ::tour::EcotopeMaskData eco;
    Check(::tour::HarvestWorldEcotope(
              field.meta, grid, glm::vec2(-2.0f, 0.0f), glm::vec2(4.0f, 6.0f), eco),
          "place.world.eco-harvest-ok");
    Check(eco.valid() && eco.channels == 4, "place.world.eco-valid");
    for (uint32_t c = 0; c < 4; ++c) {
        ::tour::EcotopeMaskData one;
        Check(
            ::tour::HarvestWorldEcotope(field.meta, grid, {-2.f, 0.f}, {4.f, 6.f}, one, 0, 1, c) &&
                one.channels == 1 && one.weights.size() * 4 == eco.weights.size() &&
                std::equal(one.weights.begin(),
                           one.weights.end(),
                           eco.weights.begin() + c * one.weights.size()),
            "place.world.single-mask-plane");
    }
    {
        ::tour::WorldTileData a, b;
        Check(::tour::BuildWorldTileDomain(field, grid, 8, -1, 0, 0, a, 2) &&
                  ::tour::BuildWorldTileDomain(field, grid, 8, 0, 0, 0, b, 2),
              "place.world.strided-neighbors");
        Check(a.heights.spacing.x == 2 && b.eco.spacing.x == 2 &&
                  a.heights.heights[a.heights.width - 1] == b.heights.heights[1] &&
                  a.eco.weights[a.eco.width - 1] == b.eco.weights[1],
              "place.world.strided-shared-halo");
        Check(!::tour::BuildWorldTileDomain(field, grid, 8, -1, 0, 0, a, 0),
              "place.world.refuse-zero-stride");
    }
    // The eco window: x texels [6..11], z texels [8..13]; origin = the
    // base texel's center.
    Check(eco.width == 6 && eco.height == 6, "place.world.eco-window");
    Check(eco.origin.x == -8.0f + 6.5f && eco.origin.y == -8.0f + 8.5f,
          "place.world.eco-origin-half-texel");
    // The paint lands: world texel (7,9) is placement texel (1,1) —
    // its ch0 paint (S-tile pixel (7,1): (7*16 + 1*4) % 256 = 116/255).
    {
        const float want = float((7u * 16u + 1u * 4u) % 256u) / 255.0f;
        Check(std::abs(eco.Sample(0, eco.origin.x + 1.0f, eco.origin.y + 1.0f) - want) < 1e-5f,
              "place.world.eco-paint-identity");
    }
    // Channels 1..3 constants survive the ride.
    Check(std::abs(eco.Sample(1, eco.origin.x + 2.0f, eco.origin.y + 2.0f) - 77.0f / 255.0f) <
              1e-5f,
          "place.world.eco-ch1");
    Check(eco.Sample(3, eco.origin.x + 2.0f, eco.origin.y + 2.0f) > 0.99f,
          "place.world.eco-ch3-full");
    // THE RIDE: the harvested heights + mask compose as a placement layer
    // — the ecotope program over the harvested heightfield produces a
    // deterministic population (the PR05 world-tile residency shape).
    {
        ::tour::HeightfieldDomain hdom;
        hdom.field = &hf;
        hdom.extentMin = glm::vec2(-2.0f, 0.0f);
        hdom.extentMax = glm::vec2(4.0f, 6.0f);
        ::tour::PlacementSystem::LayerBinding lb;
        lb.programId = 77;
        lb.program.graphSeed = 4242;
        lb.program.nodeId = 1;
        lb.program.instrs = {
            ::tour::FieldInstr{.op = ::tour::FieldOp::EcotopeMask, .params = {0.0f, 0, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::SlopeMask, .params = {30.0f, 70.0f, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 0, .b = 1},
        };
        lb.program.acceptIndex = 2;
        lb.domainKind = ::tour::DomainKind::Heightfield;
        lb.heightfield = &hdom;
        lb.ecotope = &eco; // THE PAINTED LAYER RIDES THE WORLD TILE
        lb.config.candidatesPerTile = 512;
        ::tour::Prototype p;
        p.weight = 1.0f;
        lb.prototypes.add(p);
        const ::tour::TileID tile{0, 0, 0};
        std::vector<::tour::RenderInstance> a = ::tour::EvaluateTile(lb, tile);
        std::vector<::tour::RenderInstance> b = ::tour::EvaluateTile(lb, tile);
        bool identical = a.size() == b.size() && !a.empty();
        if (identical)
            for (size_t i = 0; i < a.size(); ++i)
                if (a[i].position != b[i].position || a[i].prototypeId != b[i].prototypeId) {
                    identical = false;
                    break;
                }
        Check(identical, "place.world.eco-rides-heightfield-deterministic");
    }
}

// ---------------------------------------------------------------------------
// PR05: the world-tile residency tick — activation (half-open tile
// math), deps-driven regeneration, region invalidation + halo, the
// stale-token refusal, LRU eviction, the GPU slot map, and the full
// world meadow flow over the bridge.
// ---------------------------------------------------------------------------
void TestWorldResidency() {
    using namespace tour;
    ::tour::DependencyVersions deps;

    // ---- the CPU residency tick (a plain grid layer over 64m tiles). ----
    ::tour::GridDomain grid; // the domain binding (per-tile origins are derived)
    grid.extent = glm::vec2(64.0f, 64.0f);
    grid.cellsX = 16;
    grid.cellsZ = 16;
    ::tour::PlacementSystem sys;
    sys.registerLayer(MakeGridLayer(grid, 0.5f, 512));

    // Fresh interest: ONE rect covering [0,128) x [0,64) activates the
    // tiles {0,0} and {1,0} — the HALF-OPEN rule (128 lands exactly on
    // the 2-tile boundary; the third tile must NOT activate).
    std::vector<::tour::PlacementSystem::ActivationRequest> acts;
    const glm::vec4 rects[1] = {glm::vec4(0.0f, 0.0f, 128.0f, 64.0f)};
    sys.UpdateResidency(101, 64.0f, rects, 1, deps, 16, acts);
    Check(acts.size() == 2, "place.res.fresh-two-tiles");
    bool tileKeysOk = acts.size() == 2 && acts[0].key.tile == ::tour::TileID{0, 0, 0} &&
                      acts[1].key.tile == ::tour::TileID{1, 0, 0} && !acts[0].regenerate &&
                      !acts[1].regenerate;
    Check(tileKeysOk, "place.res.half-open-tile-math");

    // The synchronous publish flow: pending-generate then publish.
    for (const auto& a : acts) {
        uint64_t gen = 0;
        Check(sys.GenerateTilePending(a.key.programId, a.key.tile, a.deps, gen) &&
                  gen == a.generation,
              "place.res.pending-gen");
        Check(sys.PublishActivation(a.key, a.generation), "place.res.publish-ok");
    }
    Check(sys.residentTileCount() == 2, "place.res.two-resident");

    // A second tick with UNCHANGED deps + the same interest: NO new
    // activations (camera-idle never regenerates).
    sys.UpdateResidency(101, 64.0f, rects, 1, deps, 16, acts);
    Check(acts.empty(), "place.res.idle-no-regen");

    // Deps change (a paint under the residents): both regenerate.
    ::tour::DependencyVersions deps2;
    deps2.terrain = 7;
    sys.UpdateResidency(101, 64.0f, rects, 1, deps2, 16, acts);
    Check(acts.size() == 2 && acts[0].regenerate && acts[1].regenerate,
          "place.res.deps-changed-regen");
    // Complete the regeneration for both.
    for (const auto& a : acts) {
        uint64_t gen = 0;
        Check(sys.GenerateTilePending(a.key.programId, a.key.tile, a.deps, gen),
              "place.res.regen-pending");
        Check(sys.PublishActivation(a.key, a.generation), "place.res.regen-publish");
    }

    // THE STALE-TOKEN REFUSAL: a delayed publish after a re-activation.
    {
        ::tour::DependencyVersions deps3; // a paint under tile A
        deps3.terrain = 11;
        sys.UpdateResidency(101, 64.0f, rects, 1, deps3, 16, acts);
        Check(acts.size() == 2 && acts[0].regenerate, "place.res.stale-setup-regen");
        const uint64_t staleGen = acts[0].generation; // tile A's claim
        // The delayed job is still running when ANOTHER paint lands:
        // the tick re-activates A with a NEW token (the in-flight result
        // evaluated the older deps — its publish must be refused).
        ::tour::DependencyVersions deps4;
        deps4.terrain = 12;
        sys.UpdateResidency(101, 64.0f, rects, 1, deps4, 16, acts);
        Check(acts.size() >= 1, "place.res.stale-reactivation");
        bool aReactivated = false;
        uint64_t freshGen = 0;
        for (const auto& a : acts)
            if (a.key.tile == ::tour::TileID{0, 0, 0} && a.regenerate) {
                aReactivated = true;
                freshGen = a.generation;
            }
        Check(aReactivated && freshGen > staleGen, "place.res.region-dirty-regen");
        // The delayed publish with the OLD token refuses.
        Check(!sys.PublishActivation(::tour::TileKey{::tour::TileID{0, 0, 0}, 101}, staleGen),
              "place.res.stale-token-refused");
        // The fresh flow generates + publishes cleanly.
        uint64_t gen = 0;
        Check(sys.GenerateTilePending(101, ::tour::TileID{0, 0, 0}, deps4, gen) && gen == freshGen,
              "place.res.new-pending");
        Check(sys.PublishActivation(::tour::TileKey{::tour::TileID{0, 0, 0}, 101}, gen),
              "place.res.new-publish");
        // Complete tile B's pending flow too (it was also re-activated).
        for (const auto& a : acts)
            if (a.key.tile == ::tour::TileID{1, 0, 0}) {
                uint64_t g = 0;
                sys.GenerateTilePending(101, a.key.tile, deps4, g);
                sys.PublishActivation(a.key, g);
            }
    }

    // THE EDIT-DURING-GENERATION SEQUENCE (the height-paint regression):
    // request tile -> edit terrain (region invalidation while the job is
    // in flight, deps UNCHANGED) -> finish the old request -> the stale
    // result must be REFUSED and the tile re-requested with a fresh
    // token. UpdateResidency keeps a Generating tile's token when the
    // deps match, so the invalidation itself must retire it.
    {
        ::tour::PlacementSystem sysE;
        ::tour::GridDomain gridE;
        gridE.extent = glm::vec2(64.0f, 64.0f);
        gridE.cellsX = 16;
        gridE.cellsZ = 16;
        sysE.registerLayer(MakeGridLayer(gridE, 0.5f, 512));
        const glm::vec4 rectE[1] = {glm::vec4(0.0f, 0.0f, 64.0f, 64.0f)};
        std::vector<::tour::PlacementSystem::ActivationRequest> actsE;
        sysE.UpdateResidency(101, 64.0f, rectE, 1, deps, 16, actsE);
        Check(actsE.size() == 1, "place.res.edits-setup");
        const uint64_t inFlightGen = actsE[0].generation;
        // The terrain edit lands while the job runs (deps stay EQUAL —
        // the invalidation, not a version bump, is what must stale it).
        sysE.InvalidateRegion(101, 64.0f, glm::vec2(30.0f, 30.0f), glm::vec2(34.0f, 34.0f), 4.0f);
        // The next tick re-activates with a NEW token (the old code kept
        // the in-flight claim — the stale result would publish as fresh).
        sysE.UpdateResidency(101, 64.0f, rectE, 1, deps, 16, actsE);
        Check(actsE.size() == 1 && actsE[0].regenerate && actsE[0].generation > inFlightGen,
              "place.res.edits-retires-inflight-token");
        // The delayed OLD job's publish refuses.
        Check(!sysE.PublishActivation(::tour::TileKey{::tour::TileID{0, 0, 0}, 101}, inFlightGen),
              "place.res.edits-stale-publish-refused");
        // The fresh flow completes and the tile serves.
        uint64_t genE = 0;
        Check(sysE.GenerateTilePending(101, ::tour::TileID{0, 0, 0}, deps, genE) &&
                  genE == actsE[0].generation,
              "place.res.edits-new-pending");
        Check(sysE.PublishActivation(::tour::TileKey{::tour::TileID{0, 0, 0}, 101}, genE),
              "place.res.edits-new-publish");
        Check(sysE.residentTileCount() == 1, "place.res.edits-resident");
        sysE.InvalidateRegion(101, 64.f, {2, 2}, {4, 4}, 2.f);
        sysE.UpdateResidency(101, 64.f, nullptr, 0, deps, 0, actsE);
        Check(!sysE.findTile(101, {0, 0, 0}), "place.res.no-stale-slot-after-last-mask-erased");
        sysE.UpdateResidency(101, 64.f, rectE, 1, deps, 1, actsE);
        Check(actsE.size() == 1 && actsE[0].generation > genE && !actsE[0].regenerate,
              "place.res.return-after-unseen-edit");
    }

    // Region invalidation + the neighbor HALO: a stamp at the exact
    // tile corner dirties all sharing tiles within the halo.
    {
        // Re-resident everything first.
        sys.UpdateResidency(101, 64.0f, rects, 1, deps2, 16, acts);
        for (const auto& a : acts) {
            uint64_t gen = 0;
            sys.GenerateTilePending(a.key.programId, a.key.tile, a.deps, gen);
            sys.PublishActivation(a.key, a.generation);
        }
        Check(sys.residentTileCount() == 2, "place.res.pre-halo-resident");
        // A stamp at (64, 32) — ON the shared boundary x=64 — with a 4m
        // halo: BOTH tiles dirty.
        sys.InvalidateRegion(101, 64.0f, glm::vec2(63.5f, 31.5f), glm::vec2(64.5f, 32.5f), 4.0f);
        sys.UpdateResidency(101, 64.0f, rects, 1, deps2, 16, acts);
        Check(acts.size() == 2, "place.res.halo-dirties-both");
        for (const auto& a : acts) {
            uint64_t gen = 0;
            sys.GenerateTilePending(a.key.programId, a.key.tile, a.deps, gen);
            sys.PublishActivation(a.key, a.generation);
        }
    }

    // LRU eviction: the interest MOVES to a new tile; the old residents
    // (outside the interest) evict beyond budget.
    {
        // Boundary-aligned far rect: EXACTLY tile {16, 16} (the
        // half-open rule keeps it a single activation).
        const glm::vec4 far1[1] = {glm::vec4(1024.0f, 1024.0f, 1088.0f, 1088.0f)};
        sys.UpdateResidency(101, 64.0f, far1, 1, deps2, 2, acts); // budget 2
        Check(acts.size() == 1 && acts[0].key.tile == ::tour::TileID{16, 0, 16},
              "place.res.new-interest-activates");
        uint64_t gen = 0;
        sys.GenerateTilePending(101, acts[0].key.tile, deps2, gen);
        sys.PublishActivation(acts[0].key, acts[0].generation);
        // Old non-interest residents evicted (3 residents, budget 2).
        Check(sys.residentTileCount() == 2, "place.res.evict-beyond-budget");
        // A GPU slot eviction must also forget the CPU mirror: neither
        // the stale activation nor a cache hit may resurrect that tenant.
        const ::tour::TileKey evicted = acts[0].key;
        const uint64_t oldGeneration = acts[0].generation;
        sys.ForgetTile(evicted);
        Check(sys.findTile(evicted.programId, evicted.tile) == nullptr,
              "place.res.gpu-eviction-removes-cpu-mirror");
        Check(!sys.PublishActivation(evicted, oldGeneration),
              "place.res.gpu-eviction-stale-token-refuses");
        sys.UpdateResidency(101, 64.0f, far1, 1, deps2, 2, acts);
        Check(acts.size() == 1 && acts[0].key == evicted && acts[0].generation != oldGeneration,
              "place.res.gpu-eviction-reactivates");
    }

    // A 64m-radius camera rect off a tile boundary covers 3x3 world
    // tiles. The GPU runtime defaults to eight resident slots: request
    // exactly eight distinct nearest tiles, not nine competing tenants.
    {
        std::vector<glm::vec4> bounded;
        const glm::vec4 nine(10.0f - 64.0f, 10.0f - 64.0f, 10.0f + 64.0f, 10.0f + 64.0f);
        ::tour::PlacementWorldRuntime::BudgetTileInterests(&nine, 1, 64.0f, 8, bounded);
        Check(bounded.size() == 8, "place.res.budget-eight-not-nine");
        bool unique = true;
        for (size_t i = 0; i < bounded.size(); ++i) {
            Check(bounded[i].z - bounded[i].x == 64.0f && bounded[i].w - bounded[i].y == 64.0f,
                  "place.res.budget-rect-is-one-tile");
            for (size_t j = i + 1; j < bounded.size(); ++j)
                if (bounded[i] == bounded[j])
                    unique = false;
        }
        Check(unique, "place.res.budget-no-duplicates");
        std::vector<glm::vec4> repeat;
        ::tour::PlacementWorldRuntime::BudgetTileInterests(&nine, 1, 64.0f, 8, repeat);
        Check(repeat == bounded, "place.res.budget-deterministic");
        const glm::vec4 second(128.0f, 0.0f, 192.0f, 64.0f);
        const glm::vec4 prioritized[2]{second, nine};
        ::tour::PlacementWorldRuntime::BudgetTileInterests(prioritized, 2, 64.0f, 1, bounded);
        Check(bounded.size() == 1 && bounded[0] == second,
              "place.res.budget-priority-before-nearness");
        ::tour::PlacementWorldRuntime::BudgetTileInterests(&nine, 1, 64.0f, 0, bounded);
        Check(bounded.empty(), "place.res.budget-zero");
    }

    // ---- the GPU slot map. ----
    {
        ::tour::PlacementGpuTiles gpuTiles;
        gpuTiles.Init(2);
        Check(gpuTiles.Valid(), "place.gpu-tiles-init");
        const ::tour::TileKey kA{::tour::TileID{0, 0, 0}, 101};
        const ::tour::TileKey kB{::tour::TileID{1, 0, 0}, 101};
        int32_t sa = gpuTiles.Claim(kA);
        int32_t sb = gpuTiles.Claim(kB);
        Check(sa == 0 && sb == 1, "place.gpu-tiles-claim-free");
        // All slots mid-generation: a third claim refuses.
        Check(gpuTiles.Claim(::tour::TileKey{::tour::TileID{2, 0, 0}, 101}) == -1,
              "place.gpu-tiles-full-refuses");
        // Publish A; find A back; a stale finish refuses.
        Check(gpuTiles.Finish(sa, kA, gpuTiles.slots[size_t(sa)].generation),
              "place.gpu-tiles-finish-ok");
        Check(gpuTiles.Find(kA) == sa, "place.gpu-tiles-find");
        const uint64_t staleGen = gpuTiles.slots[size_t(sa)].generation + 999;
        Check(!gpuTiles.Finish(sa, kA, staleGen), "place.gpu-tiles-stale-refuses");
        // Claim C reassigns the PUBLISHED slot (LRU) — A's generation
        // bumped; B (still generating) stays.
        const ::tour::TileKey kC{::tour::TileID{2, 0, 0}, 101};
        int32_t sc = gpuTiles.Claim(kC);
        Check(sc == sa, "place.gpu-tiles-evict-published-lru");
        Check(gpuTiles.Find(kA) == -1, "place.gpu-tiles-evicted-not-found");
        // A stale FINISH for the EVICTED tenant (delayed) refuses.
        Check(!gpuTiles.Finish(sc, kA, 1), "place.gpu-tiles-evicted-finish-refuses");
        Check(gpuTiles.Finish(sc, kC, gpuTiles.slots[size_t(sc)].generation),
              "place.gpu-tiles-new-tenant-finish");
        // Release + re-find.
        gpuTiles.Release(sc);
        Check(gpuTiles.Find(kC) == -1, "place.gpu-tiles-released");
    }

    // ::tour::config::Runtime revision invalidates live tile generation on scalar and
    // prototype-weight edits even when the caller's dependency counter
    // is unchanged (the old revision only hashed SSA instructions).
    {
        ::tour::PlacementSystem::LayerBinding versioned;
        versioned.programId = 202;
        versioned.program.graphSeed = 6;
        versioned.program.instrs = {::tour::OpConst(1.0f)};
        versioned.program.acceptIndex = 0;
        ::tour::DependencyVersions ver{};
        const uint64_t base = ::tour::PlacementWorldRuntime::ProgramRevisionHash(versioned, ver, 4);
        versioned.config.densityScale = 0.25f;
        const uint64_t density =
            ::tour::PlacementWorldRuntime::ProgramRevisionHash(versioned, ver, 4);
        versioned.config.slopeToRock = true;
        const uint64_t slope =
            ::tour::PlacementWorldRuntime::ProgramRevisionHash(versioned, ver, 4);
        ::tour::Prototype proto;
        versioned.prototypes.add(proto);
        const uint64_t prototype =
            ::tour::PlacementWorldRuntime::ProgramRevisionHash(versioned, ver, 4);
        Check(base != density && density != slope && slope != prototype,
              "place.res.gpu-program-revision-includes-scalar-and-proto-edits");
    }

    // ---- the full world flow: fake world -> tile domain -> meadow. ----
    {
        using namespace smvk::terrain;
        // A 16m world (4x4 H-tiles x 4 texels, 1m/texel) + 2x2 S-tiles
        // (8 texels). Tiles of 8m -> a 2x2 placement-tile grid.
        TerrainHField field;
        // The LOCKED pack contract: worldY = kTerrainBaseY + h01 *
        // kTerrainRange (terrain_pack.h) — the meta mirrors the same
        // values in production; the harvest decodes through the
        // constants. Design the ramp for ~30deg slopes under them.
        field.meta.worldSize = 16.0f;
        field.meta.originX = -8.0f;
        field.meta.originZ = -8.0f;
        field.meta.hTileSize = 4.0f;
        field.meta.hRes = 4;
        field.meta.gBlock = 8.0f;
        field.meta.baseY = smvk::terrain::kTerrainBaseY;
        field.meta.range = smvk::terrain::kTerrainRange;
        const uint32_t nH = field.tilesPerAxis();
        field.tiles.assign(size_t(nH) * nH,
                           std::vector<uint8_t>(size_t(field.meta.hRes) * field.meta.hRes * 4, 0));
        for (uint32_t tz = 0; tz < nH; ++tz)
            for (uint32_t tx = 0; tx < nH; ++tx) {
                auto& tile = field.tiles[size_t(tz) * nH + tx];
                for (uint32_t py = 0; py < field.meta.hRes; ++py)
                    for (uint32_t pxx = 0; pxx < field.meta.hRes; ++pxx) {
                        // ::tour::World texel (tx*4+pxx, tz*4+py): a smooth plane —
                        // ~30deg under the LOCKED range (420m), so the
                        // SlopeMask(20,60) band gates meaningfully.
                        const float h01 = (float)(tx * 4 + pxx + tz * 4 + py) / 1024.0f;
                        uint8_t r, g;
                        EncodeRG16(h01, r, g);
                        const size_t o = (size_t(py) * field.meta.hRes + pxx) * 4;
                        tile[o] = r;
                        tile[o + 1] = g;
                    }
            }
        std::vector<std::vector<uint8_t>> sTiles(2 * 2);
        const uint32_t sRes = 8;
        for (auto& t : sTiles)
            t.assign(size_t(sRes) * sRes * 4, 0);
        for (uint32_t tz = 0; tz < 2; ++tz)
            for (uint32_t tx = 0; tx < 2; ++tx) {
                auto& tile = sTiles[size_t(tz) * 2 + tx];
                for (uint32_t py = 0; py < sRes; ++py)
                    for (uint32_t pxx = 0; pxx < sRes; ++pxx) {
                        const size_t o = (size_t(py) * sRes + pxx) * 4;
                        tile[o + 0] = uint8_t((pxx * 24 + py * 8) % 256); // ch0 paint
                        tile[o + 3] = 255;                                // ch3 full
                    }
            }
        ::tour::WorldMaskGrid grid2{&sTiles, 2, sRes};

        // Build ONE tile's domain (tile (0,0) covers [0,8) x [0,8) —
        // inside the world's [-8,8] span; the world-covering 8m tiles are
        // (-1,-1)..(0,0), so this exercises NEGATIVE-adjacent coords).
        ::tour::WorldTileData td;
        const float halo = ::tour::WorldTileHaloMeters(2.0f, 1.0f);
        Check(halo == 2.0f, "place.res.halo-math");
        Check(::tour::BuildWorldTileDomain(field, grid2, 8.0f, 0, 0, halo, td),
              "place.res.tile-domain-built");
        // The tile rect (world): [8-8, 16-8) = [0, 8] — the extent.
        Check(td.domain.extentMin == glm::vec2(0.0f, 0.0f) &&
                  td.domain.extentMax == glm::vec2(8.0f, 8.0f),
              "place.res.tile-extent");
        Check(td.heights.valid() && td.eco.valid() && td.eco.channels == 4,
              "place.res.tile-data-valid");
        Check(td.eco.width > 8 && td.eco.height > 8, "place.res.tile-ecotope-halo");
        // The halo grew the heights window past the 8m tile.
        Check(td.heights.width > 8 && td.heights.height > 8, "place.res.tile-window-halo");

        // The meadow layer OVER the tile: the binding REPOINTS at the
        // per-tile data, then the pending/publish residency flow.
        ::tour::PlacementSystem sys2;
        ::tour::PlacementSystem::LayerBinding lb;
        lb.programId = 202;
        lb.program.graphSeed = 99;
        lb.program.nodeId = 5;
        lb.program.instrs = {
            ::tour::FieldInstr{.op = ::tour::FieldOp::EcotopeMask, .params = {0.0f, 0, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::SlopeMask, .params = {20.0f, 60.0f, 0, 0}},
            ::tour::FieldInstr{.op = ::tour::FieldOp::Mul, .a = 0, .b = 1},
        };
        lb.program.acceptIndex = 2;
        lb.domainKind = ::tour::DomainKind::Heightfield;
        lb.heightfield = &td.domain;
        lb.ecotope = &td.eco;
        lb.config.candidatesPerTile = 256;
        ::tour::Prototype p;
        p.weight = 1.0f;
        lb.prototypes.add(p);
        sys2.registerLayer(lb);
        // Map the WORLD tile (0,0) onto the placement ::tour::TileID (0,0) via
        // the residency tick (interest = the tile rect).
        const glm::vec4 tRect[1] = {glm::vec4(0.0f, 0.0f, 8.0f, 8.0f)};
        std::vector<::tour::PlacementSystem::ActivationRequest> acts2;
        sys2.UpdateResidency(202, 8.0f, tRect, 1, deps, 4, acts2);
        Check(acts2.size() == 1 && acts2[0].key.tile == ::tour::TileID{0, 0, 0},
              "place.res.world-tile-activation");
        uint64_t gen = 0;
        Check(sys2.GenerateTilePending(202, acts2[0].key.tile, deps, gen),
              "place.res.world-meadow-pending");
        Check(sys2.PublishActivation(acts2[0].key, acts2[0].generation),
              "place.res.world-meadow-publish");
        const ::tour::PlacementTile* tile = sys2.findTile(202, acts2[0].key.tile);
        Check(tile && !tile->instances.empty(), "place.res.world-meadow-populated");
        // Every instance lives INSIDE the tile's half-open rect (the
        // seam rule: neighbors never duplicate borders).
        bool inside = tile && !tile->instances.empty();
        if (inside)
            for (const ::tour::RenderInstance& in : tile->instances)
                if (in.position.x < td.domain.extentMin.x ||
                    in.position.x >= td.domain.extentMax.x ||
                    in.position.z < td.domain.extentMin.y ||
                    in.position.z >= td.domain.extentMax.y) {
                    inside = false;
                    break;
                }
        Check(inside, "place.res.instances-inside-half-open-tile");
        // Regeneration determinism (unload/reload stability): a repaint
        // stamp INSIDE the tile + the halo dirties + regenerates.
        const size_t n0 = tile ? tile->instances.size() : 0;
        sys2.InvalidateRegion(202, 8.0f, glm::vec2(3.0f, 3.0f), glm::vec2(5.0f, 5.0f), halo);
        sys2.UpdateResidency(202, 8.0f, tRect, 1, deps, 4, acts2);
        Check(acts2.size() == 1 && acts2[0].regenerate, "place.res.world-repaint-regen");
        uint64_t gen2 = 0;
        sys2.GenerateTilePending(202, acts2[0].key.tile, deps, gen2);
        sys2.PublishActivation(acts2[0].key, acts2[0].generation);
        const ::tour::PlacementTile* tile2 = sys2.findTile(202, acts2[0].key.tile);
        bool stable = tile2 && tile2->instances.size() == n0;
        if (stable)
            for (size_t i = 0; i < n0; ++i)
                if (tile2->instances[i].position != tile->instances[i].position ||
                    tile2->instances[i].prototypeId != tile->instances[i].prototypeId ||
                    tile2->instances[i].stableLow != tile->instances[i].stableLow) {
                    stable = false;
                    break;
                }
        Check(stable, "place.res.world-repaint-stable");
    }
}

void TestBakedPlacement() {
    using namespace tour;
    // ---- Build a small asset: 4 live points across 2 tiles + 3 prototypes,
    // plus one NeedsGeometryBake point that the tiling must skip (not drop
    // silently — it is counted and reported). ----
    ::tour::BakedPlacementAsset asset;
    ::tour::BakedRenderPrototype rp0, rp1, rp2;
    rp0.meshKey = 0; // asset 0
    rp0.surfaceIndex = 0;
    rp1.meshKey = 0; // asset 0, a different surface
    rp1.surfaceIndex = 1;
    rp2.meshKey = 1; // a different asset
    rp2.surfaceIndex = 0;
    asset.renderPrototypes = {rp0, rp1, rp2};
    const float rotId[4] = {0.0f, 0.0f, 0.0f, 1.0f};
    const float rotTilt[4] = {0.0f, 0.38268343f, 0.0f, 0.92387953f}; // +45° pitch
    const auto add = [&](glm::vec3 p, const float r[4], uint32_t proto, uint32_t lo, uint32_t f) {
        ::tour::BakedPlacementPoint pt;
        pt.position = p;
        for (int i = 0; i < 4; ++i)
            pt.rotation[i] = r[i];
        pt.scale = glm::vec3(2.0f);
        pt.renderPrototypeId = proto;
        pt.stableId.w[0] = lo;
        pt.flags = f;
        asset.points.push_back(pt);
    };
    add({1.0f, 0.0f, 1.0f}, rotId, 0, 100, 0);   // tile (0,0) proto 0
    add({2.0f, 0.0f, 2.0f}, rotTilt, 0, 101, 0); // tile (0,0) proto 0 (tilt preserved)
    add({3.0f, 0.0f, 3.0f}, rotId, 1, 102, 0);   // tile (0,0) proto 1
    add({17.0f, 0.0f, 1.0f}, rotId, 2, 103, 0);  // tile (1,0) proto 2
    add({4.0f, 0.0f, 4.0f}, rotId, 0, 104,
        tour::BakedPointFlag::NeedsGeometryBake); // skipped

    size_t skipped = 0;
    std::vector<::tour::BakedPlacementTile> tiles =
        ::tour::BucketBakedPlacement(asset, 16.0f, &skipped);
    Check(skipped == 1, "baked.tiling.skips-needs-bake");
    Check(tiles.size() == 2, "baked.tiling.two-tiles");
    Check(tiles[0].key == ::tour::TileID{0, 0, 0} && tiles[1].key == ::tour::TileID{1, 0, 0},
          "baked.tiling.sorted-keys");

    // Tile (0,0): 3 instances, local palette {0,1}; tile (1,0): 1 instance, {2}.
    const ::tour::BakedPlacementTile& t0 = tiles[0];
    const ::tour::BakedPlacementTile& t1 = tiles[1];
    Check(t0.instances.size() == 3 && t1.instances.size() == 1, "baked.tiling.instance-counts");
    Check(t0.localProtos.size() == 2 && t0.localProtos[0] == 0 && t0.localProtos[1] == 1,
          "baked.tiling.local-palette-t0");
    Check(t1.localProtos.size() == 1 && t1.localProtos[0] == 2, "baked.tiling.local-palette-t1");

    // The remap: tile (0,0) instances reference LOCAL indices 0/0/1 (not 0/0/1
    // coincidentally — the third instance's global proto 1 remapped to local 1).
    Check(t0.instances[0].prototypeId == 0 && t0.instances[1].prototypeId == 0 &&
              t0.instances[2].prototypeId == 1,
          "baked.tiling.remap-local-indices");
    Check(t1.instances[0].prototypeId == 0, "baked.tiling.remap-t1");

    // Transform fidelity: position + the full quaternion (the terrain-aligned
    // tilt survives — the whole point of the full-quaternion instance) + the
    // uniform scale + the authored stableLow lane.
    Check(t0.instances[0].position == glm::vec3(1, 0, 1) &&
              t0.instances[0].scale == glm::vec3(2.0f) && t0.instances[0].stableLow == 100,
          "baked.tiling.instance-fidelity");
    Check(std::abs(t0.instances[1].rotation.y - rotTilt[1]) < 1e-6f &&
              std::abs(t0.instances[1].rotation.w - rotTilt[3]) < 1e-6f,
          "baked.tiling.quaternion-tilt-preserved");

    // Serialization round-trip (Phase 1) — exact byte-for-byte point fidelity.
    std::vector<uint8_t> blob;
    Check(::tour::SerializeBakedPlacement(asset, blob), "baked.serialize");
    ::tour::BakedPlacementAsset back;
    Check(::tour::DeserializeBakedPlacement(blob.data(), blob.size(), back), "baked.deserialize");
    Check(back.renderPrototypes.size() == 3 && back.points.size() == 5, "baked.roundtrip-counts");
    Check(std::memcmp(back.points.data(),
                      asset.points.data(),
                      sizeof(::tour::BakedPlacementPoint) * asset.points.size()) == 0 &&
              std::memcmp(back.renderPrototypes.data(),
                          asset.renderPrototypes.data(),
                          sizeof(::tour::BakedRenderPrototype) * 3) == 0,
          "baked.roundtrip-exact");

    // ::tour::ResolveBakedPrototypes: the cook/load mesh-registry bridge — map each
    // (meshKey, surfaceIndex) to its indexed range + bounds, keyed by the global
    // renderPrototypeId. An out-of-range asset/surface refuses the WHOLE asset.
    std::vector<::tour::BakedProtoGeometry> geo;
    const bool resolved = ::tour::ResolveBakedPrototypes(
        asset,
        [](uint64_t meshKey, uint32_t surfaceIndex, ::tour::BakedSurfaceRef& out) {
            out.indexCount = 300;
            out.firstIndex = uint32_t(meshKey) * 64u + surfaceIndex * 16u;
            out.vertexOffset = 0;
            out.boundsMin = glm::vec3(-1.0f);
            out.boundsMax = glm::vec3(1.0f);
            return meshKey < 2u;
        },
        geo);
    Check(resolved && geo.size() == 3, "baked.resolve");
    Check(geo[0].firstIndex == 0 && geo[1].firstIndex == 16 && geo[2].firstIndex == 64,
          "baked.resolve-index-ranges");
    Check(geo[0].boundsMax == glm::vec3(1.0f) && geo[0].drawDistance > 0.0f,
          "baked.resolve-bounds");
    // The pixel-error distance: bounds ±1 -> radius √3 ≈ 1.732 -> drawDistance
    // = radius * referenceProjection / budget (a rock culls closer than a tree).
    Check(std::abs(geo[0].drawDistance - 1.7320508f * ::tour::kBakedReferenceProjection /
                                             ::tour::kBakedPixelBudget) < 0.5f,
          "baked.resolve-draw-distance");
    std::vector<::tour::BakedProtoGeometry> refused;
    const bool refusedOk = ::tour::ResolveBakedPrototypes(
        asset,
        [](uint64_t meshKey, uint32_t, ::tour::BakedSurfaceRef& out) {
            out.indexCount = 300;
            out.firstIndex = uint32_t(meshKey);
            return meshKey != 1u; // proto 2's asset is out of range
        },
        refused);
    Check(!refusedOk, "baked.resolve-refuses-out-of-range");

    // Cook + cooked round-trip: resolve the prototypes + bucket the points into
    // the pak-able cooked form, then serialize/deserialize losslessly.
    ::tour::BakedPlacementCooked cooked;
    size_t cookedSkipped = 0;
    const bool cookedOk = ::tour::CookBakedPlacement(
        asset,
        16.0f,
        [](uint64_t meshKey, uint32_t surfaceIndex, ::tour::BakedSurfaceRef& out) {
            out.indexCount = 300;
            out.firstIndex = uint32_t(meshKey) * 64u + surfaceIndex * 16u;
            out.vertexOffset = 0;
            out.boundsMin = glm::vec3(-1.0f);
            out.boundsMax = glm::vec3(1.0f);
            out.uri = "mesh." + std::to_string(meshKey) + "/prim." + std::to_string(surfaceIndex);
            return meshKey < 2u;
        },
        cooked,
        &cookedSkipped);
    Check(cookedOk && cooked.protoGeometry.size() == 3 && cooked.tiles.size() == 2 &&
              cooked.tileSize == 16.0f && cookedSkipped == 1,
          "baked.cook");
    Check(cooked.protoUris.size() == 3 && cooked.protoUris[1] == "mesh.0/prim.1",
          "baked.cook-proto-uris");
    Check(cooked.boundsMin == glm::vec3(1.0f, 0.0f, 1.0f) &&
              cooked.boundsMax == glm::vec3(17.0f, 0.0f, 3.0f),
          "baked.cook-cloud-bounds");
    std::vector<uint8_t> cookedBlob;
    Check(::tour::SerializeBakedPlacementCooked(cooked, cookedBlob), "baked.cooked-serialize");
    ::tour::BakedPlacementCooked cookedBack;
    Check(::tour::DeserializeBakedPlacementCooked(cookedBlob.data(), cookedBlob.size(), cookedBack),
          "baked.cooked-deserialize");
    Check(cookedBack.tileSize == 16.0f && cookedBack.protoGeometry.size() == 3 &&
              cookedBack.tiles.size() == 2 && cookedBack.instancerPath == cooked.instancerPath,
          "baked.cooked-roundtrip-shape");
    Check(cookedBack.protoUris == cooked.protoUris, "baked.cooked-roundtrip-uris");
    bool cookedExact = std::memcmp(cookedBack.protoGeometry.data(),
                                   cooked.protoGeometry.data(),
                                   sizeof(::tour::BakedProtoGeometry) * 3) == 0 &&
                       cookedBack.tiles.size() == cooked.tiles.size();
    for (size_t i = 0; cookedExact && i < cooked.tiles.size(); ++i) {
        const ::tour::BakedPlacementTile& a = cooked.tiles[i];
        const ::tour::BakedPlacementTile& b = cookedBack.tiles[i];
        cookedExact = a.key == b.key && a.boundsMin == b.boundsMin && a.boundsMax == b.boundsMax &&
                      a.localProtos == b.localProtos && a.instances.size() == b.instances.size() &&
                      std::memcmp(a.instances.data(),
                                  b.instances.data(),
                                  sizeof(::tour::RenderInstance) * a.instances.size()) == 0;
    }
    Check(cookedExact, "baked.cooked-roundtrip-exact");

    // Configure wires a cooked form into a runtime (the host load path).
    ::tour::BakedPlacementRuntime brt;
    Check(brt.Configure(cookedBack, 8, 2), "baked.configure");
    Check(brt.tiles == &cookedBack.tiles && brt.protoGeometry == &cookedBack.protoGeometry &&
              brt.tileSize == 16.0f && brt.slotBudget == 8 && brt.viewBudget == 2,
          "baked.configure-wires");
    Check(!brt.Configure(::tour::BakedPlacementCooked{}, 8, 1), "baked.configure-empty-refuses");

    // The world-level declaration (the "prespecified instancer"): default
    // residency knobs + the .geometry -> sidecar path derivation.
    ::tour::BakedPlacementRef ref;
    Check(ref.interestRadius == 64.0f && ref.slotBudget == 32, "baked.ref-defaults");
    Check(::tour::BakedPlacementSidecarPath("models/st_b.geometry") ==
              "models/st_b.baked_placement_cooked",
          "baked.ref-sidecar-path");
}

void TestTerrainTracks() {
    using Tracks = tour::TerrainTracks;
    Tracks tracks;
    Tracks::Cache first, second;
    auto storage = std::vector<uint8_t>(Tracks::Bytes);
    Tracks::Directory table{};
    int dirty = 0;
    const auto publish = [&](glm::vec2 eye, Tracks::Cache& cache) {
        dirty = 0;
        tracks.Publish(eye, cache, [&](size_t offset, const void* src, size_t bytes) {
            if (!offset) {
                std::memcpy(&table, src, sizeof(table));
                return;
            }
            ++dirty;
            std::memcpy(storage.data() + offset, src, bytes);
        });
    };
    const auto sample = [&](int x, int z) {
        const unsigned slot = ((unsigned(z) >> 7) & 15u) * 16 + ((unsigned(x) >> 7) & 15u);
        const auto offset = table.offsets[slot];
        if (!offset)
            return 0;
        const int value = storage[offset + (unsigned(z) & 127u) * 128 + (unsigned(x) & 127u)];
        return value > 127 ? value - 256 : value;
    };
    tracks.Stamp({-2, 0}, {2, 0}, .5f, .32f);
    publish({}, first);
    Check(table.mapped == 4 && dirty == 4 && sample(-1, -1) == sample(0, 0) && sample(0, 0) >= 30,
          "terrain-tracks.swept-contact-crosses-four-pages");
    Check(sample(0, 4) < 0 && sample(0, 9) == 0, "terrain-tracks.raised-edges");
    tracks.Stamp({-2, 0}, {2, 0}, .5f, .08f);
    publish({}, first);
    Check(!dirty && table.mapped == 4 && sample(0, 0) >= 30,
          "terrain-tracks.no-repeat-upload-or-shallow-overwrite");
    publish({4096, 4096}, first);
    Check(!dirty && table.mapped == 0 && tracks.Pages() == 4, "terrain-tracks.empty-window");
    publish({}, first);
    Check(!dirty && table.mapped == 4, "terrain-tracks.return-to-cached-window");
    publish({}, second);
    Check(dirty == 4, "terrain-tracks.independent-flights");
    tracks.Stamp({256, 0}, {257, 0}, .5f, .16f);
    publish({256, 0}, first);
    Check(dirty == 4 && sample(2048, 0) == 16, "terrain-tracks.window-wrap");
    publish({}, first);
    Check(dirty == 4 && sample(0, 0) >= 30, "terrain-tracks.return-to-previous-window");
    const size_t oldPages = tracks.Pages();
    tracks.RetirePages();
    publish({}, first);
    Check(!dirty && !table.mapped && !sample(0, 0) && !tracks.Pages(),
          "terrain-tracks.replay-clears-page-mapping");
    Check(oldPages > 1 && tracks.ReleaseRetiredPages(1) == oldPages - 1,
          "terrain-tracks.replay-bounded-release");
    tracks.Stamp({0, 0}, {0, 0}, .5f, .15f);
    publish({}, first);
    Check(dirty && sample(0, 0) == 15 && tracks.ReleaseRetiredPages(oldPages) == 0,
          "terrain-tracks.replay-new-stamp-survives-release");
    tracks.Clear();

    tour::StampPalette palette, foreign;
    // Asymmetric with a padding byte after each row. Local +u points
    // east for a roller heading north (-Z), then south for +X.
    const std::array<uint8_t, 6> ramp{0, 255, 42, 0, 255, 42};
    const auto id = palette.Add("ramp", 2, 2, ramp, 3);
    const auto bad = foreign.Add("ramp", 2, 2, ramp, 3);
    Check(id && id == palette.Find("ramp") && !palette.Resolve(bad) &&
              !palette.Add("ramp", 1, 1, ramp) && !palette.Add("bad", 2, 2, ramp, 6),
          "terrain-tracks.palette-validates-owner-pitch-and-name");
    const auto* mask = palette.Resolve(id);
    const auto waves = palette.Add("wave", 1, 3, std::array<uint8_t, 3>{0, 255, 0});
    Check(mask && mask->Sample(.5f, .5f) == .5f && mask->Sample(1.1f, 0.f) == 0.f &&
              palette.SizeBytes() == 7,
          "terrain-tracks.bilinear-coverage");
    tracks.StampTexture(palette, bad, {}, {0, -1}, {2, 2}, .4f);
    tracks.StampTexture(palette, id, {}, {}, {2, 2}, .4f);
    Check(!tracks.Pages(), "terrain-tracks.invalid-texture-does-not-allocate");
    tracks.StampTexture(palette, id, {}, {0, -1}, {2, 2}, .4f);
    publish({}, first);
    Check(dirty == 4 && sample(7, 0) == 39 && sample(-8, 0) == 1 && sample(8, 0) == 0,
          "terrain-tracks.texture-across-four-pages");
    tracks.StampTexture(palette, id, {}, {1, 0}, {4, 2}, -.64f);
    publish({}, first);
    Check(sample(7, 0) == 39 && sample(0, 15) == -63 && sample(0, -16) == -1,
          "terrain-tracks.oriented-bank-preserves-compaction");
    tracks.Clear();
    tracks.StampSweep(palette, waves, {-2, 0}, {2, 0}, .5f, .32f, 0.f, 2.f);
    publish({}, first);
    std::array<int, 32> whole{};
    for (int i = 0; i < 32; ++i)
        whole[i] = sample(i - 16, 0);
    Check(whole[0] == 2 && whole[7] == 30 && whole[16] == 2,
          "terrain-tracks.profile-repeats-with-travel");
    tracks.Clear();
    tracks.StampSweep(palette, waves, {-2, 0}, {-.5f, 0}, .5f, .32f, 0.f, 2.f);
    tracks.StampSweep(palette, waves, {-.5f, 0}, {2, 0}, .5f, .32f, 1.5f, 2.f);
    publish({}, first);
    bool continuous = true;
    for (int i = 0; i < 32; ++i)
        continuous &= whole[i] == sample(i - 16, 0);
    Check(continuous, "terrain-tracks.profile-phase-survives-split-strokes");
}

static void TestCanopyColumn() {
    using namespace tour;
    glm::vec4 planes[6]{};
    planes[0] = {1, 0, 0, -11};
    const glm::vec2 half(10, 5);
    Check(!CanopyColumnVisible({}, half, planes), "canopy.column-x-outside");
    Check(CanopyColumnVisible({1, 0}, half, planes), "canopy.column-touch-kept");
    // No single plane excludes an infinite column, but y >= 100 - x
    // and y <= 80 + z have no common solution on this tile.
    planes[0] = {1, 1, 0, -100};
    planes[1] = {0, -1, 1, 80};
    Check(!CanopyColumnVisible({}, half, planes), "canopy.column-disjoint-y");
    Check(CanopyColumnVisible({5, 0}, half, planes), "canopy.column-grazing-corner");
    planes[1] = {};
    Check(CanopyColumnVisible({-10000, 0}, half, planes), "canopy.column-open-y");
    planes[0].y = std::numeric_limits<float>::quiet_NaN();
    Check(CanopyColumnVisible({}, half, planes), "canopy.column-invalid-plane");
}

static void TestCanopyAnchor() {
    using namespace tour;
    const auto forest = [](int x, uint32_t mix) {
        WorldTileData data;
        data.domain.extentMin = {1000.f * x, 0.f};
        data.domain.extentMax = data.domain.extentMin + 1000.f;
        data.heights.width = data.heights.height = 2;
        data.heights.heights.assign(4, 60.f);
        data.eco.width = data.eco.height = 2;
        data.eco.channels = 1;
        data.eco.weights.assign(4, 1.f);
        data.stands.assign(32 * 32, mix);
        return data;
    };
    constexpr uint32_t stand = (76u << 24) | 7u;
    // A non-power-of-two texel pitch puts cell 5499 on opposite sides
    // of a density bin for reciprocal multiply and single-step division.
    // The gameplay lookup must find the tree emitted by the GPU.
    {
        auto stripe = forest(7, stand);
        auto& mask = stripe.eco;
        mask.width = mask.height = 129;
        mask.origin = stripe.domain.extentMin;
        mask.spacing = glm::vec2(7.8125f);
        mask.weights.resize(mask.width * mask.height);
        for (size_t i = 0; i < mask.weights.size(); ++i)
            mask.weights[i] = float((i % mask.width) & 1u);
        std::vector<TreeCylinder> hits;
        const TrunkShape shape[] = {{.3f, 10.f}};
        QueryCanopy(stripe, {7, 0, 0}, shape, {7645, 146}, {7646, 147}, hits);
        Check(hits.size() == 1 && hits[0].id.w[0] == 0xa03bcbfbu,
              "canopy.anchor-reciprocal-density-boundary");
    }
    {
        auto source = forest(-1, stand);
        const TileID tile{-1, 0, 0};
        CanopyDecision decision;
        constexpr uint32_t cells = CanopyConfig::Side * CanopyConfig::Side;
        Check(!InspectCanopyCell(source, tile, 0, 0, decision) &&
                  !InspectCanopyCell(source, tile, 2, cells, decision),
              "canopy.inspect-invalid-input");
        const TrunkShape shape[] = {{.3f, 10.f}, {.15f, 5.f}};
        std::vector<TreeCylinder> hits;
        source.eco.weights.assign(4, .5f);
        QueryCanopy(source, tile, shape, {-1000, 0}, {0, 1000}, hits);
        size_t next = 0;
        bool match = true;
        for (uint32_t i = 0; i < cells; ++i) {
            if (!InspectCanopyCell(source, tile, 2, i, decision) ||
                decision.accepted != (decision.draw < decision.threshold)) {
                match = false;
                break;
            }
            if (!decision.accepted)
                continue;
            if (next >= hits.size() || hits[next].id != decision.id ||
                hits[next].species != decision.species || hits[next].scale != decision.scale ||
                hits[next].root.x != decision.xz.x || hits[next].root.z != decision.xz.y) {
                match = false;
                break;
            }
            ++next;
        }
        Check(match && next && next < cells && next == hits.size(), "canopy.inspect-query-parity");
        source.eco.weights.assign(4, 0.f);
        Check(InspectCanopyCell(source, tile, 2, 0, decision) && !decision.accepted &&
                  decision.threshold == 0.f,
              "canopy.inspect-rejection");
        source.eco.channels = 4;
        source.eco.weights.assign(16, 0.f);
        std::fill_n(source.eco.weights.begin() + 4, 4, 1.f);
        source.stands.clear();
        Check(InspectCanopyCell(source, tile, 2, 0, decision) && decision.accepted &&
                  decision.channel == 1 && decision.stand == 0,
              "canopy.inspect-green-fallback");
        source.stands.push_back(1);
        Check(!InspectCanopyCell(source, tile, 2, 0, decision), "canopy.inspect-malformed-stands");
    }
    auto left = forest(-1, stand);
    auto right = forest(0, stand);
    const CanopyAnchor sample{{0, 62, 500}, 1u, 76u, 94u, 35.f};
    auto a = sample, b = sample;
    Check(a.Consider(left, {-1, 0, 0}, 2) && b.Consider(right, {}, 2), "canopy.anchor-across-edge");
    a.Consider(right, {}, 2);
    b.Consider(left, {-1, 0, 0}, 2);
    Check(a.ground == b.ground && a.distanceSq < 64.f && std::abs(a.ground.y - 60.f) < 1.e-4f,
          "canopy.anchor-nearest-independent-of-tile-order");

    // Collision reads four planes. The renderer retains green as plane 0.
    auto data = forest(0, stand);
    data.eco.channels = 4;
    data.eco.weights.assign(16, 0.f);
    std::fill_n(data.eco.weights.begin() + 4, 4, 1.f);
    std::vector<TreeCylinder> trees;
    const TrunkShape shapes[] = {{.3f, 10.f}, {.15f, 5.f}};
    QueryCanopy(data, {}, shapes, {0, 492}, {8, 508}, trees);
    auto anchor = sample;
    const bool found = anchor.Consider(right, {}, 2);
    Check(found && std::any_of(trees.begin(),
                               trees.end(),
                               [&](const auto& t) {
                                   return t.species == 0 && t.root.x == anchor.ground.x &&
                                          t.root.z == anchor.ground.z;
                               }),
          "canopy.anchor-uses-collision-tree");
    auto reject = [&](WorldTileData& t) {
        auto q = sample;
        return !q.Consider(t, {}, 2);
    };
    auto fir = forest(0, (76u << 24) | (7u << 3));
    auto frost = forest(0, (202u << 24) | 7u);
    Check(reject(fir) && reject(frost), "canopy.anchor-species-and-stand-gates");
    data.heights.heights.assign(4, 29.f);
    Check(reject(data), "canopy.anchor-water");
    right.eco.weights.assign(4, 0.f);
    Check(reject(right), "canopy.anchor-clearing");
    fir.stands.clear();
    Check(reject(fir), "canopy.anchor-no-stand-lookup");
}

int main() {
    TestCanopyColumn();
    TestCanopyAnchor();
    TestTerrainTracks();
    TestSplineProducer();
    TestPaintedPointCloud();
    TestStableDeterminism();
    TestChannels();
    TestPrototypeSelect();
    TestPointsSoA();
    TestRenderInstanceAbi();
    TestGridDomain();
    TestMeshAlias();
    TestHeightfield();
    TestFieldEval();
    TestAcceptance();
    TestNoise();
    TestTileDeterminism();
    TestTileStreamingOrder();
    TestOracleEdges();
    TestMinDistance();
    TestTileCache();
    TestTransientDraws();
    TestGpuPushAbi();
    TestMinDistanceVolume();
    TestOverrides();
    TestOverrideAllAttrs();
    TestOverrideNodeFilter();
    TestExclusions();
    TestCacheRoundTrip();
    TestPhysicsQuery();
    TestPromotion();
    TestPushBridge();
    TestProgramValidation();
    TestKernelAlgorithmParity();
    TestScatterParams();
    TestMeshKernelParity();
    TestHfKernelParity();
    TestConBridge();
    TestConBruteForce();
    TestDrawFeed();
    TestTerrainUpload();
    TestTerrainGroups();
    TestTerrainBrush();
    TestTerrainRaycast();
    TestWorldBridge();
    TestWorldResidency();
    TestBakedPlacement();
    std::cout << (g_failures == 0 ? "ALL PASS " : "FAILURES ") << g_checks << " checks\n";
    return g_failures == 0 ? 0 : 1;
}
