// Copyright (c) 2026 Samuel Martin
// SPDX-License-Identifier: MIT

// pak_host_tests: CPU-only regression tests for the pak-viewer HOST layer
// (app/src): CLI parsing (validated numerics, the --pak gate, the
// dedicated options object), pak path resolution (the exe-relative
// fallback for ordinary relative paths), and corruption handling
// (PakBackend::Open fail-closed on garbage / CRC-torn images). No GPU,
// no window: everything here runs headless in CI.

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <Windows.h> // GetModuleFileNameA (exe-relative resolution test)
#else
#include <unistd.h> // readlink (/proc/self/exe)
#endif

#include <algorithm>
#include <atomic>
#include <memory>
#include <thread>

#include "AssetManager.h"
#include "AssetStore.h"
#include "AudioRuntime.h"
#include "BenchGpuFrames.h"
#include "DeployCheck.h"
#include "Engine/WorldPartition/WorldEnvTiles.h"
#include "Host.h"
#include "PakLaunch.h"
#include "PakPreload.h"
#include "PakWorldLoader.h"
#include "ProjectRuntime.h"
#include "ProjectSceneResolver.h"
#include "ProjectScenes.h"
#include "Runtime.h"
#include <Engine/Asset/tour.h>
#include <Engine/Scene/atmosphere_profile.h>
#include <Engine/Scene/node_schema.h>
#include <Engine/Scene/scene.h>

#include <Engine/Asset/asset_plan.h>
#include <Engine/Graph/world_effects.h>

#include <artifact_cache/artifact_cache.h> // HashBytes (the name digests)

#include <Engine/App/Element.h>
#include <Engine/App/app.h>
#include <Engine/App/world.h>
#include <Engine/App/world_page.h>
#include <Engine/Asset/appmanifest.h>
#include <Engine/Asset/cluster_serializer.h>
#include <Engine/Asset/pak.h>
#include <Engine/Scene/scene.h>
#include <Engine/Scene/scene_tables.h>
#include <Engine/Utils/LutIo.h>
#include <Engine/Vfs/vfs.h>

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

void TestBenchGpuFrames() {
    app::BenchGpuFrames gaps(9);
    Check(!gaps.Record(0, 100.) && !gaps.Record(1, 200.) && !gaps.Finish().count,
          "bench.gpu.omit-warmup-and-tail");
    Check(gaps.Record(1, 2.) == 2 && !gaps.Record(0, -1.) && gaps.Record(1, 7.) == 3,
          "bench.gpu.retire-by-flight");
    Check(!gaps.Record(0, std::numeric_limits<double>::quiet_NaN()) && gaps.Record(0, 3.) == 6,
          "bench.gpu.missing-advances-slot");
    gaps.InvalidateFlights();
    Check(!gaps.Record(0, 9.) && !gaps.Record(1, 1.) && gaps.Measured() == 9,
          "bench.gpu.resize-forgets-submissions");
    const auto sample = gaps.Finish();
    Check(sample.count == 3 && sample.mean == 4. && sample.p50 == 3. && sample.p95 == 7. &&
              sample.p99 == 7. && sample.maximum == 7.,
          "bench.gpu.valid-only");
    app::BenchGpuFrames sorted(101);
    sorted.Record(0, 9.);
    for (int i = 100; i > 0; --i)
        sorted.Record(0, double(i));
    const auto full = sorted.Finish();
    Check(full.count == 100 && full.mean == 50.5 && full.p50 == 50. && full.p95 == 95. &&
              full.p99 == 99. && full.maximum == 100.,
          "bench.gpu.nearest-rank");
}

// ---- CLI parsing (app::ParsePakAppArgs -> app::ViewerOptions) ----

bool ParseOk(std::vector<const char*> argv, app::ViewerOptions& opts) {
    int exitCode = 0;
    return app::ParsePakAppArgs(int(argv.size()), argv.data(), opts, exitCode) && exitCode == 0;
}

bool ParseFails(std::vector<const char*> argv, int& exitCode) {
    app::ViewerOptions opts;
    return !app::ParsePakAppArgs(int(argv.size()), argv.data(), opts, exitCode);
}

void TestBistroValley() {
    using namespace tour::worldpartition;
    const auto path = std::filesystem::path(__FILE__).parent_path().parent_path() /
                      "benchmarks/bistro_valley.tour";
    auto page = std::make_unique<tour::WorldPage>(nullptr);
    page->SetOfflineMode(true);
    auto& scene = page->m_hierarchy;
    tour::addNode(scene, -1, 0, false);
    tour::Doc doc;
    std::string error;
    if (!tour::LoadTour(path.string(), doc, error) ||
        !tour::ApplyTourToCluster(*page, doc, nullptr, &error)) {
        std::cerr << error << "\n";
        Check(false, "valley.replay");
        return;
    }
    Check(scene.tables.schemaAssocs.size() == 5, "valley.cooked-ecotopes");
    scene.environment = scene.defaultEnvironment;
    tour::recalculateGlobalTransforms(scene);
    const auto extent = ComputeEnvGridExtent(scene, {});
    WorldEnvTiles grid;
    const bool built =
        grid.Build(scene, extent.gridMin, extent.dimX, extent.dimZ, extent.yMin, extent.yMax);
    Check(built && grid.RecordCount() == 6 && grid.AnyVolumetricFog(), "valley.five-volumes");
    if (!built)
        return;
    const auto marsh = grid.At({-516, 55, -1320});
    const auto heath = grid.At({660, 126, -990});
    const auto base = grid.Records()[0].vol.y;
    Check(marsh.record && grid.Records()[marsh.record].vol.y > 10 * base, "valley.dense-westmere");
    Check(heath.record && grid.Records()[heath.record].vol.y < base, "valley.clear-heath");
    // Westmere's top face is at 105 m with an outside fade of 154 m.
    const auto fade = grid.At({-516, 182, -1320});
    Check(fade.record == marsh.record && std::abs(fade.weight - 0.5f) < 1e-4f &&
              grid.At({-516, 270, -1320}).record == 0,
          "valley.height-feather-and-base");
    // A point along the rotated bend's long axis lies outside an
    // unrotated box of the same width, but should have full coverage.
    const auto bend = grid.At({235, 41, 192});
    Check(bend.record && bend.weight > 0.999f, "valley.bend-rotation");
}

void TestEcotopeLighting() {
    using namespace tour::worldpartition;
    auto page = std::make_unique<tour::WorldPage>(nullptr);
    page->SetOfflineMode(true);
    auto& scene = page->m_hierarchy;
    tour::addNode(scene, -1, 0, false);
    tour::Doc doc;
    std::string err;
    // Keep X disjoint and span more than 512 m along Z to exercise the far list.
    const std::string text = R"(
createTransform -root -name "inlet" -t 32 32 32 0 0 0 -s 48 32 320;
setEnvVolume -ref 0 -t 1 64 0.01 0.3 0.4 0.5 300 0.2 0.6 0.3 0.001 0.4 38 0.05;
setSchema -ref 0 -at 46106 -t 0;
createTransform -root -name "lake" -t 288 32 32 0 0 0 -s 48 32 320;
setEnvVolume -ref 1 -t 1 64 0.005 0.3 0.4 0.5 300 0.2 0.6 0.3 0.001 0.4 38 0.05;
setSchema -ref 1 -at 46106 -t 0;
createTransform -root -name "field" -t 544 32 32 0 0 0 -s 48 32 320;
setEnvVolume -ref 2 -t 1 64 0.001;
setSchema -ref 2 -at 46106 -t 1;
createTransform -root -name "heath" -t 800 32 32 0 0 0 -s 48 32 320;
setEnvVolume -ref 3 -t 1 64 0.0001;
setSchema -ref 3 -at 46106 -t 2;
createTransform -root -name "settings" -t 0 0 0 0 0 0 -s 1 1 1;
setSchema -ref 4 -at 46107 -v "18446744073709551615" -t 1 0 0 1 1 0;
editorSet -k "env.default.sunIntensity" -v "32000";
editorSet -k "env.default.sunAzimuth" -v "90";
editorSet -k "env.default.sunElevation" -v "15";
editorSet -k "env.default.sunColor" -v "1 0.8 0.5";
editorSet -k "env.default.skyIntensity" -v "610";
editorSet -k "env.default.volSun" -v "0.1";
editorSet -k "env.default.volAnisotropy" -v "0.5";
editorSet -k "env.default.volumetrics" -v "1";
editorSet -k "env.default.fogQuality" -v "2";
editorSet -k "env.default.volHeightFalloff" -v "0";
editorSet -k "render.bloomIntensity" -v "0.1";
)";
    if (!tour::LoadTourFromString(text, doc, err) ||
        !tour::ApplyTourToCluster(*page, doc, nullptr, &err)) {
        Check(false, "ecotope.replay");
        return;
    }
    auto config = nlohmann::json::parse(R"({"atmosphereScale":{"distanceScale":5,
        "heightScale":2,"mie":1.5,"referenceY":29,"aerialPerspective":1}})");
    const auto air = tour::ReadAtmosphereScale(config);
    Check(air.distanceScale == 5 && air.heightScale == 2 && air.mie == 1.5f &&
              air.referenceY == 29 && air.rayleigh == 1 && air.aerialPerspective == 1,
          "atmosphere.map-parameters");
    for (const auto* bad : {R"({"aerialPerspective":5})",
                            R"({"mie":-1})",
                            R"({"heightScale":0})",
                            R"({"misprint":1})"}) {
        config["atmosphereScale"] = nlohmann::json::parse(bad);
        bool rejected = false;
        try {
            (void)tour::ReadAtmosphereScale(config);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        Check(rejected, "atmosphere.reject-bad-map-before-mutation");
    }
    const auto& sun = scene.defaultEnvironment;
    Check(sun.sunIntensity == 32000 && sun.sunAzimuth == 90 && sun.sunElevation == 15 &&
              sun.sunColor.r > sun.sunColor.b && sun.volumetricSun > 0 &&
              sun.volumetricAnisotropy > 0.4f && scene.renderSettings.bloomIntensity < 0.15f,
          "ecotope.low-sun-and-scattering");
    scene.environment = scene.defaultEnvironment;
    tour::recalculateGlobalTransforms(scene);
    const auto e = ComputeEnvGridExtent(scene, {});
    WorldEnvTiles grid;
    if (!grid.Build(scene, e.gridMin, e.dimX, e.dimZ, e.yMin, e.yMax)) {
        Check(false, "ecotope.build-zones");
        return;
    }
    auto sample = [&](glm::vec3 p) {
        const auto id = grid.At(p).record;
        Check(id && grid.Records()[id].vol == grid.Shapes()[id].vol &&
                  grid.Records()[id].fog == grid.Shapes()[id].fog &&
                  grid.Records()[id].sky == grid.Shapes()[id].sky,
              "ecotope.ray-and-cell-looks-match");
        return grid.Records()[id];
    };
    const auto inlet = sample({32, 32, 32});
    const auto lake = sample({288, 32, 32});
    const auto field = sample({544, 32, 32});
    const auto heath = sample({800, 32, 32});
    Check(grid.CanCullFogZonesPerRay(), "ecotope.complete-fog-list");
    Check(inlet.vol.y > lake.vol.y && lake.vol.y > field.vol.y && field.vol.y > heath.vol.y,
          "ecotope.density-and-zone-override");
    Check(inlet.sky == lake.sky && inlet.fog == lake.fog && inlet.sky.w < field.sky.w &&
              inlet.vol.x < field.vol.x && inlet.fog.y > inlet.fog.x && inlet.fog.y > inlet.fog.z,
          "ecotope.shared-marsh-sky-and-fog");
    Check(inlet.vol.z == 38 && inlet.vol.w > 0.04f && field.vol.w == 0 &&
              grid.At({32, 144, 32}).record == 0 &&
              std::abs(grid.At({32, 96, 32}).weight - 0.5f) < 1e-5f,
          "ecotope.height-override-feather-and-escape");
    for (const auto& bad : {R"({"density":-1})",
                            R"({"scattering":5})",
                            R"({"sunIntensity":1})",
                            R"({"skyColor":[1,2,3]})",
                            R"({"heightFallof":0.1})"}) {
        bool threw = false;
        try {
            tour::ApplyAtmosphere(scene.environment, nlohmann::json::parse(bad));
        } catch (const std::exception&) {
            threw = true;
        }
        Check(threw, "ecotope.reject-bad-profile");
    }
}

void TestSchemaRoundTrip() {
    const auto root = std::filesystem::path(__FILE__).parent_path().parent_path();
    std::string error;
    auto page = std::make_unique<tour::WorldPage>(nullptr);
    page->SetOfflineMode(true);
    tour::addNode(page->m_hierarchy, -1, 0, false);
    tour::Doc doc;
    Check(!tour::LoadTourFromString("setEnvVolume -ref 0 -t 1 0 0.1;", doc, error),
          "map.invalid-feather");
    Check(!tour::LoadTourFromString("setSchema -ref 0 -at 46101 -t nan;", doc, error),
          "map.nonfinite");
    Check(tour::LoadTourFromString("setSchema -ref 2 -at 46101 -t 1;", doc, error) &&
              !tour::ApplyTourToCluster(*page, doc, nullptr, &error),
          "map.dangling-ref");
    std::ifstream in(root / "benchmarks/maps.nodeschema");
    std::vector<smvk::NodeSchema> layouts;
    tour::PakWriter writer;
    if (!smvk::ParseNodeSchemaFile(
            std::string(std::istreambuf_iterator<char>(in), {}), layouts, error) ||
        !tour::LoadTour((root / "tests/fixtures/descent.tour").string(), doc, error) ||
        !tour::ApplyTourToCluster(*page, doc, nullptr, &error) ||
        !smvk::SerializeCluster(*page, writer, nullptr, &error, layouts.data(), layouts.size())) {
        std::cerr << error << "\n";
        Check(false, "descent.cook");
        return;
    }
    const auto image = writer.Finalize();
    const auto reader = tour::PakReader::Open(std::span<const uint8_t>(image), error);
    const auto* entry =
        reader ? reader->Find(tour::PakAssetKind::Scene, "<cluster-local>#scene") : nullptr;
    tour::TransformHierarchy scene;
    std::string name;
    if (!entry || !smvk::ParseSceneBlob(reader->Payload(*entry), scene, name, nullptr, error)) {
        Check(false, "descent.unpack");
        return;
    }
    Check(scene.tables.schemaAssocs.size() == page->m_hierarchy.tables.schemaAssocs.size() &&
              scene.tables.schemaAssocs.size() == 8,
          "schema.cooked-map-associations");
}

void TestTerrainProviders() {
    using app::SelectTerrainPak;
    using app::TerrainProvider;
    std::array p{TerrainProvider{"scene", false},
                 TerrainProvider{"desert.pak", false},
                 TerrainProvider{"world/island.pak", false}};
    auto rejected = [&](std::string_view name) {
        try {
            (void)SelectTerrainPak(p, 0, name);
            return false;
        } catch (const std::invalid_argument&) {
            return true;
        }
    };
    Check(!SelectTerrainPak(p, 0, {}), "terrain.mesh-only");
    p[2].hasTerrain = true;
    Check(SelectTerrainPak(p, 0, {}) == 2, "terrain.unique");
    Check(rejected("desert.pak") && rejected("missing.pak"), "terrain.invalid-dependency");
    p[1].hasTerrain = true;
    Check(rejected({}) && SelectTerrainPak(p, 0, "island.pak") == 2, "terrain.explicit");
    std::swap(p[1], p[2]);
    Check(rejected({}) && SelectTerrainPak(p, 0, "island.pak") == 1, "terrain.mount-order");
    p[2].name = "other/island.pak";
    Check(rejected("island.pak") && SelectTerrainPak(p, 0, "world/island.pak") == 1,
          "terrain.duplicate-filename");
    p[0].hasTerrain = true;
    Check(SelectTerrainPak(p, 0, {}) == 0 && rejected("other/island.pak"), "terrain.entry-wins");

    auto world = std::make_unique<tour::World>();
    tour::PakWriter writer;
    writer.AddBlob(tour::PakAssetKind::Terrain, "terrain/meta", std::vector<uint8_t>{1, 2});
    const auto image = writer.Finalize();
    std::string err;
    auto reader = tour::PakReader::Open(std::span<const uint8_t>(image), err);
    Check(reader && !world->LoadTerrainFromPak(*reader, err) && !err.empty(),
          "terrain.corrupt-metadata");
    auto& terrain = world->terrainSource;
    Check(!terrain.WaterLevel(), "water.unset");
    terrain.effects = std::make_shared<tour::WorldEffects>();
    terrain.effects->water = 50.f;
    Check(terrain.WaterLevel() == 50.f && terrain.WaterLevel(0.f) == 0.f,
          "water.authored-or-explicit-zero");
}

void TestPageAdmission() {
    struct Streamer {
        uint32_t meshes = 0;
        uint64_t vertices = 0;
        void SetMaxLoadedMeshes(uint32_t n) {
            meshes = n;
        }
        void SetMaxLoadedVertices(uint64_t n) {
            vertices = n;
        }
    };
    constexpr auto key = "TOURMALINE_GEOMETRY_BUDGET_MB";
    const auto set = [](const char* name, const char* value) {
#ifdef _WIN32
        _putenv_s(name, value ? value : "");
#else
        if (value)
            setenv(name, value, 1);
        else
            unsetenv(name);
#endif
    };
    constexpr uint64_t cap = 512ull << 16;
    constexpr uint64_t autoLimit = cap * 85 / 100;
    struct Case {
        const char* env;
        uint64_t limit;
        const char* source;
    };
    for (const Case& c : {Case{nullptr, autoLimit, "automatic"},
                          {"0", autoLimit, "automatic"},
                          {"1", 65536, "environment"},
                          {"4096", cap, "environment"},
                          {"4097", autoLimit, "automatic"},
                          {"8192", autoLimit, "automatic"},
                          {"23xyz", autoLimit, "automatic"}}) {
        set(key, c.env);
        set("TOURMALINE_COARSE_ONLY", nullptr);
        auto run = tour::RunConfig::Parse();
        // Mutating the environment after parse must not affect either path.
        set(key, "3");
        set("TOURMALINE_COARSE_ONLY", "1");
        Streamer single, project;
        std::ostringstream a, b;
        const auto budget = run.Geometry();
        app::ConfigurePageStreamer(single, budget, cap, 17, 1000, a);
        app::ConfigurePageStreamer(project, budget, cap, 31, 1000, b);
        Check(single.vertices == c.limit && project.vertices == c.limit && single.meshes == 1000 &&
                  project.meshes == 1000 && a.str() == b.str() &&
                  a.str().find(std::string("source=") + c.source + " ") != std::string::npos &&
                  a.str().find("pageVertices=" + std::to_string(c.limit) + " ") !=
                      std::string::npos,
              "pakhost.geometry.same-limit-and-log");
    }
    app::ViewerOptions opts;
    Check(ParseOk({"App", "--pak", "x.pak", "--geometry-budget-mb=6144"}, opts),
          "pakhost.geometry.aggregate-cli");
    auto run = tour::RunConfig::Parse();
    run.geometryArenaMb = uint32_t(opts.geometryBudgetMb);
    const auto budget = run.Geometry();
    Streamer coarse;
    std::ostringstream log;
    constexpr uint64_t bigCap = 2048ull << 16;
    app::ConfigurePageStreamer(coarse, budget, bigCap, 17, 1000, log);
    Check(coarse.vertices == bigCap * 85 / 100 && coarse.meshes == 17 &&
              log.str().find("source=cli requestedMiB=6144 ") != std::string::npos &&
              budget.PromotionBytes(6144ull << 20) == (2048ull << 20),
          "pakhost.geometry.cli-wins-coarse");
    set(key, nullptr);
    set("TOURMALINE_COARSE_ONLY", nullptr);
}

void TestCliParse() {
    app::ViewerOptions opts;
    Check(ParseOk(
              {"App", "--content-dir", "shared tree", "--pak=a.pak", "--pak", "b.pak", "--no-vfs"},
              opts) &&
              opts.contentDir == "shared tree" && opts.noVfs && opts.pakPaths.size() == 2,
          "cli.content-dir.multi-pak-no-vfs");
    Check(ParseOk({"App", "--project=demo.tapp", "--content-dir=store"}, opts) &&
              opts.contentDir == "store",
          "cli.content-dir.manifest");
    int benchExit = 0;
    Check(ParseFails({"App", "--pak=x.pak", "--descent-500"}, benchExit),
          "cli.reject-project-only-flag");
    Check(ParseOk({"App", "--pak=a", "--pak=b", "--terrain-pak", "b"}, opts) &&
              opts.terrainPak == "b",
          "cli.terrain-source");
    Check(ParseOk({"App", "--project=demo.tapp", "--terrain-pak=island.pak"}, opts) &&
              opts.terrainPak == "island.pak",
          "cli.terrain-project");
    Check(ParseFails({"App", "--pak=a", "--terrain-pak=b"}, benchExit) &&
              ParseFails({"App", "--project=a", "--terrain-pak="}, benchExit),
          "cli.reject-unmounted-or-empty-terrain");
    app::PakAppConfig cfg;
    cfg.extraElements.emplace_back();
    Check(cfg.EnableExtensions(false), "cli.interactive-extensions");
    for (const char* flag : {"--bench_turn", "--bench_move", "--bench_turn=-30"}) {
        Check(ParseOk({"App", "--pak=x.pak", flag}, cfg.cli) && cfg.cli.IsBenchmark() &&
                  cfg.cli.implicitBench && cfg.cli.benchFrames == 300 &&
                  !cfg.EnableExtensions(false) && cfg.EnableExtensions(true),
              "cli.movement-normalized-before-extensions");
    }
    Check(ParseOk({"App", "--pak=x.pak", "--bench_turn", "--bench=12"}, cfg.cli) &&
              !cfg.cli.implicitBench && cfg.cli.benchFrames == 12 && !cfg.EnableExtensions(false),
          "cli.explicit-budget-wins");
    Check(ParseOk({"App", "--pak=x.pak", "--bench-passes", "--bench=12"}, opts) &&
              opts.benchPasses && opts.benchFrames == 12,
          "cli.bench-pass-profile");
    Check(ParseFails({"App", "--pak=x.pak", "--bench-passes"}, benchExit) &&
              benchExit == EXIT_FAILURE,
          "cli.bench-pass-profile.requires-budget");
    int dirExit = 0;
    Check(ParseFails({"App", "--pak=x.pak", "--content-dir"}, dirExit) && dirExit == EXIT_FAILURE &&
              ParseFails({"App", "--content-dir=", "--pak=x.pak"}, dirExit) &&
              ParseFails({"App", "--content-dir", "--no-vfs", "--pak=x.pak"}, dirExit),
          "cli.content-dir.requires-value");
    Check(ParseOk({"App", "--pak", "x.pak"}, opts) && opts.pakPath == "x.pak" && !opts.leanStartup,
          "cli.pak.required-value");
    Check(ParseOk({"App", "--pak", "x.pak", "--lean"}, opts) && opts.leanStartup && !opts.capture &&
              !opts.minimal,
          "cli.lean");
    Check(ParseOk({"App", "--pak=y.pak", "--scene-index=3"}, opts) && opts.sceneIndex == 3,
          "cli.scene-index.equals-form");
    Check(ParseOk(
              {"App", "--pak", "x.pak", "--geometry-budget-mb", "3072", "--texture-budget-mb=2048"},
              opts) &&
              opts.geometryBudgetMb == 3072 && opts.textureBudgetMb == 2048,
          "cli.gpu-budgets");
    Check(ParseOk(
              {"App", "--pak", "x.pak", "--geometry-budget-mb=6144", "--texture-budget-mb", "512"},
              opts) &&
              opts.geometryBudgetMb == 6144 && opts.textureBudgetMb == 512,
          "cli.gpu-budgets-equals");
    for (const char* bad : {"--geometry-budget-mb=0",
                            "--geometry-budget-mb=6145",
                            "--texture-budget-mb=512oops",
                            "--texture-budget-mb=-1",
                            "--texture-budget-mb=65537",
                            "--texture-budget-mb"}) {
        int ec = 0;
        Check(ParseFails({"App", "--pak", "x.pak", bad}, ec) && ec != 0, "cli.bad-gpu-budget");
    }
    // The required-flag gate: no --pak, no run.
    {
        int ec = 0;
        Check(ParseFails({"App"}, ec) && ec != 0, "cli.no-pak-refused");
    }
    // Unknown args refuse with a failure exit.
    {
        int ec = 0;
        Check(ParseFails({"App", "--pak", "x.pak", "--nonsense"}, ec) && ec != 0,
              "cli.unknown-arg-refused");
    }
    // --help exits SUCCESS (documented usage path).
    {
        int ec = 1;
        app::ViewerOptions opts;
        std::vector<const char*> helpArgv = {"App", "--help"};
        Check(!app::ParsePakAppArgs(int(helpArgv.size()), helpArgv.data(), opts, ec) && ec == 0,
              "cli.help-success-exit");
    }
    // THE REMOVED --gltf (the App never touches glTF — import-only
    // content, the editor/import.exe own it): with the special-case
    // handler gone, the flag is exactly any other unknown argument.
    {
        int ec = 0;
        Check(ParseFails({"App", "--pak", "x.pak", "--gltf"}, ec) && ec != 0,
              "cli.gltf-is-unknown-arg");
    }
    // ---- the --project launch (the appmanifest surface) -------------
    Check(ParseOk({"App", "--project", "build/sponza.tapp"}, opts) &&
              opts.project == "build/sponza.tapp",
          "cli.project.value");
    Check(ParseOk({"App", "--project=world.tapp", "--no-vfs"}, opts) &&
              opts.project == "world.tapp" && opts.noVfs,
          "cli.project.equals-form");
    // --project satisfies the entry-point gate on its own.
    Check(ParseOk({"App", "--project", "sponza.tapp"}, opts), "cli.project.solo-runs");
    // Mutual exclusion: the appmanifest owns the entry point.
    {
        int ec = 0;
        Check(ParseFails({"App", "--project", "s.tapp", "--pak", "x.pak"}, ec) && ec != 0,
              "cli.project.pak-exclusive");
    }
    {
        int ec = 0;
        Check(ParseFails({"App", "--project", "s.tapp", "--scene-index", "1"}, ec) && ec != 0,
              "cli.project.scene-index-exclusive");
    }
    // ---- Validated numerics (finding #11): malformed values REFUSE the
    // launch instead of silently mapping to zero. The old atoi/atof
    // accepted all of these as 0 — and a zero bench budget silently
    // flipped the run to interactive (a bench script spinning forever).
    {
        int ec = 0;
        Check(ParseFails({"App", "--pak", "x.pak", "--bench", "12x"}, ec),
              "cli.bench.malformed-refused");
    }
    {
        int ec = 0;
        Check(ParseFails({"App", "--pak", "x.pak", "--bench=0"}, ec), "cli.bench.zero-refused");
    }
    {
        int ec = 0;
        Check(ParseFails({"App", "--pak", "x.pak", "--scene-index=abc"}, ec),
              "cli.scene-index.malformed-refused");
    }
    {
        int ec = 0;
        Check(ParseFails({"App", "--pak", "x.pak", "--scene-index=-1"}, ec),
              "cli.scene-index.negative-refused");
    }
    {
        int ec = 0;
        Check(ParseFails({"App", "--pak", "x.pak", "--bench_move=fast"}, ec),
              "cli.bench_move.malformed-refused");
    }
    {
        int ec = 0;
        Check(ParseFails({"App", "--pak", "x.pak", "--bench_move=99999"}, ec),
              "cli.bench_move.out-of-range-refused");
    }
    // Well-formed values still parse.
    Check(
        ParseOk(
            {"App", "--pak", "x.pak", "--bench", "64", "--bench_move", "4.5", "--scene-index", "2"},
            opts) &&
            opts.benchFrames == 64 &&
            (opts.benchMoveSpeed > 4.49f && opts.benchMoveSpeed < 4.51f) && opts.sceneIndex == 2,
        "cli.numerics-well-formed-accepted");
    for (const char* flag : {"--bench_move=300", "--bench-move=300"}) {
        Check(ParseOk({"App", "--pak", "x.pak", flag}, opts) && opts.benchMoveSpeed == 300.0f,
              "cli.bench-move-inline");
    }
    // ---- The dedicated options object (finding #16): the parser cannot
    // erase host-supplied config. Pre-install an extension hook + a run
    // pin, parse, verify both survive untouched (the old wholesale
    // `cfg = PakAppConfig{}` reset silently wiped them).
    {
        app::PakAppConfig cfg;
        bool hookRan = false;
        cfg.extraElements.push_back([&hookRan](tour::App&,
                                               tour::WorldRenderer&,
                                               std::shared_ptr<tour::World*>,
                                               const std::shared_ptr<app::ProjectRuntime>&) {
            hookRan = true;
            return nullptr;
        });
        cfg.extraOwnsCamera = true;
        app::ViewerOptions& optsRef = cfg.cli;
        Check(ParseOk({"App", "--pak", "x.pak"}, optsRef) && !cfg.extraElements.empty() &&
                  !hookRan && cfg.extraOwnsCamera,
              "cli.parse.preserves-host-config");
    }
    // ---- The multi-pak + --scene surface (the discovery lane's CLI):
    // --pak is REPEATABLE (one legacy lane, several = the multi-pak
    // discovery lane), --scene names the entry by its cooked identity,
    // and the addressing forms never mix.
    {
        app::ViewerOptions opts;
        Check(ParseOk({"App", "--pak", "a.pak", "--pak", "b.pak", "--scene", "Crypt"}, opts) &&
                  opts.pakPaths.size() == 2 && opts.pakPaths[1] == "b.pak" &&
                  opts.pakPath == "a.pak" && opts.sceneName == "Crypt" && opts.sceneIndex == 0,
              "cli.multi-pak-scene-parse");
        app::ViewerOptions eq;
        Check(ParseOk({"App", "--pak=a.pak", "--scene=Crypt"}, eq) && eq.pakPaths.size() == 1 &&
                  eq.sceneName == "Crypt",
              "cli.scene-equals-form");
        // Index vs identity never mixes.
        int ec = 0;
        Check(ParseFails({"App", "--pak", "x.pak", "--scene", "S", "--scene-index", "1"}, ec) &&
                  ec != 0,
              "cli.scene-vs-index-exclusive");
        // --scene has no effect with --project (the manifest names the
        // entry by identity).
        Check(ParseFails({"App", "--project", "g.tapp", "--scene", "S"}, ec) && ec != 0,
              "cli.scene-with-project-refused");
    }
}

// ---- THE APPLICATION-FACING RUNTIME (app::RunGame's pieces) ----------
// Headless: the packaged-default entry resolution (the pure half).
// The game element's hook pump + the context's services ride a real
// graphics host — the golden/e2e lanes own those (the GameProject
// sample's BUILD instantiates RunGame + the typed gate end to end).

void TestRuntime() {
    // ArgsWithDefaultEntry: the packaged appmanifest beside the EXE
    // becomes the entry point unless the caller named one; an empty
    // default disables the whole lane.
    {
        const char* argv[2] = {"Game", "--irrelevant-flag"};
        std::vector<const char*> args = app::ArgsWithDefaultEntry(2, argv, "game.tapp");
        Check(args.size() == 4 && std::string(args[2]) == "--project" &&
                  std::string(args[3]).find("game.tapp") != std::string::npos,
              "rt.default-entry-appended");
        // A caller-named entry (either form) wins: nothing appended.
        const char* argvPak[3] = {"Game", "--pak", "x.pak"};
        std::vector<const char*> withPak = app::ArgsWithDefaultEntry(3, argvPak, "game.tapp");
        Check(withPak.size() == 3, "rt.explicit-pak-wins");
        const char* argvProject[3] = {"Game", "--project", "y.tapp"};
        std::vector<const char*> withProject =
            app::ArgsWithDefaultEntry(3, argvProject, "game.tapp");
        Check(withProject.size() == 3, "rt.explicit-project-wins");
        // The empty default disables the lane (the caller MUST name
        // an entry — the parse gate below refuses otherwise).
        std::vector<const char*> disabled = app::ArgsWithDefaultEntry(2, argv, "");
        Check(disabled.size() == 2, "rt.empty-default-disabled");
    }
    // The GameLaunchOptions defaults: one service-less camera-free
    // launch with the game.tapp default.
    {
        app::GameLaunchOptions opts;
        Check(opts.services.empty() && !opts.extraOwnsCamera && opts.defaultManifest == "game.tapp",
              "rt.launch-options-defaults");
    }
}

// ---- Pak path resolution (app::ResolvePakOpenPath) ----

void TestPakPathResolution() {
    namespace fs = std::filesystem;
    // Scratch tree under the temp dir: one "cwd" root and one "exe" root
    // (the TEST BINARY's directory — the exe-relative fallback's base).
    const fs::path tmp = fs::temp_directory_path() / "tourmaline_pak_host_tests";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    const fs::path exeDir = fs::absolute(fs::path([]() {
#ifdef _WIN32
                                char buf[1024] = {};
                                GetModuleFileNameA(nullptr, buf, DWORD(sizeof(buf)));
                                return std::string(buf);
#else
                                char buf[4096] = {};
                                const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
                                if (n > 0)
                                    buf[n] = '\0';
                                return std::string(buf);
#endif
                            }()))
                                .parent_path();
    const fs::path exePakDir = exeDir / "pakhost_test_content";
    fs::create_directories(exePakDir, ec);
    const fs::path exePak = exePakDir / "relative.pak";
    {
        std::ofstream f(exePak, std::ios::binary);
        f << "fake pak bytes";
    }
    // The finding (#12): an ORDINARY relative path whose file exists ONLY
    // beside the executable (not in the CWD) must resolve through the
    // exe-relative fallback. Run with the CWD parked in the scratch dir
    // where the pak does NOT exist.
    const fs::path cwdSave = fs::current_path(ec);
    fs::current_path(tmp, ec);
    {
        const auto store = tmp / "common assets";
        fs::create_directories(store / "paks");
        fs::create_directories("content/paks");
        std::ofstream("content/paks/level.pak") << "stale";
        std::ofstream(store / "paks/level.pak") << "shared";
        std::ofstream(store / "paks/game.tapp") << "manifest";
        tour::RunConfig run;
        Check(run.ResolveContentPath("content/paks/level.pak") == "content/paks/level.pak" &&
                  std::string(run.LooseContentRoot()) == "content",
              "content.default-layout");
        run.contentDir = "overridden";
        Check(run.PrepareContentDir("common assets") &&
                  fs::equivalent(run.LooseContentRoot(), store),
              "content.cli-precedes-config");
        for (const char* path : {"level.pak", "paks/level.pak", "content/paks/level.pak"})
            Check(fs::equivalent(run.ResolveContentPath(path), store / "paks/level.pak"),
                  "content.shared-pak");
        Check(fs::equivalent(run.ResolveContentPath("game.tapp"), store / "paks/game.tapp"),
              "content.shared-manifest");
        Check(run.ResolveContentPath(exePak.string()) == exePak.string() &&
                  run.ResolveContentPath("./content/paks/level.pak") ==
                      "./content/paks/level.pak" &&
                  run.ResolveContentPath("../demo.tapp") == "../demo.tapp",
              "content.explicit-paths-preserved");
        std::ofstream("game.tapp") << "packaged";
        Check(run.ResolveContentPath("game.tapp") == "game.tapp", "content.packaged-game");
        Check(!run.PrepareContentDir("does-not-exist") && !run.PrepareContentDir("game.tapp"),
              "content.invalid-root");
    }
    {
        const std::string resolved = app::ResolvePakOpenPath("pakhost_test_content/relative.pak");
        Check(!resolved.empty() && fs::path(resolved) == fs::absolute(exePak),
              "pakpath.ordinary-relative.exe-relative-fallback");
    }
    // Missing everywhere: empty result (the launch-failure path) — the
    // KickPakPreload future must report the error without throwing
    // (headless launch failures must EXIT, not crash or hang).
    {
        const std::string resolved = app::ResolvePakOpenPath("pakhost_test_content/absent.pak");
        Check(resolved.empty(), "pakpath.missing-empty");
        auto fut = app::KickPakPreload("pakhost_test_content/absent.pak");
        const app::PakPreload pre = fut.get();
        Check(!pre.backend && !pre.error.empty(), "pakpath.preload-missing-pak.errors-gracefully");
    }
    fs::current_path(cwdSave, ec);
    // Absolute paths resolve as-is (no fallback needed).
    {
        const std::string resolved = app::ResolvePakOpenPath(exePak.string());
        Check(!resolved.empty(), "pakpath.absolute-as-is");
    }
    fs::remove_all(tmp, ec);
}

void TestEntryTexturePreload() {
    namespace fs = std::filesystem;
    const auto path = fs::temp_directory_path() / "tourmaline_preload_entry_test.pak";
    const auto writeCorruptPage = [&](bool scene, const std::string& name) {
        tour::PakWriter writer;
        if (scene)
            writer.AddBlob(tour::PakAssetKind::Scene, "#scene", {1});
        writer.AddBlob(tour::PakAssetKind::Texture, name, {1, 2, 3, 4});
        auto image = writer.Finalize();
        std::string err;
        auto reader = tour::PakReader::Open(image, err);
        const auto* entry = reader ? reader->Find(tour::PakAssetKind::Texture, name) : nullptr;
        if (!entry)
            return false;
        image[entry->offset] ^= 1;
        std::ofstream out(path, std::ios::binary);
        out.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
        return out.good();
    };
    const auto loadEntry = [&] {
        return app::KickPakPreload(path.string(), {}, {}, app::PakPreloadMode::EntryScene).get();
    };
    Check(writeCorruptPage(true, "bad.ktx2"), "preload.texture.fixture");
    Check(app::KickPakPreload(path.string()).get().backend != nullptr, "preload.directory.lazy");
    {
        const auto pre = loadEntry();
        Check(!pre.backend && !pre.image && pre.error.find("bad.ktx2") != std::string::npos,
              "preload.entry.texture-crc");
    }
    Check(writeCorruptPage(false, "bad.ktx2") && loadEntry().backend, "preload.sceneless.lazy");
    Check(writeCorruptPage(true, "old.anim") && loadEntry().backend,
          "preload.legacy-animation.lazy");
    std::error_code ec;
    fs::remove(path, ec);
}

// Anim clips are raw VFS assets, not Texture-kind KTX payloads.
void TestAnimPakKind() {
    const std::string path = "content/models/knight/walk.anim";
    const std::string text = "tourAnim test clip bytes";
    tour::PakWriter writer;
    Check(writer.AddBlob(
              tour::PakAssetKind::Anim, path, std::vector<uint8_t>(text.begin(), text.end())),
          "anim.writer-adds-dedicated-kind");
    const auto image = writer.Finalize();
    std::string err;
    auto backend =
        tour::PakBackend::Open(std::make_shared<std::vector<uint8_t>>(image), "anim-test", err);
    Check(backend != nullptr, "anim.pak-opens");
    if (!backend)
        return;
    const auto& reader = backend->Reader();
    Check(reader.Find(tour::PakAssetKind::Anim, path) != nullptr &&
              reader.BlobsOfKind(tour::PakAssetKind::Texture).empty(),
          "anim.not-classified-as-texture");
    Check(backend->Exists(path), "anim.vfs-exists");
    auto bytes = backend->TryRead(path);
    Check(bytes && std::string(bytes->begin(), bytes->end()) == text, "anim.vfs-returns-raw-clip");
    const auto stat = backend->Stat(path);
    Check(stat && stat->size == text.size(), "anim.vfs-stat-raw-size");
    const auto listing = backend->ListDir("content/models/knight");
    Check(std::find(listing.begin(), listing.end(), path) != listing.end(), "anim.vfs-listed");
}

// ---- Corruption handling (tour::PakBackend::Open fail-closed) ----

void TestPakCorruption() {
    // A minimal VALID pak via PakWriter (a single Scene-kind blob).
    tour::PakWriter writer;
    Check(writer.AddBlob(tour::PakAssetKind::Scene, "scene/only", {1, 2, 3, 4}),
          "pakcorruption.writer-adds-blob");
    const std::vector<uint8_t> image = writer.Finalize();
    {
        std::string err;
        auto backend =
            tour::PakBackend::Open(std::make_shared<std::vector<uint8_t>>(image), "ok", err);
        Check(backend != nullptr, "pakcorruption.valid-pak-opens");
    }
    // Payload must reject copied and foreign TOC entries before touching
    // the per-reader verification/decompression caches.
    {
        std::string err;
        auto first = tour::PakReader::Open(image, err);
        auto second = tour::PakReader::Open(image, err);
        Check(first.has_value() && second.has_value(), "pakcorruption.provenance-readers-open");
        if (first && second) {
            const auto* owned = first->Find(tour::PakAssetKind::Scene, "scene/only");
            const auto* foreign = second->Find(tour::PakAssetKind::Scene, "scene/only");
            bool valid = owned && first->Payload(*owned).size() == 4;
            bool copiedRejected = false, foreignRejected = false;
            if (owned) {
                const tour::PakTocEntry copy = *owned;
                try {
                    (void)first->Payload(copy);
                } catch (const std::invalid_argument&) {
                    copiedRejected = true;
                }
            }
            if (foreign) {
                try {
                    (void)first->Payload(*foreign);
                } catch (const std::invalid_argument&) {
                    foreignRejected = true;
                }
            }
            Check(valid && copiedRejected && foreignRejected,
                  "pakcorruption.payload-rejects-unowned-entry");
        }
    }
    // Garbage bytes: rejected with a reason.
    {
        std::string err;
        const std::vector<uint8_t> garbage(64, 0xAB);
        auto backend =
            tour::PakBackend::Open(std::make_shared<std::vector<uint8_t>>(garbage), "bad", err);
        Check(backend == nullptr && !err.empty(), "pakcorruption.garbage-rejected");
    }
    // A torn page write (SMP8): the small mount still opens (the TOC
    // metadata is intact) - the corrupt PAGE fails at its fetch and
    // VerifyAll names it (the lazy per-page contract; the deployment
    // gate calls VerifyAll, the runtime never hashes at boot).
    {
        std::vector<uint8_t> torn = image;
        torn[32] ^= 0xFF; // the scene blob's first payload byte
        std::string err;
        auto backend =
            tour::PakBackend::Open(std::make_shared<std::vector<uint8_t>>(torn), "torn", err);
        Check(backend != nullptr, "pakcorruption.torn-mount-tolerates");
        bool caught = false;
        if (backend) {
            try {
                const auto* e = backend->Reader().Find(tour::PakAssetKind::Scene, "scene/only");
                if (e)
                    (void)backend->Reader().Payload(*e);
            } catch (const std::runtime_error&) {
                caught = true;
            }
            std::string verr;
            Check(caught && !backend->Reader().VerifyAll(verr), "pakcorruption.torn-page-detected");
        }
    }
    // Truncated image: rejected.
    {
        std::vector<uint8_t> trunc(image.begin(), image.begin() + std::ptrdiff_t(image.size() / 2));
        std::string err;
        auto backend =
            tour::PakBackend::Open(std::make_shared<std::vector<uint8_t>>(trunc), "short", err);
        Check(backend == nullptr && !err.empty(), "pakcorruption.truncated-rejected");
    }
}

// ---- Static-flag application (app::ApplyCookedStaticFlags — the
// loader's decision seam, driven on hand-built value worlds; finding B:
// an authored ALL-DYNAMIC cooked scene must never be misread as a legacy
// pak and re-frozen viewer-side) ----

// One offline cluster with a two-node hierarchy, optionally carrying the
// serialized-static-section flag (the cooked discriminator) and/or a
// skeleton.
std::unique_ptr<tour::World> WorldWithOneCluster(bool staticsSerialized, bool skeleton) {
    auto world = std::make_unique<tour::World>();
    auto cluster = std::make_unique<tour::WorldPage>(nullptr);
    cluster->SetOfflineMode(true);
    addNode(cluster->m_hierarchy, -1, 0);
    addNode(cluster->m_hierarchy, 0, 1);
    cluster->m_hierarchy.staticRoot.assign(cluster->m_hierarchy.hierarchy.size(), 0);
    cluster->m_hierarchy.staticRootsSerialized = staticsSerialized;
    cluster->cookedStaticBvhPresent = staticsSerialized; // cooked paks carry both sections
    cluster->hasSkeleton = skeleton;
    world->RegisterPage(std::move(cluster));
    return world;
}

bool AllNodesDynamic(const tour::World& world) {
    const ::tour::TransformHierarchy& s = world.pages.front()->m_hierarchy;
    return s.staticRoot.size() == s.hierarchy.size() &&
           std::all_of(s.staticRoot.begin(), s.staticRoot.end(), [](uint8_t v) { return v == 0; });
}

// The DEPLOYMENT VALIDATION GATE (DeployCheck.h): the content-address
// contract + existence + integrity, and the engine shader source.
void TestDeployCheck() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "tourmaline_deploycheck";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    // A minimal VALID pak.
    tour::PakWriter writer;
    Check(writer.AddBlob(tour::PakAssetKind::Scene, "scene/only", {1, 2, 3, 4}),
          "deploycheck.writer-adds-blob");
    const std::vector<uint8_t> image = writer.Finalize();
    // The content-addressed name: <stem>-<fnv1a64>.pak (exactly what
    // the recipe build's publish pass writes).
    const std::string digest = smvk::cache::HashBytes(image.data(), image.size());
    const fs::path addressed = tmp / ("game-" + digest + ".pak");
    {
        std::ofstream f(addressed, std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
    }
    {
        std::string err;
        Check(app::ValidatePakFile(addressed.generic_string(), err),
              "deploycheck.addressed-pak-passes");
        app::PakAppConfig cfg;
        cfg.cli.noVfs = true;
        Check(bool(app::OpenPakLaunch(cfg, {addressed.generic_string()}, err)),
              "launch.single.valid-addressed-without-ids");
    }
    // The SAME bytes under a WRONG digest name: the deployment
    // contract fails (a stale/wrong pak under the expected name).
    {
        const std::string wrong =
            digest == "0000000000000000" ? "ffffffffffffffff" : "0000000000000000";
        const fs::path badName = tmp / ("game-" + wrong + ".pak");
        {
            std::ofstream f(badName, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
        } // close + flush BEFORE the gate reads the bytes
        std::string err;
        const bool ok = app::ValidatePakFile(badName.generic_string(), err);
        if (!(!ok && err.find("content-address mismatch") != std::string::npos))
            std::cout << "  (wrong-digest: ok=" << ok << " err='" << err << "')\n";
        Check(!ok && err.find("content-address mismatch") != std::string::npos,
              "deploycheck.wrong-digest-fails");
        app::PakAppConfig cfg;
        cfg.cli.noVfs = true;
        const auto rejected = [&] {
            auto session = app::OpenPakLaunch(cfg, {badName.generic_string()}, err);
            return !session && err.find("content-address mismatch") != std::string::npos;
        };
        Check(rejected(), "launch.single.reject-wrong-address");
        cfg.cli.sceneName = "only";
        Check(rejected(), "launch.named.reject-wrong-address");
        cfg.cli.sceneName.clear();
        Check(
            !app::OpenPakLaunch(cfg, {addressed.generic_string(), badName.generic_string()}, err) &&
                err.find("content-address mismatch") != std::string::npos,
            "launch.multi.reject-wrong-address-on-second-provider");
    }
    // A PLAIN (legacy, non-addressed) name: passes on existence +
    // a valid image.
    {
        const fs::path plain = tmp / "plain.pak";
        {
            std::ofstream f(plain, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
        } // close + flush BEFORE the gate reads the bytes
        std::string err;
        const bool ok = app::ValidatePakFile(plain.generic_string(), err);
        if (!ok)
            std::cout << "  (plain: err='" << err << "')\n";
        Check(ok, "deploycheck.plain-name-passes");
        app::PakAppConfig cfg;
        Check(bool(app::OpenPakLaunch(cfg, {plain.generic_string()}, err)),
              "launch.single.plain-no-identity");
        // Preserve the TOC and corrupt only a stored page. Discovery is
        // intentionally lazy, but launch must reject this before preload.
        const auto reader = tour::PakReader::Open(image, err);
        if (reader && !reader->Entries().empty()) {
            auto broken = image;
            broken.at(size_t(reader->Entries().front().offset)) ^= 0x80;
            const auto page = (tmp / "bad-page.pak").generic_string();
            {
                std::ofstream out(page, std::ios::binary);
                out.write(reinterpret_cast<const char*>(broken.data()),
                          std::streamsize(broken.size()));
            }
            Check(bool(app::ProjectRuntime::OpenDiscovered({page}, err, false)),
                  "launch.single.toc-still-valid");
            Check(!app::OpenPakLaunch(cfg, {page}, err) &&
                      err.find("pak page corruption") != std::string::npos,
                  "launch.single.reject-bad-page-before-preload");
        } else {
            Check(false, "launch.single.bad-page-fixture");
        }
    }
    // Missing file: the actionable missing-deployment error.
    {
        std::string err;
        Check(!app::ValidatePakFile((tmp / "nope-0123456789abcdef.pak").generic_string(), err) &&
                  err.find("missing") != std::string::npos,
              "deploycheck.missing-pak-fails");
    }
    // Corrupt bytes under the RIGHT name: the integrity check fails.
    {
        std::vector<uint8_t> torn = image;
        torn[torn.size() / 2] ^= 0xFF;
        const fs::path tornPath = tmp / ("game-" + digest + ".pak");
        // (overwrite the good file with torn bytes)
        {
            std::ofstream f(tornPath, std::ios::binary | std::ios::trunc);
            f.write(reinterpret_cast<const char*>(torn.data()), std::streamsize(torn.size()));
        }
        std::string err;
        Check(!app::ValidatePakFile(tornPath.generic_string(), err) &&
                  err.find("integrity") != std::string::npos,
              "deploycheck.torn-pak-fails");
    }
    // The engine shader source: the test exe runs beside the build
    // tree's dev content/shaders/ (+ the deployed engine-shaders.pak)
    // — a source is mounted.
    {
        std::string err;
        Check(app::ValidateEngineShaderSource(err), "deploycheck.shader-source-present");
    }
}

void TestStaticFlagApplication() {
    // THE FINDING-B CASE: a COOKED ALL-DYNAMIC scene (the serialized static
    // section PRESENT, every mark false — an authored all-dynamic scene).
    // Honored verbatim: NO viewer-invented freeze (the old any_of form
    // misread exactly this scene as a legacy pak and blanket-froze it —
    // the regression the loader rework was supposed to remove).
    {
        auto world = WorldWithOneCluster(/*staticsSerialized=*/true,
                                         /*skeleton=*/false);
        app::ApplyCookedStaticFlags(*world, "alldynamic.pak");
        Check(AllNodesDynamic(*world), "pakhost.staticflags.alldynamic-cooked-honored");
    }
    // A cooked cluster with REAL marks stays untouched (nothing to do;
    // the marks are the cooked data).
    {
        auto world = WorldWithOneCluster(true, false);
        ::tour::TransformHierarchy& s = world->pages.front()->m_hierarchy;
        ::tour::MarkSubtreeStatic(s, 0);
        app::ApplyCookedStaticFlags(*world, "marked.pak");
        Check(s.staticRoot[0] == 1, "pakhost.staticflags.cooked-marks-preserved");
    }
    // LEGACY (pre-section) non-skinned cluster: strict by default (the
    // load path FAILS), and the legacyStaticFallback bool re-enables the
    // documented viewer-side freeze (the ONLY route to a freeze now).
    {
        auto world = WorldWithOneCluster(false, false);
        world->legacyStaticFallback = true;
        app::ApplyCookedStaticFlags(*world, "legacy.pak");
        Check(!AllNodesDynamic(*world) && world->pages.front()->m_hierarchy.staticRoot[0] == 1,
              "pakhost.staticflags.legacy-fallback-freezes");
    }
    // Skinned legacy cluster: NEVER frozen (the animation driver owns
    // its transforms — the fallback skips skeletons even without the
    // serialized section).
    {
        auto world = WorldWithOneCluster(false, true);
        app::ApplyCookedStaticFlags(*world, "skinned-legacy.pak");
        Check(AllNodesDynamic(*world), "pakhost.staticflags.skeleton-never-frozen");
    }
}

// ---- Parallel pak CRC first-use (finding C: PakCrc32's table init is a
// magic static now — the old lazy bool + unsynchronized fill was a data
// race when the FIRST CRC was the parallel one, with every worker racing
// the same table) ----
// MUST RUN FIRST in main: this process's very first PakCrc32 calls happen
// inside these concurrent threads, so the static's initialization is
// exercised exactly-once-under-race rather than pre-warmed.
void TestParallelCrcFirstUse() {
    std::vector<uint8_t> blob(4 * 1024 * 1024);
    for (size_t i = 0; i < blob.size(); ++i)
        blob[i] = uint8_t(i * 31u + (i >> 9));
    const uint32_t serial = tour::PakCrc32(blob.data(), blob.size());
    // One thread takes the PARALLEL path with small chunks (every worker
    // first-touches the table concurrently — the old race window); the
    // others first-touch it serially at the same time. All must agree
    // with the serial reference.
    std::atomic<uint32_t> mismatches{0};
    std::vector<std::thread> threads;
    for (int t = 0; t < 8; ++t)
        threads.emplace_back([&, t] {
            const uint32_t got = (t == 0)
                                     ? tour::PakCrc32Parallel(std::span<const uint8_t>(blob), 4096)
                                     : tour::PakCrc32(blob.data(), blob.size());
            if (got != serial)
                mismatches.fetch_add(1);
        });
    for (auto& th : threads)
        th.join();
    Check(mismatches.load() == 0, "pakcorruption.parallel-crc-first-use-agrees");
}

// ---- ProjectRuntime (the apphost's project façade) -------------------
// A pak with one Texture blob + a manifest with the [ids] row beside
// it: the stable id resolves to its row and to REAL BYTES through the
// pak backend (the v1 form of "LoadTexture(project::textures::Stone)").
void TestProjectRuntime() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "tourmaline_prt";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    const std::string vfsPath = "content/models/s/stone.png";
    const std::vector<uint8_t> ktx = {
        0xAB, 'K', 'T', 'X', ' ', '2', '0', 0x0D, 0x0A, 1, 2, 3, 4, 5};
    {
        tour::PakWriter w;
        w.AddBlob(
            tour::PakAssetKind::Texture,
            vfsPath,
            tour::BuildTexturePayload(vfsPath, -1, -1, -1, -1, std::span<const uint8_t>(ktx)));
        // THE PER-PAK IDENTITY TABLE (the "#ids" registry blob): the
        // runtime reads the records from THE PAK (the discovery lane —
        // the manifest's [ids] mirror is a vestigial compatibility
        // field the runtime ignores).
        const std::vector<tour::PakAssetIdRow> idRows = {
            {0x2000, smvk::kCatalogKindTexture, vfsPath, ""},
            {0x3000, smvk::kCatalogKindMesh, "content/models/s/rock.geometry", ""},
            {0x1000, smvk::kCatalogKindScene, "content/scenes/s.tour", ""},
        };
        w.AddBlob(
            tour::PakAssetKind::Identity, tour::kPakAssetIdsPath, tour::WriteAssetIdsBlob(idRows));
        const std::vector<uint8_t> image = w.Finalize();
        std::ofstream f(tmp / "shared.pak", std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
    }
    const fs::path tapp = tmp / "game.tapp";
    {
        std::ofstream f(tapp, std::ios::binary | std::ios::trunc);
        // appmanifest 2 (the RELEASE POINTER): entry + [paks] — no
        // [ids] mirror (the paks' own tables are the catalog), no
        // `catalog` line (the registry's record fold is the deployed
        // fingerprint).
        f << "# Tourmaline Runtime Project\n"
          << "appmanifest 2\n"
          << "entry shared.pak scene\n"
          << "\n[paks]\nshared.pak\n";
    }
    std::string err;
    auto rt = app::ProjectRuntime::Load(tapp.generic_string(), err);
    Check(bool(rt) && err.empty(), "prt.load");
    if (rt) {
        Check(rt->Manifest().paks.size() == 1 && rt->Registry().RecordCount() == 3,
              "prt.manifest-parsed");
        const tour::ContentRecord* record = rt->Asset(0x2000);
        Check(record && record->kind == smvk::kCatalogKindTexture && record->pak == "shared.pak" &&
                  record->path == vfsPath,
              "prt.asset-row");
        // The convergent reverse lookup (the registry's (kind, path)
        // join — the same record the id form returns).
        Check(rt->Asset(0x9999) == nullptr &&
                  rt->Registry().Find(smvk::kCatalogKindTexture, vfsPath) == record,
              "prt.asset-lookup");
        std::string rErr;
        auto bytes = rt->ReadAsset(0x2000, rErr);
        Check(bytes && *bytes == ktx && rErr.empty(), "prt.read-bytes");
        // THE SELECTIVE LANE (SMP8 + the pager): an asset read on a pak
        // NOBODY preloaded does ONE positional page read — no backend
        // was ever created, no whole-image preload ran (the small-load
        // acceptance contract). The load-time DISCOVERY consumed one
        // page first (the pak's own "#ids" identity table — the records
        // come from THE PAK now), so the counters start at 1: the asset
        // read is exactly ONE more.
        {
            Check(!rt->HasPak("shared.pak"), "prt.pager-no-backend-preloaded");
            std::string perr;
            std::shared_ptr<smvk::PakPager> pager = rt->OpenPakPager("shared.pak", perr);
            Check(pager && perr.empty(), "prt.pager-opens-lazily");
            if (pager) {
                const auto stats = pager->PageStats();
                const auto fileSize = fs::file_size(fs::path(rt->PakPath("shared.pak")));
                Check(stats.diskReads == 2 // discovery's #ids + the asset
                          && stats.bytesRead > 0 && stats.bytesRead < fileSize,
                      "prt.pager-selective-bytes");
                // The cached pager is THE one the read used (the lazy
                // cache): a second read attaches, no new disk read
                // (the count stays at the discovery + first-read pair).
                std::string rErr2;
                auto again = rt->ReadAsset(0x2000, rErr2);
                Check(again && *again == ktx && pager->PageStats().diskReads == 2,
                      "prt.pager-second-read-attaches");
            }
        }
        // Unknown ids + unserved paths fail LOUDLY (never a guess).
        std::string badErr;
        Check(!rt->ReadAsset(0x9999, badErr) && !badErr.empty(), "prt.unknown-id-fails");
        // Non-texture kinds refuse HONESTLY (the commit review's #4:
        // meshes/scenes are cluster-internal, not VFS bytes — the error
        // must say so, never the misleading "pak does not serve").
        {
            std::string meshErr;
            Check(!rt->ReadAsset(0x3000, meshErr) && meshErr.find("cluster") != std::string::npos,
                  "prt.mesh-read-honest-refusal");
            std::string sceneErr;
            Check(!rt->ReadAsset(0x1000, sceneErr) &&
                      sceneErr.find("identity") != std::string::npos,
                  "prt.scene-read-honest-refusal");
        }
        // A manifest-relative pak resolution: move the whole tree, the
        // runtime still resolves (RUN-04's contract through the façade).
        const fs::path moved = tmp / "moved";
        fs::create_directories(moved, ec);
        fs::copy(
            tmp / "shared.pak", moved / "shared.pak", fs::copy_options::overwrite_existing, ec);
        fs::copy(tapp, moved / "game.tapp", fs::copy_options::overwrite_existing, ec);
        std::string mErr;
        auto rt2 = app::ProjectRuntime::Load((moved / "game.tapp").generic_string(), mErr);
        std::string rErr2;
        Check(bool(rt2) && rt2->ReadAsset(0x2000, rErr2) && rErr2.empty(), "prt.moved-tree-reads");
        // ---- THE CONVERGENCE CONTRACT through the façade (the
        // consolidated content architecture's first acceptance
        // contract): a mod pak serving the record's path overrides
        // BOTH read forms — the id form (the compiled game) and the
        // path form (the serialized-content lane) resolve through the
        // SAME provider selection, and a toggle reveals the base
        // provider beneath.
        {
            std::vector<uint8_t> ktxMod = ktx;
            ktxMod.push_back(0xCCu);
            const fs::path modPak = tmp / "mod.pak";
            {
                tour::PakWriter w;
                w.AddBlob(tour::PakAssetKind::Texture,
                          vfsPath,
                          tour::BuildTexturePayload(
                              vfsPath, -1, -1, -1, -1, std::span<const uint8_t>(ktxMod)));
                const std::vector<uint8_t> image = w.Finalize();
                std::ofstream f(modPak, std::ios::binary | std::ios::trunc);
                f.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
            }
            std::string oErr;
            Check(rt->AddPakOverride("mod", modPak.generic_string(), oErr) && oErr.empty(),
                  "prt.override-registers");
            std::string idErr;
            auto idBytes = rt->ReadAsset(0x2000, idErr);
            std::string pErr;
            auto pathBytes = rt->ReadAssetByPath(smvk::kCatalogKindTexture, vfsPath, pErr);
            Check(idBytes && *idBytes == ktxMod && idErr.empty(), "prt.override-wins-id-form");
            Check(pathBytes && *pathBytes == ktxMod && pErr.empty(), "prt.override-wins-path-form");
            Check(idBytes && pathBytes && *idBytes == *pathBytes, "prt.forms-agree");
            // The between-launches toggle: disabling the override
            // reveals the base provider beneath (the shared.pak
            // pager lane — no backend was ever adopted here).
            rt->Registry().SetProviderEnabled("mod", false);
            std::string baseErr;
            auto baseBytes = rt->ReadAsset(0x2000, baseErr);
            Check(baseBytes && *baseBytes == ktx && baseErr.empty(), "prt.toggle-reveals-base");
        }
    } else {
        Check(false, "prt.manifest-parsed");
        Check(false, "prt.asset-row");
        Check(false, "prt.asset-lookup");
        Check(false, "prt.read-bytes");
        Check(false, "prt.pager-no-backend-preloaded");
        Check(false, "prt.pager-selective-bytes");
        Check(false, "prt.override-registers");
        Check(false, "prt.override-wins-id-form");
        Check(false, "prt.override-wins-path-form");
        Check(false, "prt.forms-agree");
        Check(false, "prt.toggle-reveals-base");
        Check(false, "prt.unknown-id-fails");
        Check(false, "prt.moved-tree-reads");
    }
}

// ---- ProjectScenes (the scene-instance layer over the façade) --------
// GPU-less end-to-end: the pak->cluster seam is replaced with a
// hand-built offline cluster (the test_world_entities recipe), so the
// whole LoadScene/LoadSceneAdditive/RemoveScene + ownership-prefetch
// machinery runs headless — the id->scene join, the instance table's
// stale-handle guarantee, and the ownership registry's pin semantics
// are the contracts under test. The default clusterLoader (the real
// DeserializeCluster) needs a GPU and is exercised by every cooked
// project launch instead.

// A minimal scene blob carrying a NAME (the v5 trailing name section —
// see ParseSceneBlob's trailing-section grammar): the v1 core + the
// v2 static / v3 lightmap marker sections + a zero-pair v4 lights
// section + the name. This is what ListPakScenes reports for the
// id->scene join.
std::vector<uint8_t> NamedSceneBlob(const std::string& name) {
    std::vector<uint8_t> b;
    const auto u32 = [&b](uint32_t v) {
        for (int i = 0; i < 4; ++i)
            b.push_back(uint8_t((v >> (8 * i)) & 0xFF));
    };
    const auto i32 = [&u32](int32_t v) { u32(uint32_t(v)); };
    u32(1); // node count
    i32(-1);
    i32(-1);
    i32(-1);
    i32(-1);
    i32(0); // hierarchy[0]
    for (float v : {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}) {
        uint32_t bits = 0;
        std::memcpy(&bits, &v, 4);
        u32(bits);
    }
    u32(0); // mesh pairs
    u32(0); // material pairs
    u32(0); // node-name pairs
    u32(0); // node names
    u32(0); // material names
    u32(1);
    b.push_back(0); // static section (v2): nodeCount bytes
    u32(1);
    b.push_back(0);             // lightmap section (v3): nodeCount bytes
    u32(0);                     // lights section (v4): zero pairs
    u32(uint32_t(name.size())); // scene name (v5)
    b.insert(b.end(), name.begin(), name.end());
    return b;
}

void TestProjectScenes() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "tourmaline_pscenes";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    const std::string texPath = "content/models/s/stone.png";
    const std::string lutPath = "content/luts/neutral.png";
    const std::vector<uint8_t> ktx = {0xAB, 'K', 'T', 'X', ' ', '2', '0', 0x0D, 0x0A, 7, 7, 7, 7};
    // A sound asset (the raw .wav bytes — Sound-kind blobs ride the
    // same VFS surface as textures; the façade's ReadAsset serves
    // them and the audio manager decodes them).
    const std::string wavPath = "content/audio/bells.wav";
    // 48 kHz mono PCM, 1024 nonzero 16-bit samples.
    std::vector<uint8_t> wav = {'R', 'I', 'F',  'F',  0x24, 8,   0,   0,    'W', 'A', 'V',
                                'E', 'f', 'm',  't',  ' ',  16,  0,   0,    0,   1,   0,
                                1,   0,   0x80, 0xBB, 0,    0,   0,   0x77, 1,   0,   2,
                                0,   16,  0,    'd',  'a',  't', 'a', 0,    8,   0,   0};
    wav.resize(44 + 2048, 0x20);
    // one.pak: a single named scene ("Church") + a texture + a sound.
    // two.pak: TWO scenes — the multi-scene refusal without a recorded
    // name.
    {
        tour::PakWriter w;
        w.AddBlob(tour::PakAssetKind::Scene, "recording/one", NamedSceneBlob("Church"));
        w.AddBlob(
            tour::PakAssetKind::Texture,
            texPath,
            tour::BuildTexturePayload(texPath, -1, -1, -1, -1, std::span<const uint8_t>(ktx)));
        // The catalog LUT travels in the same texture VFS channel,
        // preserving the original PNG bytes instead of KTX2.
        const fs::path lutFile = tmp / "neutral.png";
        std::vector<uint8_t> sourceLut(1024u * 32u * 4u, 255);
        Check(tour::LutWritePng(lutFile.string().c_str(), 1024, 32, sourceLut.data()),
              "am.lut-source-png");
        std::ifstream pngIn(lutFile, std::ios::binary);
        const std::vector<uint8_t> encodedPng((std::istreambuf_iterator<char>(pngIn)),
                                              std::istreambuf_iterator<char>());
        Check(!encodedPng.empty() &&
                  w.AddBlob(tour::PakAssetKind::Texture,
                            lutPath,
                            tour::BuildTexturePayload(
                                lutPath, -1, -1, -1, -1, std::span<const uint8_t>(encodedPng))),
              "am.lut-packed-by-catalog-path");
        w.AddBlob(tour::PakAssetKind::Sound, wavPath, wav);
        const std::string sky = R"({"skyIntensity":321,"atmosphereScale":{"mie":2.5}})";
        w.AddBlob(tour::PakAssetKind::Skybox,
                  "content/test.skybox",
                  std::vector<uint8_t>(sky.begin(), sky.end()));
        // THE PER-PAK IDENTITY TABLE (the records the runtime reads —
        // the manifest's [ids] mirror is vestigial): the scene row
        // carries the cooked NAME (the id->scene join).
        const std::vector<tour::PakAssetIdRow> idRows = {
            {0x1000, smvk::kCatalogKindScene, "content/scenes/church.tour", "Church"},
            {0x2000, smvk::kCatalogKindTexture, texPath, ""},
            {0x2002, smvk::kCatalogKindTexture, lutPath, ""},
            {0x4000, smvk::kCatalogKindSound, wavPath, ""},
        };
        w.AddBlob(
            tour::PakAssetKind::Identity, tour::kPakAssetIdsPath, tour::WriteAssetIdsBlob(idRows));
        const std::vector<uint8_t> image = w.Finalize();
        std::ofstream f(tmp / "one.pak", std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
    }
    {
        tour::PakWriter w;
        w.AddBlob(tour::PakAssetKind::Scene, "recording/two-a", NamedSceneBlob("Alpha"));
        w.AddBlob(tour::PakAssetKind::Scene, "recording/two-b", NamedSceneBlob("Beta"));
        // The scene row WITHOUT a name: the multi-scene pak refuses
        // loudly at load time (the single-scene inference has no
        // ground here — the exact refusal the battery pins).
        const std::vector<tour::PakAssetIdRow> idRows = {
            {0x1001, smvk::kCatalogKindScene, "content/scenes/two.tour", ""},
        };
        w.AddBlob(
            tour::PakAssetKind::Identity, tour::kPakAssetIdsPath, tour::WriteAssetIdsBlob(idRows));
        const std::vector<uint8_t> image = w.Finalize();
        std::ofstream f(tmp / "two.pak", std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
    }
    const fs::path tapp = tmp / "game.tapp";
    // The compiled-catalog contract's deployment half: the fingerprint
    // over the [ids] rows in emission order (scenes, textures, meshes,
    // sounds; id-sorted within - the fold the generated project.h
    // emits as CatalogFingerprint). IDENTITY ONLY (id, kind, path) —
    // no package addressing in the fold.
    const uint64_t fpIds[5] = {0x1000, 0x1001, 0x2000, 0x2002, 0x4000};
    const uint8_t fpKinds[5] = {smvk::kCatalogKindScene,
                                smvk::kCatalogKindScene,
                                smvk::kCatalogKindTexture,
                                smvk::kCatalogKindTexture,
                                smvk::kCatalogKindSound};
    const char* const fpPaths[5] = {"content/scenes/church.tour",
                                    "content/scenes/two.tour",
                                    "content/models/s/stone.png",
                                    lutPath.c_str(),
                                    "content/audio/bells.wav"};
    const uint64_t catalogFp = smvk::ComputeCatalogFingerprint(fpIds, fpKinds, fpPaths, 5);
    {
        std::ofstream f(tapp, std::ios::binary | std::ios::trunc);
        // appmanifest 2 (the RELEASE POINTER): entry + [paks] — the
        // records come from the paks' own "#ids" tables (added above),
        // the deployed fingerprint from the registry's record fold.
        f << "# Tourmaline Runtime Project\n"
          << "appmanifest 2\n"
          << "entry one.pak Church\n"
          << "\n[paks]\none.pak\ntwo.pak\n";
    }
    std::string err;
    auto rtOpt = app::ProjectRuntime::Load(tapp.generic_string(), err);
    Check(bool(rtOpt) && err.empty(), "pscenes.load-manifest");
    if (!rtOpt) {
        Check(false, "pscenes.ctor");
        Check(false, "pscenes.target-recorded-name");
        Check(false, "pscenes.load-additive");
        return;
    }
    app::ProjectRuntime& rt = *rtOpt;
    // ---- the compiled-catalog validation (the flattened project.h
    // contract): the game's Assets table + CatalogFingerprint prove
    // themselves against the deployment manifest.
    {
        using Desc = app::ProjectRuntime::CompiledAssetDesc;
        const Desc assets[5] = {
            {0x1000, smvk::kCatalogKindScene, "content/scenes/church.tour", ""},
            {0x1001, smvk::kCatalogKindScene, "content/scenes/two.tour", ""},
            {0x2000, smvk::kCatalogKindTexture, "content/models/s/stone.png", ""},
            {0x2002, smvk::kCatalogKindTexture, lutPath, ""},
            {0x4000, smvk::kCatalogKindSound, "content/audio/bells.wav", ""},
        };
        // Exercise the same pre-graphics path used by RunPakApp.
        {
            app::PakAppConfig cfg;
            cfg.cli.noVfs = true;
            const auto one = (tmp / "one.pak").generic_string();
            const auto two = (tmp / "two.pak").generic_string();
            std::string why;
            int calls = 0;
            cfg.compiledCatalogGate = [&](app::ProjectRuntime& session, std::string& reason) {
                ++calls;
                return session.AttachCompiledCatalog(assets, 5, catalogFp, reason);
            };
            Check(!app::OpenPakLaunch(cfg, {one}, why) && calls == 1 &&
                      why.find("compiled catalog rejected") != std::string::npos,
                  "launch.single-refuses-partial-catalog");
            cfg.cli.sceneName = "Church";
            Check(!app::OpenPakLaunch(cfg, {one}, why) && calls == 2,
                  "launch.named-scene-still-gated");
            auto direct = app::OpenPakLaunch(cfg, {one, two}, why);
            Check(direct && direct->CompiledCatalogAttached() && calls == 3,
                  "launch.multi-validates-once");
            cfg.cli.project = tapp.generic_string();
            auto project = app::OpenPakLaunch(cfg, {}, why);
            Check(project && project->CompiledCatalogAttached() && calls == 4,
                  "launch.manifest-validates-once");
            cfg.cli.project.clear();
            cfg.compiledCatalogGate = {};
            Check(bool(app::OpenPakLaunch(cfg, {one}, why)), "launch.viewer-no-gate");
            const auto other = (tmp / "other" / "one.pak").generic_string();
            Check(!app::OpenPakLaunch(cfg, {one, other}, why) &&
                      why.find("duplicate pak provider") != std::string::npos &&
                      why.find(other) != std::string::npos,
                  "launch.reject-provider-collision");

            for (const auto& session : {direct, project}) {
                if (!session)
                    continue;
                auto pre =
                    app::PreloadProvider(*session, "one.pak", app::PakPreloadMode::DirectoryOnly)
                        .get();
                Check(pre.backend && pre.scenePak == "one.pak" &&
                          fs::path(pre.openPath) == fs::path(one) &&
                          !session->AdoptPakBackend(one, pre.backend) &&
                          session->AdoptPakBackend(pre.scenePak, pre.backend) &&
                          session->OpenPak("one.pak", why) == pre.backend,
                      "launch.provider-name-and-shared-image");
            }
            if (direct) {
                using Payload = tour::worldpartition::DirectScenePayload;
                int prepared = 0;
                const auto backend = direct->Registry().BackendFor("one.pak");
                auto resolve = app::MakeProjectSceneResolver(
                    *direct,
                    [&](const tour::ContentRecord& row,
                        const tour::PakReader& reader,
                        Payload& out,
                        std::string&) {
                        ++prepared;
                        if (!backend || &reader != &backend->Reader() || row.sceneName != "Church")
                            return false;
                        out.scene = std::make_shared<tour::TransformHierarchy>();
                        return true;
                    });
                direct.reset();
                Payload result;
                Check(!resolve(0x2000, result, why) && !resolve(0xFFFF, result, why) &&
                          !resolve(0x1001, result, why) && prepared == 0,
                      "map.reject-non-scene-unknown-or-unavailable");
                Check(resolve(0x1000, result, why) && result.scene && prepared == 1,
                      "map.resolve-from-snapshot-after-session-release");
            }
        }
        std::string aErr;
        Check(rt.AttachCompiledCatalog(assets, 5, catalogFp, aErr) && aErr.empty() &&
                  rt.CompiledCatalogAttached(),
              "pscenes.catalog-attach-validates");
        // A WRONG fingerprint fails loudly (the version-skew case).
        std::string fErr;
        Check(!rt.AttachCompiledCatalog(assets, 5, catalogFp + 1, fErr) &&
                  fErr.find("mismatch") != std::string::npos,
              "pscenes.catalog-fingerprint-mismatch-fails");
        // A row the manifest does not carry fails loudly.
        {
            const Desc stray[1] = {{0x5000, smvk::kCatalogKindSound, "content/audio/x.wav", ""}};
            std::string sErr;
            Check(!rt.AttachCompiledCatalog(stray, 1, catalogFp, sErr) &&
                      sErr.find("0x20480") != std::string::npos,
                  "pscenes.catalog-unknown-row-fails");
        }
        // A moved path fails loudly (identity never drifts silently:
        // the compiled row and the deployed record must agree on the
        // LOGICAL PATH, the one field beyond id + kind).
        {
            const Desc moved[5] = {
                assets[0],
                assets[1],
                {0x2000, smvk::kCatalogKindTexture, "content/models/s/moved.png", ""},
                assets[3],
                assets[4]};
            std::string mErr;
            Check(!rt.AttachCompiledCatalog(moved, 5, catalogFp, mErr) &&
                      mErr.find("moved") != std::string::npos,
                  "pscenes.catalog-path-drift-fails");
        }
        // THE TYPED HELPER (the sample's bootstrap gate): a FOREIGN
        // project.h-shaped Desc proves its layout at instantiation
        // (static_asserts) and forwards — no reinterpret_cast in game
        // code, the pointer cast lives in ONE audited place.
        {
            struct GeneratedDesc {
                uint64_t id;
                uint8_t kind;
                std::string_view path;
                std::string_view sceneName;
            };
            const GeneratedDesc gen[5] = {
                {0x1000, smvk::kCatalogKindScene, "content/scenes/church.tour", ""},
                {0x1001, smvk::kCatalogKindScene, "content/scenes/two.tour", ""},
                {0x2000, smvk::kCatalogKindTexture, "content/models/s/stone.png", ""},
                {0x2002, smvk::kCatalogKindTexture, lutPath, ""},
                {0x4000, smvk::kCatalogKindSound, "content/audio/bells.wav", ""},
            };
            std::string gErr;
            Check(app::AttachCompiledCatalog(rt, gen, 5, catalogFp, gErr) && gErr.empty(),
                  "pscenes.typed-helper-attaches");
            // The null/count convention: nullptr valid ONLY with
            // count 0.
            const GeneratedDesc* none = nullptr;
            std::string nErr;
            Check(!app::AttachCompiledCatalog(rt, none, 2, catalogFp, nErr) &&
                      nErr.find("null pointer") != std::string::npos,
                  "pscenes.typed-helper-null-nonzero-refused");
            std::string zErr;
            Check(app::AttachCompiledCatalog(rt, none, 0, catalogFp, zErr) && zErr.empty(),
                  "pscenes.typed-helper-null-zero-ok");
        }
    }
    smvk::OverlayVfs vfs;
    app::ProjectScenes scenes(rt, vfs);
    Check(scenes.Valid() && vfs.Mounts().size() == 2, "pscenes.ctor");
    // The façade's reads serve through the SAME adopted backends (the
    // ctor's adopt-or-open pass — one image per pak whatever opens it).
    {
        std::string rErr;
        auto bytes = rt.ReadAsset(0x2000, rErr);
        Check(bytes && *bytes == ktx && rErr.empty(), "pscenes.facade-reads-through-shared-cache");
        // The SOUND kind: raw .wav bytes through the same channel (the
        // audio manager's PrefetchSound/PlaySound feed).
        std::string sErr;
        auto wavBytes = rt.ReadAsset(0x4000, sErr);
        Check(wavBytes && *wavBytes == wav && sErr.empty(), "pscenes.facade-reads-sound-bytes");
    }

    {
        auto world = WorldWithOneCluster(true, false);
        auto& scene = world->pages.front()->m_hierarchy;
        scene.envAuthored = true;
        scene.environment.skyboxUri = scene.defaultEnvironment.skyboxUri = "content/test.skybox";
        app::PostLoadTail(*world, "one", rt);
        for (int pass = 0; pass < 2; ++pass) {
            const auto& merged = world->m_hierarchy;
            Check(!world->terrainSource.effects && merged.environment.skyIntensity == 321 &&
                      merged.defaultEnvironment.skyIntensity == 321 &&
                      merged.environment.skyboxAtmosphere &&
                      merged.environment.skyboxAtmosphere->mie == 2.5f,
                  "skybox.mesh-only-rebuild");
            world->ResolveAndFixup_pages();
        }
    }
    // Resolve a real shared-pak WAV and walk through two overlapping regions.
    // Hold off the mixer for several game ticks to exercise queued loop ownership.
    {
        auto host = std::make_unique<tour::App>();
        tour::Config cfg{};
        cfg.deviceless = true;
        Check(host->m_audio.Init(cfg), "ambience.offline");
        auto world = WorldWithOneCluster(true, false);
        auto& scene = world->pages.front()->m_hierarchy;
        tour::SceneAudioSource source{};
        source.spatial = false;
        source.proximity = source.playOnLoad = true;
        source.volume = .2f;
        source.minDistance = 2;
        source.maxDistance = 8;
        source.sounds.push_back(tour::AudioSoundRef{"bed", wavPath, 0x4000, 1, true});
        auto offsets = std::make_shared<tour::AudioPlacement>();
        offsets->positions = {{0, 0, 0}, {40, 0, 0}};
        source.placement = offsets;
        SetAudioSource(scene, 0, source);
        SetAudioSource(scene, 1, source);
        world->ResolveAndFixup_pages();
        auto audio = app::MakeAudioRuntime(
            *host, tapp.generic_string(), std::make_shared<tour::World*>(world.get()), nullptr);
        std::vector<float> samples(2048);
        auto measure = [&](float x) {
            app::SetListener({x, 0, 0}, {0, 0, -1}, {0, 1, 0});
            for (int i = 0; i < 5; ++i)
                audio->onUpdate(.001f);
            for (int i = 0; i < 3; ++i)
                Check(host->m_audio.PumpOffline(samples.data(), 1024), "ambience.mix");
            float total = 0;
            for (float value : samples)
                total += std::abs(value);
            return total;
        };
        Check(measure(10) == 0, "ambience.initial-silence");
        const auto full = measure(0);
        const auto half = measure(5);
        Check(full > 0 && half > full * .45f && half < full * .55f, "ambience.distance-fade");
        Check(measure(9) == 0, "ambience.no-orphaned-loops");
        const auto returned = measure(1);
        Check(returned > full * .95f && returned < full * 1.05f, "ambience.reenter-once");
        const float other = measure(40);
        Check(other > full * .95f && other < full * 1.05f, "ambience.resolve-second-offset");
        world->pages.front()->m_hierarchy.tables.audioSources.clear();
        Check(measure(0) == 0, "ambience.retire-sources");
        audio->onDetach();
    }
    // The host can issue imperative audio calls before the first element
    // update. Drive the actual lazy session and mixer without a device.
    {
        tour::App host;
        tour::Config cfg{};
        cfg.deviceless = true;
        if (host.m_audio.Init(cfg)) {
            tour::World world;
            auto audio = app::MakeAudioRuntime(
                host, tapp.generic_string(), std::make_shared<tour::World*>(&world), nullptr);
            tour::SceneAudioSource def{};
            def.spatial = false;
            def.volume = 1.0f;
            def.playOnLoad = false;
            const auto emitter = world.SpawnAudioSource(glm::mat4(1.0f), UINT32_MAX, def);
            const auto node = world.AudioSourceNode(emitter);
            std::string audioErr;
            Check(app::PrefetchSound(0x4000, audioErr) && app::PrefetchSound(0x4000, audioErr),
                  "audio.prefetch-twice-before-update");
            Check(app::ReleaseSound(0x4000) && app::ReleaseSound(0x4000) &&
                      !app::ReleaseSound(0x4000),
                  "audio.pins-balanced");
            Check(!app::PlaySound(world, UINT32_MAX, 0x4000).valid(), "audio.reject-unmapped-node");
            const auto voice = app::PlaySound(world, node, 0x4000, 1.0f, &audioErr);
            Check(voice.valid() && audioErr.empty(), "audio.play-before-update");
            // The emitter's authored sound list is empty. Only the queued
            // voice keeps the decoded clip live across this update.
            audio->onUpdate(0.0f);
            std::vector<float> samples(2048);
            const auto audible = [&] {
                std::fill(samples.begin(), samples.end(), 0.0f);
                return host.m_audio.PumpOffline(samples.data(), 1024) &&
                       std::any_of(samples.begin(), samples.end(), [](float v) { return v != 0; });
            };
            Check(audible(), "audio.queued-voice-keeps-clip");
            app::StopSound(voice);
            def.playOnLoad = true;
            def.sounds.push_back(tour::AudioSoundRef{"Bells", wavPath, 0x4000, 1.0f, true});
            Check(app::PrefetchSound(0x4000, audioErr), "audio.pin-before-autoplay");
            Check(bool(world.SpawnAudioSource(glm::mat4(1.0f), UINT32_MAX, def)),
                  "audio.spawn-autoplay-source");
            audio->onUpdate(0.0f);
            Check(audible(), "audio.autoplay-cached-clip");
            Check(app::ReleaseSound(0x4000), "audio.release-after-autoplay");

            // The route belongs to A. B has a different mixer and a real emitter
            // with the same node index. Neither the factory nor a foreign World
            // may redirect imperative calls.
            auto hostB = std::make_unique<tour::App>();
            auto worldB = std::make_unique<tour::World>();
            Check(hostB->m_audio.Init(cfg), "audio.offline-second-device");
            def.playOnLoad = false;
            const auto emitterB = worldB->SpawnAudioSource(glm::mat4(1.0f), UINT32_MAX, def);
            const auto nodeB = worldB->AudioSourceNode(emitterB);
            auto sessionB = app::ProjectRuntime::Load(tapp.generic_string(), audioErr);
            auto sharedB = std::make_shared<app::ProjectRuntime>(std::move(*sessionB));
            const auto makeB = [&] {
                return app::MakeAudioRuntime(
                    *hostB, sharedB, std::make_shared<tour::World*>(worldB.get()), nullptr);
            };
            auto refused = makeB();
            Check(!refused, "audio.reject-second-host");
            refused.reset();
            Check(app::SetAudioSourceVolume(world, node, .75f) &&
                      !app::SetAudioSourceVolume(*worldB, nodeB, .1f) &&
                      !app::PlaySound(*worldB, nodeB, 0x4000).valid(),
                  "audio.reject-foreign-world");
            const auto queued = app::PlaySound(world, node, 0x4000);
            Check(queued.valid(), "audio.rejection-keeps-original-route");

            // The game thread detaches while only the mixer thread consumes
            // queued commands. Drain once more after detach to cover both orders.
            std::atomic<bool> running{false}, done{false};
            std::thread mixer([&] {
                do {
                    host.m_audio.PumpOffline(samples.data(), 16);
                    running = true;
                } while (!done);
            });
            while (!running)
                std::this_thread::yield();
            audio->onDetach();
            done = true;
            mixer.join();
            host.m_audio.PumpOffline(samples.data(), 16);
            Check(!host.m_audio.IsVoicePlaying(queued) &&
                      !app::SetAudioSourceVolume(world, node, .2f),
                  "audio.detach-drains-queued-voice");
            auto audioB = makeB();
            Check(bool(audioB), "audio.admit-after-detach");
            audio.reset(); // stale owner must not remove B
            auto refusedA = app::MakeAudioRuntime(
                host, tapp.generic_string(), std::make_shared<tour::World*>(&world), nullptr);
            Check(!refusedA, "audio.reject-lazy-second-host");
            const auto voiceB = app::PlaySound(*worldB, nodeB, 0x4000);
            app::StopSound(voice);
            Check(voiceB.valid() && voiceB.id != voice.id &&
                      hostB->m_audio.PumpOffline(samples.data(), 16) &&
                      hostB->m_audio.IsVoicePlaying(voiceB),
                  "audio.stale-stop-cannot-touch-next-mixer");
            audioB.reset();
            refusedA.reset();
            Check(!app::ReleaseSound(0x4000) && !app::PlaySound(world, node, 0x4000).valid(),
                  "audio.no-route-after-destruction");
            audio = app::MakeAudioRuntime(
                host, tapp.generic_string(), std::make_shared<tour::World*>(&world), nullptr);
            Check(audio && app::SetAudioSourceVolume(world, node, .5f),
                  "audio.fresh-owner-after-destruction");
        } else {
            Check(false, "audio.offline-init");
        }
    }

    // --- the id->scene join ---
    {
        std::string tErr;
        auto t = scenes.ResolveSceneTarget(0x1000, tErr);
        Check(t && tErr.empty() && t->pak == "one.pak" && t->sceneName == "Church" &&
                  t->sceneIndex == 0,
              "pscenes.target-recorded-name");
    }
    {
        std::string tErr;
        auto t = scenes.ResolveSceneTarget(0x2000, tErr);
        Check(!t && tErr.find("SCENE") != std::string::npos, "pscenes.target-kind-refusal");
    }
    {
        std::string tErr;
        Check(!scenes.ResolveSceneTarget(0x9999, tErr) && !tErr.empty(), "pscenes.target-unknown");
    }
    {
        // A multi-scene pak without a recorded name refuses loudly
        // (recook) — never "whatever scene sits at index 0".
        std::string tErr;
        auto t = scenes.ResolveSceneTarget(0x1001, tErr);
        Check(!t && tErr.find("recook") != std::string::npos, "pscenes.target-multiscene-refusal");
    }

    // --- loads (the GPU-less offline cluster seam) ---
    scenes.clusterLoader = [](tour::World& world,
                              smvk::ResourceManager* ctx,
                              const tour::PakReader& reader,
                              uint32_t sceneIndex,
                              tour::TextureStreamer* streamer,
                              std::shared_ptr<const tour::PakImage> imagePin,
                              const smvk::ExternalTextureResolver* externalTexture,
                              std::string& loadErr) -> tour::WorldPage* {
        (void)ctx;
        (void)reader;
        (void)sceneIndex;
        (void)streamer;
        (void)imagePin;
        (void)externalTexture;
        (void)loadErr;
        // The test_world_entities recipe: an offline cluster with one
        // root node + one light, registered into the world — the
        // resolve folds it into the merged scene and the light table
        // proves the fold happened.
        auto c = std::make_unique<tour::WorldPage>(nullptr);
        ::tour::SceneLight def{};
        def.type = ::tour::SceneLight::Type::Point;
        def.intensity = 100.0f;
        def.name = "test_light";
        auto handle = c->CreateLight(def);
        const int node = addNode(c->m_hierarchy, -1, 0);
        SetLight(c->m_hierarchy, uint32_t(node), handle.index());
        tour::WorldPage* raw = c.get();
        world.RegisterPage(std::move(c));
        return raw;
    };
    tour::World world;
    app::SceneHandle h1 = scenes.LoadSceneAdditive(world, nullptr, nullptr, 0x1000, err);
    Check(bool(h1) && err.empty(), "pscenes.load-additive");
    Check(scenes.LoadedSceneCount() == 1, "pscenes.count-1");
    Check(scenes.SceneCluster(h1) != nullptr && scenes.SceneContentId(h1) == 0x1000,
          "pscenes.instance-row");
    Check(world.lightLocations.size() == 1, "pscenes.world-light-folded");
    // An imported/additive scene node is also a World node. The runtime
    // TRS API must not depend on World::AddNode game-node registration.
    {
        const ::tour::NodeHandle imported =
            ::tour::MakeNodeHandle(world.m_hierarchy, ::tour::NodeId(0));
        const glm::vec3 moved(7.f, 8.f, 9.f);
        Check(imported != ::tour::kNodeInvalidHandle && world[imported].SetPosition(moved) &&
                  glm::distance(glm::vec3(world.m_hierarchy.localTransform[0][3]), moved) < 1e-4f,
              "pscenes.imported-world-node-set-position");
    }
    // Two instances of the SAME scene (two churches): distinct handles,
    // both alive.
    app::SceneHandle h2 = scenes.LoadSceneAdditive(world, nullptr, nullptr, 0x1000, err);
    Check(bool(h2) && h2 != h1 && scenes.LoadedSceneCount() == 2 &&
              world.lightLocations.size() == 2,
          "pscenes.second-instance");

    // The bound-context API preserves additive semantics without asking
    // gameplay call sites to pass upload services repeatedly. Use the
    // same GPU-less loader seam as the explicit call-path tests.
    {
        app::ProjectSceneRuntimeContext context{rt, vfs, nullptr, nullptr};
        app::ProjectScenes boundScenes(context);
        boundScenes.clusterLoader = scenes.clusterLoader;
        auto added = boundScenes.LoadSceneAdditive(world, 0x1000, err);
        Check(bool(added) && boundScenes.IsLoaded(added) && boundScenes.LoadedSceneCount() == 1 &&
                  world.lightLocations.size() == 3,
              "pscenes.context-additive");
        Check(boundScenes.RemoveScene(added, world, err) && world.lightLocations.size() == 2,
              "pscenes.context-additive-cleanup");
    }

    // ---- Prefabs are independent scene instances (no new asset kind) --
    // Each .tour scene occurrence gets its own cluster root/frame.
    {
        glm::mat4 aFrame(1.0f);
        aFrame[3] = glm::vec4(10.0f, 2.0f, 3.0f, 1.0f);
        glm::mat4 bFrame(1.0f);
        bFrame[3] = glm::vec4(-7.0f, 0.0f, 9.0f, 1.0f);
        app::SceneHandle prefabA =
            scenes.InstantiatePrefab(world, nullptr, nullptr, 0x1000, aFrame, err);
        app::SceneHandle prefabB =
            scenes.InstantiatePrefab(world, nullptr, nullptr, 0x1000, bFrame, err);
        Check(prefabA && prefabB && prefabA != prefabB && world.lightLocations.size() == 4,
              "prefab.two-occurrences");
        const auto* ca = scenes.SceneCluster(prefabA);
        const auto* cb = scenes.SceneCluster(prefabB);
        Check(ca && cb && ca != cb && ca->m_hierarchy.localTransform[0][3].x == 10.0f &&
                  cb->m_hierarchy.localTransform[0][3].x == -7.0f,
              "prefab.placement-isolated");
        glm::mat4 moved(1.0f);
        moved[3] = glm::vec4(22.0f, 0.0f, 0.0f, 1.0f);
        Check(scenes.SetPrefabTransform(prefabA, world, moved, err) &&
                  scenes.SetPrefabTransform(prefabA, world, moved, err) &&
                  scenes.SceneCluster(prefabA)->m_hierarchy.localTransform[0][3].x == 22.0f &&
                  scenes.SceneCluster(prefabB)->m_hierarchy.localTransform[0][3].x == -7.0f,
              "prefab.absolute-move-no-drift");
        Check(scenes.PrefabTransform(prefabA).has_value() &&
                  (*scenes.PrefabTransform(prefabA))[3].x == 22.0f,
              "prefab.query-transform");
        glm::mat4 invalid(1.0f);
        invalid[0][0] = std::numeric_limits<float>::infinity();
        const auto previous = scenes.SceneCluster(prefabA)->m_hierarchy.localTransform[0];
        Check(!scenes.SetPrefabTransform(prefabA, world, invalid, err) &&
                  scenes.SceneCluster(prefabA)->m_hierarchy.localTransform[0][3].x == previous[3].x,
              "prefab.nonfinite-rejected");
        Check(!scenes.SetPrefabTransform(h1, world, moved, err), "prefab.normal-scene-refused");
        Check(scenes.RemoveScene(prefabA, world, err) &&
                  !scenes.PrefabTransform(prefabA).has_value() &&
                  !scenes.SetPrefabTransform(prefabA, world, moved, err) &&
                  scenes.IsLoaded(prefabB) && world.lightLocations.size() == 3,
              "prefab.destroy-one-doesnt-touch-other");
        Check(scenes.RemoveScene(prefabB, world, err) && scenes.LoadedSceneCount() == 2 &&
                  world.lightLocations.size() == 2,
              "prefab.cleanup");
    }
    // --- remove + the stale-handle guarantee ---
    {
        std::vector<uint64_t> released;
        std::string rErr;
        tour::World otherWorld;
        Check(!scenes.RemoveScene(h1, otherWorld, rErr, &released) && !rErr.empty() &&
                  scenes.IsLoaded(h1) && released.empty() && world.lightLocations.size() == 2,
              "pscenes.wrong-world-preserves-instance");
        Check(scenes.RemoveScene(h1, world, rErr, &released) && rErr.empty(), "pscenes.remove");
        Check(!scenes.IsLoaded(h1) && scenes.LoadedSceneCount() == 1 &&
                  world.lightLocations.size() == 1,
              "pscenes.removed-folds-away");
        std::string staleErr;
        Check(!scenes.RemoveScene(h1, world, staleErr) && !staleErr.empty(),
              "pscenes.stale-remove-refused");
    }

    // --- ownership-aware prefetch ---
    scenes.SceneAcquireAsset(h2, 0x2000);
    scenes.SceneAcquireAsset(h2, 0x2000); // idempotent per scene
    Check(scenes.IsHeld(0x2000), "pscenes.held-by-scene");
    Check(scenes.Prefetch(0x2000, err), "pscenes.prefetch");
    Check(scenes.IsPinned(0x2000) && scenes.IsHeld(0x2000), "pscenes.pinned");
    {
        std::vector<uint64_t> released;
        std::string rErr;
        Check(scenes.RemoveScene(h2, world, rErr, &released), "pscenes.remove-2");
        // The pin survives the scene's removal: the texture id is NOT
        // reported as dropped and stays held.
        Check(released.empty() && scenes.IsHeld(0x2000), "pscenes.pin-survives-removal");
        Check(scenes.Release(0x2000) && !scenes.IsHeld(0x2000), "pscenes.fully-released");
        Check(!scenes.Release(0x2000), "pscenes.release-unpinned-refused");
    }
    {
        std::string pErr;
        Check(!scenes.Prefetch(0x9999, pErr) && !pErr.empty(), "pscenes.prefetch-unknown");
    }
    // The unpinned drop list: a scene-owned id with NO pin is reported
    // exactly once, on the LAST owner's removal.
    {
        app::SceneHandle a = scenes.LoadSceneAdditive(world, nullptr, nullptr, 0x1000, err);
        app::SceneHandle b = scenes.LoadSceneAdditive(world, nullptr, nullptr, 0x1000, err);
        Check(bool(a) && bool(b), "pscenes.reload-for-ownership");
        scenes.SceneAcquireAsset(a, 0x2000);
        scenes.SceneAcquireAsset(b, 0x2000);
        std::vector<uint64_t> releasedA;
        std::string rErrA;
        scenes.RemoveScene(a, world, rErrA, &releasedA);
        std::vector<uint64_t> releasedB;
        std::string rErrB;
        scenes.RemoveScene(b, world, rErrB, &releasedB);
        Check(releasedA.empty() && releasedB.size() == 1 && releasedB[0] == 0x2000,
              "pscenes.drop-reported-on-last-owner");
    }

    // --- replace semantics ---
    {
        app::SceneHandle a = scenes.LoadSceneAdditive(world, nullptr, nullptr, 0x1000, err);
        app::SceneHandle b = scenes.LoadSceneAdditive(world, nullptr, nullptr, 0x1000, err);
        Check(bool(a) && bool(b) && scenes.LoadedSceneCount() == 2, "pscenes.pre-replace");
        app::SceneHandle c = scenes.LoadScene(world, nullptr, nullptr, 0x1000, err);
        Check(bool(c) && scenes.LoadedSceneCount() == 1 && !scenes.IsLoaded(a) &&
                  !scenes.IsLoaded(b),
              "pscenes.replace-unloads-all");
    }

    // Failed additive and replacement loads must preserve existing scene
    // instances and the world fold. An injected loader failure exercises
    // the error path without depending on Vulkan or damaged pak files.
    {
        app::SceneHandle existing = scenes.FindScene(0x1000);
        const uint32_t beforeCount = scenes.LoadedSceneCount();
        const size_t beforeLights = world.lightLocations.size();
        auto workingLoader = scenes.clusterLoader;
        scenes.clusterLoader = [](tour::World&,
                                  smvk::ResourceManager*,
                                  const tour::PakReader&,
                                  uint32_t,
                                  tour::TextureStreamer*,
                                  std::shared_ptr<const tour::PakImage>,
                                  const smvk::ExternalTextureResolver*,
                                  std::string& loadErr) -> tour::WorldPage* {
            loadErr = "injected loader failure";
            return nullptr;
        };
        std::string loadErr;
        auto failedAdditive = scenes.LoadSceneAdditive(world, nullptr, nullptr, 0x1000, loadErr);
        Check(!failedAdditive && !loadErr.empty() && scenes.IsLoaded(existing) &&
                  scenes.LoadedSceneCount() == beforeCount &&
                  world.lightLocations.size() == beforeLights,
              "pscenes.failed-additive-preserves-world");
        loadErr.clear();
        auto failedReplace = scenes.LoadScene(world, nullptr, nullptr, 0x1000, loadErr);
        Check(!failedReplace && !loadErr.empty() && scenes.IsLoaded(existing) &&
                  scenes.LoadedSceneCount() == beforeCount &&
                  world.lightLocations.size() == beforeLights,
              "pscenes.failed-replace-preserves-world");
        scenes.clusterLoader = std::move(workingLoader);
    }

    // ---- THE DISCOVERY SESSION (the .tapp-free form) -------------------
    // ProjectRuntime::OpenDiscovered over LEGACY paks (no identity
    // blobs): the paks join as path providers, PakNames reflects them
    // (the manifest stays empty), the convergent path lane serves
    // bytes, and id reads refuse honestly (no identity rows — the
    // strict discovery lane's recook refusal is pinned in the
    // content-registry tests).
    {
        std::string dErr;
        const std::string pakArgs[2] = {(tmp / "one.pak").generic_string(),
                                        (tmp / "two.pak").generic_string()};
        auto rtD = app::ProjectRuntime::OpenDiscovered({pakArgs[0], pakArgs[1]}, dErr);
        Check(bool(rtD) && dErr.empty() && rtD->PakNames().size() == 2 &&
                  rtD->PakNames()[0] == "one.pak" && rtD->Manifest().paks.empty(),
              "dsc.session-opens-legacy-paks");
        if (rtD) {
            // The path lane serves through the discovered providers
            // (the pager lane — no backends adopted).
            std::string rErr;
            auto bytes = rtD->ReadAssetByPath(smvk::kCatalogKindTexture, texPath, rErr);
            Check(bytes && *bytes == ktx && rErr.empty(), "dsc.path-read-serves-legacy");
            // The manifest-relative PakPath consults the provider's
            // own source (the given pak path).
            Check(rtD->PakPath("one.pak") == pakArgs[0], "dsc.pakpath-uses-provider-source");
            // The discovery session's paks CARRY identity tables now
            // (the records come from the paks): ReadAsset by id serves
            // through the DISCOVERED records (the manifest mirror is
            // ignored — vestigial).
            std::string iErr;
            auto byId = rtD->ReadAsset(0x2000, iErr);
            Check(byId && *byId == ktx && iErr.empty(), "dsc.identity-rows-read-through-paks");
            // ProjectScenes over the discovered session: the ctor's
            // adopt-or-open walks PakNames (the session's providers,
            // manifest or not).
            smvk::OverlayVfs dVfs;
            app::ProjectScenes dScenes(*rtD, dVfs);
            Check(dScenes.Valid() && dVfs.Mounts().size() == 2,
                  "dsc.scenes-ctor-adopts-discovered");
        }
    }
}

// ---------------------------------------------------------------------------
// THE ASSET MANAGER FACADE (app/src/AssetManager.h - the content-as-
// code load/blend surface, docs/content_as_code.md). The GI manifest
// parse + the generational handle registry + the kind refusals are
// direct; the MESH lane runs GPU-LESS through the AssetStore's
// cluster-source seam (the ProjectScenes clusterLoader discipline):
// hand-built mesh-carrying clusters stand in for the real deserialize
// (the production lane stays pinned by every cooked project launch),
// driving the shared-asset retention contract end to end - adoption,
// park-on-remove, no-recarve reloads, the session ref, the last-ref
// release. Only the renderer publish still needs a GPU.
// ---------------------------------------------------------------------------

// A hand-built offline cluster carrying ONE mesh family row (the
// GPU-less mesh-lane recipe: a pool mesh + its URI registration + a
// scene node row so the world resolve folds it into meshLocations -
// no GPU, no deserialize, the exact seam contract).
std::unique_ptr<tour::WorldPage> MeshFamilyCluster(const std::string& uri) {
    auto c = std::make_unique<tour::WorldPage>(nullptr);
    tour::StaticMesh m{};
    m.geometry.vertexCount = 3;
    m.geometry.indexCount = 3;
    m.geometry.aabbMin = glm::vec3(-1.0f);
    m.geometry.aabbMax = glm::vec3(1.0f);
    m.geometry.surfaces.push_back(tour::Surface{0, 3, 0});
    const auto h = c->staticMeshes.create(std::move(m));
    c->RegisterMeshUri(uri, h);
    const int node = addNode(c->m_hierarchy, -1, 0);
    SetMesh(c->m_hierarchy, uint32_t(node), h.index());
    return c;
}

void TestAssetManager() {
    namespace fs = std::filesystem;
    const fs::path tmp = fs::temp_directory_path() / "tourmaline_am";
    std::error_code ec;
    fs::remove_all(tmp, ec);
    fs::create_directories(tmp, ec);
    // A pak carrying a GI manifest (a Texture-kind blob at a gi/ VFS
    // path - the payload channel the cooker uses), a named scene (the
    // mesh lane's carrier source), and TWO mesh families (the [ids]
    // join's Mesh-kind TOC blobs under the row paths' "#"-prefixes).
    const std::string manifestText =
        "# day set\n"
        "gi/scene_day_atrium.givolume\n"
        "gi/scene_day_hall.givolume\n"
        "# a legacy guid row (still parses)\n"
        "abcdef0123456789abcdef0123456789 gi/scene_day_cellar.givolume\n";
    const std::string texPath = "content/models/s/stone.png";
    const std::string lutPath = "content/luts/neutral.png";
    const std::string treeFamily = "content/models/tree.geometry";
    const std::string rockFamily = "content/models/rock.geometry";
    {
        // A minimal KTX2 payload wrapped through BuildTexturePayload
        // (the TestProjectRuntime recipe - the texture channel's
        // envelope).
        const std::vector<uint8_t> ktx = {
            0xAB, 'K', 'T', 'X', ' ', '2', '0', 0x0D, 0x0A, 1, 2, 3, 4, 5};
        tour::PakWriter w;
        w.AddBlob(
            tour::PakAssetKind::Texture,
            texPath,
            tour::BuildTexturePayload(texPath, -1, -1, -1, -1, std::span<const uint8_t>(ktx)));
        // The catalog LUT travels in the same texture VFS channel,
        // preserving the original PNG bytes instead of KTX2 (the
        // am.lut-* checks below load it back through World::LoadLut).
        {
            const fs::path lutFile = tmp / "neutral.png";
            std::vector<uint8_t> sourceLut(1024u * 32u * 4u, 255);
            Check(tour::LutWritePng(lutFile.string().c_str(), 1024, 32, sourceLut.data()),
                  "am.lut-source-png");
            std::ifstream pngIn(lutFile, std::ios::binary);
            const std::vector<uint8_t> encodedPng((std::istreambuf_iterator<char>(pngIn)),
                                                  std::istreambuf_iterator<char>());
            Check(!encodedPng.empty() &&
                      w.AddBlob(tour::PakAssetKind::Texture,
                                lutPath,
                                tour::BuildTexturePayload(
                                    lutPath, -1, -1, -1, -1, std::span<const uint8_t>(encodedPng))),
                  "am.lut-packed-by-catalog-path");
        }
        w.AddBlob(
            tour::PakAssetKind::Texture,
            "content/gi/day.givolumemanifest",
            tour::BuildTexturePayload(
                "content/gi/day.givolumemanifest",
                -1,
                -1,
                -1,
                -1,
                std::span<const uint8_t>(reinterpret_cast<const uint8_t*>(manifestText.data()),
                                         manifestText.size())));
        // The mesh lane: a named scene + the two families' blobs (the
        // tree family carries a /lod1 sibling too - the base-mesh
        // filter). The blob CONTENT is irrelevant on the seam path
        // (the hand-built clusters stand in for the deserialize); the
        // TOC paths are the join. The GHOST family carries blobs + an
        // [ids] row but NO plan entry - the join must refuse loudly
        // (a version skew - recook), never a silent empty.
        w.AddBlob(tour::PakAssetKind::Scene, "recording/one", NamedSceneBlob("Meshes"));
        w.AddBlob(tour::PakAssetKind::Mesh, treeFamily + "#mesh.0/prim.0", {1, 2, 3, 4});
        w.AddBlob(tour::PakAssetKind::Mesh, treeFamily + "#mesh.0/prim.0/lod1", {5, 6, 7, 8});
        w.AddBlob(tour::PakAssetKind::Mesh, rockFamily + "#mesh.0/prim.0", {9, 10, 11, 12});
        w.AddBlob(
            tour::PakAssetKind::Mesh, "content/models/ghost.geometry#mesh.0/prim.0", {13, 14});
        // SMP8: the cooked mesh plan (the family -> member join the
        // runtime reads - never a TOC string scan).
        {
            std::vector<tour::PakMeshPlanFamily> plan = {
                {treeFamily,
                 {{treeFamily + "#mesh.0/prim.0", 0}, {treeFamily + "#mesh.0/prim.0/lod1", 1}}},
                {rockFamily, {{rockFamily + "#mesh.0/prim.0", 0}}},
            };
            w.AddBlob(
                tour::PakAssetKind::Plan, tour::kPakMeshPlanPath, tour::WriteMeshPlanBlob(plan));
        }
        // THE PER-PAK IDENTITY TABLE (the records the runtime reads —
        // the manifest's [ids] mirror is vestigial): the scene row
        // carries the cooked NAME, the ghost family carries an
        // identity but NO plan entry (the join's loud refusal).
        const std::vector<tour::PakAssetIdRow> idRows = {
            {0x1001, smvk::kCatalogKindScene, "content/scenes/meshes.tour", "Meshes"},
            {0x2000, smvk::kCatalogKindTexture, texPath, ""},
            {0x2002, smvk::kCatalogKindTexture, lutPath, ""},
            {0x3000, smvk::kCatalogKindMesh, treeFamily, ""},
            {0x3001, smvk::kCatalogKindMesh, rockFamily, ""},
            {0x3002, smvk::kCatalogKindMesh, "content/models/ghost.geometry", ""},
            {0x6000, smvk::kCatalogKindGi, "content/gi/day.givolumemanifest", ""},
        };
        w.AddBlob(
            tour::PakAssetKind::Identity, tour::kPakAssetIdsPath, tour::WriteAssetIdsBlob(idRows));
        const std::vector<uint8_t> image = w.Finalize();
        std::ofstream f(tmp / "one.pak", std::ios::binary | std::ios::trunc);
        f.write(reinterpret_cast<const char*>(image.data()), std::streamsize(image.size()));
    }
    const fs::path tapp = tmp / "game.tapp";
    {
        std::ofstream f(tapp, std::ios::binary | std::ios::trunc);
        // appmanifest 2 (the RELEASE POINTER): entry + [paks] — the
        // records come from one.pak's own "#ids" table (added above).
        f << "# Tourmaline Runtime Project\n"
          << "appmanifest 2\n"
          << "entry one.pak x\n"
          << "\n[paks]\none.pak\n";
    }
    std::string err;
    auto rtOpt = app::ProjectRuntime::Load(tapp.generic_string(), err);
    Check(bool(rtOpt) && err.empty(), "am.load-manifest");
    if (!rtOpt) {
        Check(false, "am.gi-load-parse");
        Check(false, "am.gi-dedup");
        Check(false, "am.gi-kind-refusal");
        Check(false, "am.mesh-unknown-refused");
        Check(false, "am.mesh-null-ctx-refused");
        Check(false, "am.mesh-two-instances-folded");
        Check(false, "am.mesh-adopts-scene-cluster");
        Check(false, "am.mesh-remove-preserves-asset");
        Check(false, "am.mesh-last-ref-releases");
        Check(false, "am.mesh-seam-load");
        return;
    }
    // Runtime-owned service: no AssetManager in gameplay code. Mirror
    // PakApp's World-source setup and verify the World facade works.
    {
        auto gameWorld = std::make_unique<tour::World>();
        auto service = std::make_unique<app::AssetManager>(*rtOpt, *gameWorld, nullptr, nullptr);
        gameWorld->OwnGameAssets(std::move(service));
        Check(gameWorld->HasAssetService(), "am.world-internal-assets-installed");
        std::string unknownError;
        Check(!gameWorld->LoadMesh(0x9999, unknownError) && !unknownError.empty(),
              "am.world-loadmesh-no-manual-manager");
        Check(!gameWorld->UnloadMesh(app::MeshHandle{}), "am.world-unload-invalid-handle");
        // The service is destroyed first, while the World is alive.
        gameWorld.reset();
    }
    // Two distinct resources can share one carrier. Park the page and
    // release in both orders. The last reference alone may destroy it.
    for (int order = 0; order < 3; ++order) {
        auto host = std::make_unique<tour::World>();
        auto carrier = MeshFamilyCluster(treeFamily + "#mesh.0/prim.0");
        tour::StaticMesh extra{};
        extra.geometry.vertexCount = 3;
        extra.geometry.indexCount = 3;
        extra.geometry.surfaces.push_back(tour::Surface{0, 3, 0});
        const auto rockRow = carrier->staticMeshes.create(std::move(extra));
        carrier->RegisterMeshUri(rockFamily + "#mesh.0/prim.0", rockRow);
        auto* page = carrier.get();
        host->RegisterPage(std::move(carrier));
        host->ResolveAndFixup_pages();
        auto manager = std::make_unique<app::AssetManager>(*rtOpt, *host, nullptr, nullptr);
        auto& current = *manager;
        host->OwnGameAssets(std::move(manager));
        app::MeshLoadOptions transient;
        transient.keepResident = false;
        const auto a = current.LoadMesh(0x3000, err, transient);
        const auto b = current.LoadMesh(0x3001, err, transient);
        const bool shared =
            a && b && a != b && page->assetRefs == 2 && current.Store().HeldClusterCount() == 1;
        Check(shared, "am.shared-carrier-two-handles");
        if (!shared)
            continue;
        if (order == 2) {
            const auto node = host->AddNode();
            Check((*host)[node].SetMesh(a), "am.replace-bound");
            const auto oldLut = host->LoadLut(0x2002, err);
            host->OwnGameAssets(
                std::make_unique<app::AssetManager>(*rtOpt, *host, nullptr, nullptr));
            Check(page->assetRefs == 0 && host->IsGameNode(node) &&
                      !FindMesh(host->m_hierarchy, tour::NodeHandleSlot(node)),
                  "am.replace-unbind-release");
            const auto fresh = host->LoadMesh(0x3000, err);
            const auto freshLut = host->LoadLut(0x2002, err);
            Check(fresh && oldLut && freshLut && fresh != a && freshLut != oldLut &&
                      !host->UnloadMesh(a) && !host->UnloadLut(oldLut),
                  "am.replace-stale");
            host->UnloadCluster(*page);
            Check(host->retainedPages.size() == 1, "am.destroy-with-parked-page");
            host.reset();
            continue;
        }
        host->UnloadCluster(*page);
        const auto first = order ? a : b;
        const auto last = order ? b : a;
        Check(host->retainedPages.size() == 1 && host->UnloadMesh(first) &&
                  host->retainedPages.size() == 1 && page->assetRefs == 1 &&
                  current.MeshValid(last) && !host->UnloadMesh(first),
              "am.shared-first-release-preserves-page");
        Check(host->UnloadMesh(last) && host->retainedPages.empty() && !host->UnloadMesh(last) &&
                  current.Store().HeldClusterCount() == 0 && current.LoadedMeshCount() == 0,
              "am.shared-final-release-drops-page");
    }
    tour::World world;
    auto service = std::make_unique<app::AssetManager>(*rtOpt, world, nullptr, nullptr);
    auto& assets = *service;
    world.OwnGameAssets(std::move(service));
    // ---- the GI lane ----
    {
        app::GiHandle day = assets.LoadGI(0x6000, err);
        Check(bool(day) && err.empty(), "am.gi-load-parse");
        // The dedup: the same key returns the SAME handle.
        std::string dErr2;
        app::GiHandle day2 = assets.LoadGI(0x6000, dErr2);
        Check(bool(day2) && day2 == day && dErr2.empty(), "am.gi-dedup");
        Check(assets.LoadedGiCount() == 1, "am.gi-count");
        // A wrong-kind key refuses loudly (the typed-key contract).
        std::string kErr;
        Check(!assets.LoadGI(0x2000, kErr) && kErr.find("MESH") == std::string::npos &&
                  kErr.find("GI ids") != std::string::npos,
              "am.gi-kind-refusal");
        // An unknown id refuses.
        std::string uErr;
        Check(!assets.LoadGI(0x9999, uErr) && !uErr.empty(), "am.gi-unknown-refused");
        // SetGI/SetGIBlend without the renderer seam refuse (the
        // GPU-less test seam - the publish needs the renderer).
        Check(!assets.SetGI(day), "am.am.setgi-no-renderer-refused");
        Check(!assets.SetGIBlend(day, day, 0.5f), "am.setgiblend-no-renderer-refused");
        // Unload + the stale-handle guarantee.
        Check(assets.UnloadGI(day), "am.gi-unload");
        Check(!assets.UnloadGI(day), "am.gi-stale-unload-refused");
        Check(assets.LoadedGiCount() == 0, "am.gi-count-after-unload");
        // A re-load after the unload re-registers (a fresh handle).
        std::string rErr;
        app::GiHandle day3 = assets.LoadGI(0x6000, rErr);
        Check(bool(day3) && day3 != day, "am.gi-reload-after-unload");
    }
    // ---- LUT catalog key -> bytes -> loaded handle (GPU-less) ----
    {
        std::string lutErr;
        const app::LutHandle lut = world.LoadLut(0x2002, lutErr);
        Check(bool(lut) && lutErr.empty(), "am.lut-catalog-png-load");
        Check(world.LoadLut(0x2002) == lut, "am.lut-key-deduplicates");
        Check(!world.SetLut(lut), "am.lut-activation-needs-renderer");
        Check(world.UnloadLut(lut) && !world.UnloadLut(lut), "am.lut-unload-generational");
        Check(!world.LoadLut(0x2000, lutErr) && !lutErr.empty(), "am.lut-refuses-non-lut-texture");
        Check(!world.LoadLut(0x9999, lutErr) && !lutErr.empty(), "am.lut-refuses-unknown-key");
    }
    // ---- the MESH lane's CPU-refused legs ----
    {
        std::string mErr;
        Check(!assets.LoadMesh(0x9999, mErr) && !mErr.empty(), "am.mesh-unknown-refused");
        // LoadMesh without a GPU context AND without a cluster-source
        // seam refuses loudly (the real deserialize is the DEFAULT
        // source); the manifest still resolves the id (the refusal is
        // the CONTEXT, not the key).
        std::string cErr;
        Check(!assets.LoadMesh(0x3000, cErr) && cErr.find("GPU context") != std::string::npos,
              "am.mesh-null-ctx-refused");
        // The plan-less family refuses loudly (the cooked mesh plan is
        // the ONLY join - a family missing from it is a version skew,
        // recook; never a silent empty, never a TOC string scan).
        std::string gErr;
        Check(!assets.LoadMesh(0x3002, gErr) && gErr.find("recook") != std::string::npos,
              "am.mesh-no-plan-refused");
        // The null-pointer batch convention: nullptr is valid ONLY
        // with count == 0 (a zero batch succeeds trivially).
        std::string zErr;
        const app::MeshBatch zero = assets.LoadMeshes(nullptr, 0, zErr);
        Check(zero.count == 0 && zErr.empty(), "am.mesh-batch-null-zero-ok");
        const app::MeshBatch bad = assets.LoadMeshes(nullptr, 2, zErr);
        Check(bad.count == 0 && !zErr.empty(), "am.mesh-batch-null-nonzero-refused");
    }

    // ---- the SHARED-ASSET RETENTION battery (the park-on-unload
    // bridge, end to end through the facades): LoadMesh adopts a
    // scene's carrier, RemoveScene parks it while the handle lives,
    // the other scene instance is untouched, a reload shares the
    // parked carrier (no re-carve), and the last reference releases.
    {
        smvk::OverlayVfs vfs;
        app::ProjectScenes scenes(*rtOpt, vfs);
        Check(scenes.Valid(), "am.mesh-scenes-ctor");
        // The scene loader builds a mesh-carrying cluster per instance
        // (the pscenes GPU-less seam recipe + one mesh family row).
        scenes.clusterLoader = [](tour::World& w,
                                  smvk::ResourceManager* ctx,
                                  const tour::PakReader& reader,
                                  uint32_t sceneIndex,
                                  tour::TextureStreamer* streamer,
                                  std::shared_ptr<const tour::PakImage> imagePin,
                                  const smvk::ExternalTextureResolver* externalTexture,
                                  std::string& loadErr) -> tour::WorldPage* {
            (void)ctx;
            (void)reader;
            (void)sceneIndex;
            (void)streamer;
            (void)imagePin;
            (void)externalTexture;
            (void)loadErr;
            auto c = MeshFamilyCluster("content/models/tree.geometry#mesh.0/prim.0");
            tour::WorldPage* raw = c.get();
            w.RegisterPage(std::move(c));
            return raw;
        };
        app::SceneHandle s1 = scenes.LoadSceneAdditive(world, nullptr, nullptr, 0x1001, err);
        app::SceneHandle s2 = scenes.LoadSceneAdditive(world, nullptr, nullptr, 0x1001, err);
        Check(bool(s1) && bool(s2) && scenes.LoadedSceneCount() == 2 &&
                  world.meshLocations.size() == 2,
              "am.mesh-two-instances-folded");
        // LoadMesh ADOPTS the scene's carrier (the store's
        // world-cluster search - the load seam must never run: an
        // already-loaded scene IS the carrier).
        bool seamRan = false;
        assets.Store().clusterSource = [&seamRan](tour::World&,
                                                  const tour::PakReader&,
                                                  uint32_t,
                                                  std::string&) -> tour::WorldPage* {
            seamRan = true;
            return nullptr;
        };
        std::string mErr;
        const app::MeshHandle tree = assets.LoadMesh(0x3000, mErr);
        Check(bool(tree) && mErr.empty() && !seamRan, "am.mesh-adopts-scene-cluster");
        Check(assets.MeshWorldIndex(tree) != UINT32_MAX, "am.mesh-worldindex");
        // Native World gameplay path: the key is loaded explicitly,
        // then the LOADED MeshHandle attaches to a standalone node.
        // No CatalogWorld wrapper, and never two meshes on one node.
        std::string wErr;
        Check(world.LoadMesh(0x3000, wErr) == tree && wErr.empty(),
              "am.world-loadmesh-catalog-key");
        const ::tour::NodeHandle gameNode = world.AddNode();
        const ::tour::NodeId gameSlot = ::tour::NodeHandleSlot(gameNode);
        Check(world.IsGameNode(gameNode) && !FindMesh(world.m_hierarchy, gameSlot),
              "am.world-addnode-empty");
        const glm::vec3 testPosition(3.f, 4.f, 5.f);
        const glm::quat testRotation = glm::angleAxis(glm::radians(90.f), glm::vec3(0.f, 1.f, 0.f));
        const glm::vec3 testScale(2.f, 3.f, 4.f);
        Check(world[gameNode].SetPosition(testPosition) &&
                  world[gameNode].SetRotation(testRotation) &&
                  world[gameNode].SetScale(testScale) &&
                  glm::distance(glm::vec3(world.m_hierarchy.localTransform[gameSlot][3]),
                                testPosition) < 1e-4f,
              "am.world-node-local-trs-setters");
        Check(!world[gameNode].SetScale(glm::vec3(std::numeric_limits<float>::infinity())) &&
                  glm::distance(glm::vec3(world.m_hierarchy.localTransform[gameSlot][3]),
                                testPosition) < 1e-4f,
              "am.world-node-rejects-nonfinite-scale");
        Check(world[gameNode].SetMesh(tree) && FindMesh(world.m_hierarchy, gameSlot) &&
                  FindMesh(world.m_hierarchy, gameSlot)->mesh == assets.MeshWorldIndex(tree),
              "am.world-setmesh-loaded-handle");
        Check(!world[gameNode].SetMesh(app::MeshHandle{}) &&
                  FindMesh(world.m_hierarchy, gameSlot) != nullptr,
              "am.world-invalid-handle-preserves-existing-mesh");
        Check(world[gameNode].SetPhysicsBody({}) && world[gameNode].SetAudioRoom({}) &&
                  world[gameNode].SetTriggerVolume({}),
              "am.world-node-inline-default-components");
        uint32_t gameMeshRows = 0;
        for (const ::tour::MeshRow& row : world.m_hierarchy.tables.meshes)
            if (row.node == gameSlot)
                ++gameMeshRows;
        Check(gameMeshRows == 1, "am.world-one-mesh-per-transform");
        Check(!assets.UnloadMesh(tree), "am.world-mesh-handle-cannot-unload-while-attached");
        Check(world[gameNode].RemoveMesh() && FindMesh(world.m_hierarchy, gameSlot) == nullptr,
              "am.world-remove-mesh-keeps-node");
        Check(world.RemoveNode(gameNode) && !world.IsGameNode(gameNode),
              "am.world-remove-node-invalidates-handle");
        Check(!world[gameNode].SetPosition(testPosition) &&
                  !world[gameNode].SetRotation(testRotation) &&
                  !world[gameNode].SetScale(testScale),
              "am.world-stale-node-trs-refused");
        // The typed-key spawn lane (the gameplay surface): the loaded
        // handle instances through its CURRENT row - the entity is
        // world-owned, DestroyMesh kills it.
        const smvk::MeshEntityHandle ent = assets.SpawnMesh(tree, glm::mat4(1.0f), UINT32_MAX);
        Check(bool(ent) && world.IsMeshEntityAlive(ent), "am.mesh-spawn-typed-key");
        Check(world.DestroyMesh(ent) && !world.IsMeshEntityAlive(ent), "am.mesh-spawn-destroy");
        std::string dErr;
        Check(assets.LoadMesh(0x3000, dErr) == tree && dErr.empty(), "am.mesh-dedup");
        // REMOVE one scene instance: its carrier PARKS (the asset refs
        // are live) - the removed scene stays gone, the handle stays
        // valid, the OTHER instance's rows stay folded, and the
        // asset's world mapping reads honestly stale.
        std::vector<uint64_t> released;
        std::string rErr;
        Check(scenes.RemoveScene(s1, world, rErr, &released) && !scenes.IsLoaded(s1) &&
                  scenes.IsLoaded(s2),
              "am.mesh-scene-gone");
        Check(assets.MeshValid(tree) && world.retainedPages.size() == 1,
              "am.mesh-remove-preserves-asset");
        Check(world.meshLocations.size() == 1, "am.mesh-other-instance-unaffected");
        Check(assets.MeshWorldIndex(tree) == UINT32_MAX, "am.mesh-worldindex-stale-after-remove");
        // The spawn refuses while the carrier is parked (no CURRENT
        // row - never a stale-row instance); the ASSET itself stays
        // valid (the resource vs instance split).
        Check(!assets.SpawnMesh(tree, glm::mat4(1.0f), UINT32_MAX) && assets.MeshValid(tree),
              "am.mesh-spawn-refused-while-parked");
        // A re-load shares the PARKED carrier: the same handle, no
        // fresh cluster, no re-carve of GPU ranges.
        std::string r2Err;
        Check(assets.LoadMesh(0x3000, r2Err) == tree && world.retainedPages.size() == 1,
              "am.mesh-reload-shared-no-recarve");
        // Unload the handle: keepResident's SESSION ref keeps the
        // parked carrier alive.
        Check(assets.UnloadMesh(tree), "am.mesh-unload");
        Check(!assets.UnloadMesh(tree), "am.mesh-stale-unload-refused");
        Check(world.retainedPages.size() == 1, "am.mesh-resident-survives-unload");
        // Teardown drops the session ref: the LAST reference releases
        // the parked carrier for destruction.
        assets.UnloadAllMeshes();
        Check(world.retainedPages.empty(), "am.mesh-last-ref-releases");
        // The surviving scene instance still removes cleanly (nothing
        // the asset lane did pins it).
        std::string r3Err;
        std::vector<uint64_t> released2;
        Check(scenes.RemoveScene(s2, world, r3Err, &released2) && world.retainedPages.empty(),
              "am.mesh-other-instance-removes-clean");
    }

    // ---- the CLUSTER-SOURCE SEAM battery (the load lane, no scene):
    // the store's walk resolves the family through the seam, the
    // world index resolves FRESH across rebuilds, the batch keeps its
    // per-slot shape, and a transient (non-resident) acquire releases
    // with the handle.
    {
        int seamCalls = 0;
        assets.Store().clusterSource = [&seamCalls](tour::World& w,
                                                    const tour::PakReader& reader,
                                                    uint32_t sceneIndex,
                                                    std::string& seamErr) -> tour::WorldPage* {
            (void)reader;
            (void)sceneIndex;
            (void)seamErr;
            ++seamCalls;
            auto c = MeshFamilyCluster("content/models/rock.geometry#mesh.0/prim.0");
            tour::WorldPage* raw = c.get();
            w.RegisterPage(std::move(c));
            return raw;
        };
        // A TRANSIENT acquire (keepResident=false): only the handle's
        // reference, no session ref.
        app::MeshLoadOptions transient;
        transient.keepResident = false;
        std::string mErr;
        const app::MeshHandle rock = assets.LoadMesh(0x3001, mErr, transient);
        Check(bool(rock) && mErr.empty() && seamCalls == 1, "am.mesh-seam-load");
        Check(assets.MeshWorldIndex(rock) != UINT32_MAX, "am.mesh-seam-worldindex");
        // The typed-key spawn through the seam-loaded carrier (the
        // end-to-end lane: key -> load -> spawn -> destroy).
        const smvk::MeshEntityHandle rent = assets.SpawnMesh(rock, glm::mat4(1.0f), UINT32_MAX);
        Check(bool(rent) && world.IsMeshEntityAlive(rent) && world.DestroyMesh(rent),
              "am.mesh-seam-spawn-destroy");
        // The FRESH resolution: a world rebuild never stales the
        // query (the location tables are re-scanned per call).
        world.ResolveAndFixup_pages();
        Check(assets.MeshWorldIndex(rock) != UINT32_MAX, "am.mesh-worldindex-fresh-across-resolve");
        // The batch: mixed valid/unknown keys keep the batch shape
        // (failed slots read as invalid handles - per-slot
        // inspection), and duplicates dedup to the same handle. The
        // TRANSIENT options ride the batch too (no session ref).
        const std::uint64_t keys[3] = {0x3001, 0x3001, 0x9999};
        std::string bErr;
        const app::MeshBatch batch = assets.LoadMeshes(keys, 3, bErr, transient);
        Check(batch.count == 3 && bool(batch[0]) && batch[1] == batch[0] && !bool(batch[2]) &&
                  !bErr.empty(),
              "am.mesh-batch-mixed");
        // The residency UPGRADE: a default-options load over the live
        // transient handle takes the store's SESSION ref (the slot
        // flag and the store's ledger stay in lockstep).
        std::string uErr;
        Check(assets.LoadMesh(0x3001, uErr) == rock && uErr.empty() &&
                  assets.Store().HeldClusterCount() == 1,
              "am.mesh-residency-upgrade");
        // The unload keeps the carrier alive now (the session ref):
        // the hold survives the transient handle's death.
        Check(assets.UnloadMesh(rock), "am.mesh-transient-unload");
        Check(assets.Store().HeldClusterCount() == 1, "am.mesh-resident-survives-transient-unload");
        // Teardown releases the session ref: the hold drops entirely.
        assets.UnloadAllMeshes();
        Check(assets.Store().HeldClusterCount() == 0 && assets.LoadedMeshCount() == 0,
              "am.mesh-transient-released");
        // A re-load after the release acquires FRESH (a new handle)
        // but still SHARES the registered carrier (no seam call, no
        // re-carve - repeated requests share asset resources).
        std::string rErr;
        const app::MeshHandle rock2 = assets.LoadMesh(0x3001, rErr, transient);
        Check(bool(rock2) && rock2 != rock && seamCalls == 1,
              "am.mesh-reload-shares-registered-carrier");
        assets.UnloadAllMeshes();
    }

    // ---- THE COMPILED-PLAN LANE + THE FAIL-CLOSED GATE ----------------
    // The private project_plans.h constants' runtime surface: the
    // slot-keyed load (no manifest row, no mesh-plan parse, no TOC
    // scan) + the boot gate (the deployed paks' layout vs the
    // compiled hash - a mismatch is a LOUD abort, never a dynamic
    // fallback).
    {
        app::ProjectRuntime& rt = *rtOpt;
        // The test stands in for the generator: fold the deployed
        // one.pak the same way EmitPlansHeader does.
        std::string perr;
        std::shared_ptr<smvk::PakPager> pager = rt.OpenPakPager("one.pak", perr);
        Check(pager != nullptr, "planlane.pager-opens");
        const std::string names[1] = {"one.pak"};
        const std::string fps[1] = {tour::PakLayoutFingerprint(pager->Reader())};
        const std::string hash = tour::FoldPakLayouts(names, fps, 1);
        std::string gerr;
        Check(rt.AttachCompiledPlans(1, hash.c_str(), gerr) && gerr.empty(),
              "planlane.gate-matches");
        Check(!rt.AttachCompiledPlans(2, hash.c_str(), gerr) &&
                  gerr.find("never a dynamic fallback") != std::string::npos,
              "planlane.gate-count-mismatch-fails-closed");
        Check(!rt.AttachCompiledPlans(1, "deadbeefdeadbeef", gerr) &&
                  gerr.find("LAYOUT does not match") != std::string::npos,
              "planlane.gate-hash-mismatch-fails-closed");
        // The compiled plan: the tree family's base slot (resolved
        // here the way the generator does - through the pak's mesh
        // plan; the CONSTANT carries it in the real game).
        uint32_t treeBaseSlot = UINT32_MAX;
        {
            std::vector<tour::PakMeshPlanMember> members;
            std::string merr;
            Check(pager->Reader().MeshPlanFamily(treeFamily, members, merr) && !members.empty(),
                  "planlane.family-resolves");
            for (const tour::PakMeshPlanMember& m : members)
                if (m.lodIndex == 0) {
                    if (const auto* e = pager->Reader().Find(tour::PakAssetKind::Mesh, m.tocPath))
                        treeBaseSlot = e->slot;
                    break;
                }
            Check(treeBaseSlot != UINT32_MAX, "planlane.base-slot-found");
        }
        if (treeBaseSlot != UINT32_MAX) {
            // The cluster-source seam: the plan lane's carrier load
            // goes through the SAME seam as the catalog lane (this
            // block's source builds the TREE family — the seam
            // battery's rock source is spent).
            assets.Store().clusterSource = [](tour::World& w,
                                              const tour::PakReader&,
                                              uint32_t,
                                              std::string&) -> tour::WorldPage* {
                auto c = MeshFamilyCluster("content/models/tree.geometry#mesh.0/prim.0");
                tour::WorldPage* raw = c.get();
                w.RegisterPage(std::move(c));
                return raw;
            };
            const tour::MeshPlanRef treePlan{0u, treeBaseSlot, treeFamily.c_str()};
            std::string lerr;
            const app::MeshHandle byPlan = assets.LoadMeshByPlan(treePlan, lerr);
            Check(bool(byPlan) && lerr.empty(), "planlane.load-by-plan");
            Check(assets.MeshWorldIndex(byPlan) != UINT32_MAX, "planlane.worldindex");
            // The dedup by PLAN IDENTITY (the compiled address).
            std::string lerr2;
            Check(assets.LoadMeshByPlan(treePlan, lerr2) == byPlan,
                  "planlane.dedup-by-plan-identity");
            // The full gameplay lane from a plan-loaded handle.
            const smvk::MeshEntityHandle pe = assets.SpawnMesh(byPlan, glm::mat4(1.0f), UINT32_MAX);
            Check(bool(pe) && world.IsMeshEntityAlive(pe) && world.DestroyMesh(pe),
                  "planlane.spawn-destroy");
            // THE WRONG SLOT fails closed: the ghost family's base
            // entry (a MESH slot, but not the plan's family) - the
            // per-asset fail-closed contract.
            uint32_t ghostSlot = UINT32_MAX;
            if (const auto* e = pager->Reader().Find(tour::PakAssetKind::Mesh,
                                                     "content/models/ghost.geometry#mesh.0/prim.0"))
                ghostSlot = e->slot;
            if (ghostSlot != UINT32_MAX) {
                const tour::MeshPlanRef wrong{0u, ghostSlot, treeFamily.c_str()};
                std::string werr;
                Check(!assets.LoadMeshByPlan(wrong, werr) &&
                          werr.find("never a dynamic fallback") != std::string::npos,
                      "planlane.wrong-slot-fails-closed");
            }
            // A bad pak index refuses loudly.
            const tour::MeshPlanRef badPak{9u, treeBaseSlot, treeFamily.c_str()};
            std::string berr;
            Check(!assets.LoadMeshByPlan(badPak, berr) &&
                      berr.find("version skew") != std::string::npos,
                  "planlane.bad-pak-index-refused");
            Check(assets.LoadedMeshCount() == 1, "planlane.handle-counted");
            assets.UnloadAllMeshes();
            Check(!assets.MeshValid(byPlan) && !world.UnloadMesh(byPlan) &&
                      assets.LoadedMeshCount() == 0 && assets.Store().HeldClusterCount() == 0,
                  "planlane.bulk-unload-invalidates-slot");
        }
    }
    fs::remove_all(tmp, ec);
}

// ---------------------------------------------------------------------------
// WORLD SHARED-ASSET RETENTION (WorldPage::assetRefs + World's park/
// release) - the engine primitives under the AssetStore bridge, pinned
// directly: retain -> unload PARKS -> the last release destroys; a
// re-parenting UnregisterPage pulls a parked cluster back out.
// ---------------------------------------------------------------------------
void TestWorldRetention() {
    tour::World world;
    const auto mkCluster = [] {
        auto c = std::make_unique<tour::WorldPage>(nullptr);
        ::tour::SceneLight def{};
        def.type = ::tour::SceneLight::Type::Point;
        def.intensity = 100.0f;
        def.name = "test_light";
        const auto h = c->CreateLight(def);
        const int node = addNode(c->m_hierarchy, -1, 0);
        SetLight(c->m_hierarchy, uint32_t(node), h.index());
        return c;
    };
    tour::WorldPage* a = nullptr;
    tour::WorldPage* b = nullptr;
    {
        auto ca = mkCluster();
        auto cb = mkCluster();
        a = ca.get();
        b = cb.get();
        world.RegisterPage(std::move(ca));
        world.RegisterPage(std::move(cb));
    }
    world.ResolveAndFixup_pages();
    Check(world.lightLocations.size() == 2, "wretain.folded");
    // Two external refs on a.
    Check(world.RetainPage(*a) && world.RetainPage(*a) && a->assetRefs == 2, "wretain.retain");
    // Releasing a cluster that was never retained is refused (a
    // no-op, never an underflow).
    Check(!world.ReleasePage(*b) && b->assetRefs == 0, "wretain.release-unreffed-refused");
    // Unload with live refs PARKS: the fold loses a's light exactly
    // like a destroy (removal never resurrects scene content), the
    // cluster stays alive in the retained list.
    world.UnloadCluster(*a);
    Check(world.pages.size() == 1 && world.retainedPages.size() == 1 &&
              world.retainedPages[0].get() == a && world.lightLocations.size() == 1,
          "wretain.unload-parks");
    // Retain works on a PARKED cluster too.
    Check(world.RetainPage(*a) && a->assetRefs == 3, "wretain.retain-parked");
    Check(world.ReleasePage(*a) && world.retainedPages.size() == 1,
          "wretain.release-keeps-while-reffed");
    Check(world.ReleasePage(*a) && world.retainedPages.size() == 1,
          "wretain.release-keeps-while-reffed-2");
    // The LAST release destroys the parked cluster (no resolve needed
    // - it is outside the fold).
    Check(world.ReleasePage(*a) && world.retainedPages.empty(), "wretain.last-release-destroys");
    // UnregisterPage pulls a PARKED cluster out for re-parenting
    // (the existing re-parenting use case, retained-list side).
    Check(world.RetainPage(*b) && b->assetRefs == 1, "wretain.retain-for-reparent");
    world.UnloadCluster(*b);
    Check(world.retainedPages.size() == 1, "wretain.park-for-reparent");
    std::unique_ptr<tour::WorldPage> detached = world.UnregisterPage(*b);
    Check(bool(detached) && detached.get() == b && world.retainedPages.empty(),
          "wretain.unregister-pulled-from-retained");
    // The re-parenting holder owns the detached cluster now; its ref
    // travels with it (the count is the NEW owner's to drop).
}

} // namespace

int main() {
    // CTest captures stdout through a pipe: flush each check so a Linux
    // crash identifies the last completed assertion in the job log.
    std::cout << std::unitbuf;
    TestBenchGpuFrames();
    // The pscenes/scene tests load hand-built paks WITHOUT the cooked
    // static-cull BVH section; the strict fail-on-open gate (added for the
    // deployment/launch path) would abort them. Opt this test process into
    // the legacy fallback so those hand-built paks freeze roots viewer-side.
#ifdef _WIN32
    _putenv_s("TOURMALINE_LEGACY_STATIC_FALLBACK", "1");
#else
    setenv("TOURMALINE_LEGACY_STATIC_FALLBACK", "1", 1);
#endif
    TestParallelCrcFirstUse();
    TestSchemaRoundTrip();
    TestTerrainProviders();
    TestCliParse();
    TestPageAdmission();
    TestBistroValley();
    TestEcotopeLighting();
    TestRuntime();
    TestPakPathResolution();
    TestPakCorruption();
    TestEntryTexturePreload();
    TestAnimPakKind();
    TestDeployCheck();
    TestStaticFlagApplication();
    TestProjectRuntime();
    TestProjectScenes();
    TestAssetManager();
    TestWorldRetention();
    std::cout << "pak_host_tests: " << (g_checks - g_failures) << "/" << g_checks
              << " checks passed\n";
    return g_failures == 0 ? 0 : 1;
}
